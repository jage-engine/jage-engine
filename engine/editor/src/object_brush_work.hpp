#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/schema/types.hpp"

#include "object_brush_points.hpp"

// What the object brush works out beside the frame (manual 14, "Paint Objects"): the places of a stroke, what stands there, the edits of each scene.
namespace jage::platform { class ResolvedRoot; }
namespace jage::terrain { class LiveQuads; }
namespace jage::editor::brush {

// An object of an open scene that matters to the brush.
struct Thing {
    scene::LocalId id, group;
    std::uint64_t stable = 0;
    std::uint64_t place = 0, now = 0;  // where on the pattern it was put, a hash of what stands there
    double x = 0, z = 0;
    float y = 0;
    Kind kind = Kind::Tree;
    Whose whose = Whose::Painted;
    schema::StringId set, entry;
    std::uint64_t prefab = 0;          // a hash of its path
    std::uint32_t seed = 0;
    float spacing = 0;                 // of the pattern it was made from, 0 when nobody wrote it down
    bool fixed = false;                // hidden or locked in the editor, by itself or a parent
};
using Things = std::vector<Thing>;

// The ground whose objects go into one scene: a chunk's cell, or for the world's own scene the cells without a chunk and what lies beside them all.
struct Region {
    bool limited = false;              // false: everywhere
    std::vector<Box> cells;
    bool outside = false;              // and what lies beyond `grid`
    Box grid;
    [[nodiscard]] bool contains(double x, double z) const noexcept;
    [[nodiscard]] bool meets(const Box& b) const noexcept;
    void clamp(double& x, double& z) const noexcept;  // to the nearest place of it
};

// What a "Forest" object keeps of the strokes that made it, as its component holds them.
struct Painted {
    std::vector<scene::PaintedStroke> strokes;
    std::vector<float> points;
    std::vector<scene::PaintedSpot> kept_free;
    [[nodiscard]] std::size_t size() const noexcept;
};
inline constexpr std::size_t kPointFloats = 9;   // of one point in Painted::points
inline constexpr std::size_t kMostHeld = 512;    // points and kept places of one object: every edit of it copies them, so a set's next ones go into another object
struct Group {
    scene::LocalId id;
    schema::StringId set;
    schema::Vec3 origin{};
    bool moved = false;                // it stands elsewhere than its strokes say
    bool fixed = false;                // hidden or locked in the editor
    std::uint32_t seed = 1;
    float density = 1;
    std::uint32_t children = 0;
    std::shared_ptr<const Painted> painted;
};
[[nodiscard]] bool read_group(const core::json::Value& component, Group& out);
[[nodiscard]] core::json::Value group_json(const Group& g);
// The objects of a set in a scene that stand where they were painted, the newest last: their strokes follow one another.
[[nodiscard]] std::vector<std::uint32_t> of_set(std::span<const Group> groups, schema::StringId set);
// A stroke as it was made; `times`: the density Paint Again gave it since.
struct Step {
    Op op;
    std::vector<Dab> dabs;
    std::uint32_t group = 0;           // the object that keeps it, by its place in the field's
    std::uint32_t seed = 1;
    float times = 1;
};
[[nodiscard]] std::vector<Step> steps_of(std::span<const Group> groups, std::span<const std::uint32_t> own);

[[nodiscard]] std::uint64_t prefab_hash(std::string_view path) noexcept;
[[nodiscard]] std::uint64_t made_hash(const scene::Transform& t, std::uint64_t prefab) noexcept;
[[nodiscard]] scene::Transform placed(const Stand& s, const scene::Transform& root, const schema::Vec3& origin) noexcept;

// One stroke or one group painted again, worked out in rounds on a job; between two rounds it belongs to the caller.
class Mind {
public:
    Mind();
    ~Mind();
    Mind(const Mind&) = delete;
    Mind& operator=(const Mind&) = delete;

    // A chunk's scene, or the one scene of a project without chunks.
    struct Field {
        std::uint32_t seed = 1;         // of the places in it
        Region region;
        bool paints = true;             // false for a neighbour, whose objects only stand in the way
        std::shared_ptr<const Things> things;
        std::vector<Group> groups;
        std::vector<std::uint32_t> own;  // of_set, for the set at work
        std::vector<scene::LocalId> replayed;  // groups this work paints again: what the brush made in them counts for nothing
    };
    struct Look { std::uint32_t field = 0, step = 0; std::size_t dab = 0; };  // the dabs that came or changed
    // `turn`: how often its place was asked for, so the answer to an older question counts for nothing.
    struct Ask { std::uint32_t spot = 0, field = 0; float x = 0, z = 0, from = 0, y = 0, slack = 0, room = 0; std::uint32_t turn = 0; };
    struct Answer { std::uint32_t spot = 0; Ground ground; std::uint32_t turn = 0; };

    std::shared_ptr<const PaintSet> set;
    schema::StringId set_id;
    std::vector<scene::Transform> roots;  // of the set's prefabs, by entry
    std::vector<std::string> layers;      // the terrain's
    struct TerrainFiles { std::string directory; scene::WorldTerrain terrain; scene::WorldGrid grid; std::shared_ptr<const platform::ResolvedRoot> root; };
    std::shared_ptr<const TerrainFiles> terrain;  // null: no entry asks for a layer
    bool loose = false, again = false;
    std::optional<std::uint32_t> seed;    // painting again: instead of the objects' own
    std::optional<float> density;         // and times the strokes' density, instead of the objects' own
    std::uint64_t stables = 0;            // where the new objects' stable ids begin
    std::vector<Field> fields;            // painting again: the group's own first
    bool fields_changed = true;
    std::vector<Step> steps;
    std::vector<Look> looks;
    std::vector<Answer> answers;
    std::vector<Standing> beside;         // what the parts beside this one that were painted again have now; `owner` is the part
    std::set<std::uint64_t> yielded;      // places a part beside it needs, by place_key
    bool final = false;                   // the edits as well

    void round();

    struct New { std::uint32_t field = 0; int entry = 0; Place at; Stand stand; std::uint32_t group = 0; };  // group: painting again, the object it goes into
    struct Edit {
        std::uint32_t field = 0;
        Group group;                      // as it is after; an invalid id for a new one
        std::uint32_t number = 1;         // which of its set's objects in the scene it is
        bool removed = false, changed = false;
        core::json::Value component;
        std::vector<scene::LocalId> gone;
        std::vector<core::json::Value> objects;  // payloads whose first member, the id, is still empty
        Things things;                    // the same objects
    };
    std::vector<Ask> asks;                // new ones
    std::vector<New> made;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> gone;  // field and thing
    std::array<std::uint32_t, kRefusals> refused{};
    std::vector<std::vector<scene::Mat4>> preview;  // by entry
    std::vector<Standing> stands;         // painting again: all the set has there then
    std::vector<std::pair<std::uint32_t, std::uint64_t>> yields;  // painting again: part and place of what has to give way beside it
    std::uint32_t beyond = 0;             // painting again: its objects outside the field's region, which stay
    bool unread = false;                  // a tile of the terrain could not be read; painting again changes nothing then
    std::vector<Edit> edits;
    [[nodiscard]] static std::uint64_t place_key(std::uint64_t place, std::uint32_t seed) noexcept { return mix(place, seed); }

private:
    // `dab`: whose level it has, the nearest one's of the whole stroke whatever came first.
    struct Spot { std::uint32_t field = 0, step = 0; std::int64_t same = -1; Level level; std::size_t dab = 0; std::uint32_t turn = 0; bool fresh = true; };
    void look(const Look& l);
    void forget_from(const Look& l);
    void ask_fresh();
    [[nodiscard]] float room_of(Kind kind) const noexcept;
    [[nodiscard]] Pattern& pattern(std::uint32_t from, Kind kind, float spacing);
    [[nodiscard]] std::uint32_t spot(std::uint32_t field, std::uint32_t step, const Place& at, const Level& level, std::size_t dab);
    void crowd_again();
    [[nodiscard]] Standing standing(std::uint32_t field, const Thing& t) const;
    void solve_stroke();
    void solve_again();
    void write();
    void write_field(std::uint32_t i, const std::vector<const New*>& added, const std::vector<const Thing*>& lost);
    [[nodiscard]] core::json::Value object_json(const New& n, const Group& g, Thing& thing) const;

    std::vector<Candidate> spots_;
    std::vector<Spot> about_;
    std::vector<std::uint32_t> fresh_;    // spots to ask for
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::size_t> looked_;  // by field and step, the dabs looked at
    std::unordered_map<std::uint64_t, std::uint32_t> known_, first_;  // by place and step; by place alone
    std::unordered_map<std::uint64_t, Pattern> patterns_;
    std::unordered_map<std::uint32_t, std::uint32_t> replaced_;       // of the crowd, its spot
    Crowd crowd_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> owners_;     // of the crowd
    std::unique_ptr<terrain::LiveQuads> quads_;
};
// The points of the Paint steps under whose brush, at its height, something they painted in a field's region still stands; for a way with both ends beside it, the place of one such thing.
[[nodiscard]] std::vector<Dab> carrying(const Mind::Field& f, std::span<const Step> steps);

}  // namespace jage::editor::brush
