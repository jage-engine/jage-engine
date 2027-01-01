#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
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

#include "jage/core/work.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/element.hpp"

#include "brush_stroke.hpp"
#include "object_brush_set.hpp"
#include "object_brush_work.hpp"

// The Scene view's brush for trees, bushes, undergrowth and rocks (manual 14, "Paint Objects"): a stroke over the drawn surfaces becomes objects
// of a paint set, worked out on jobs and shown while it goes on; its end writes them into the scenes of the chunks it met as one undo step.
namespace jage::renderer { class Renderer; }
namespace jage::jobs { class Counter; }

namespace jage::editor {

inline constexpr std::string_view kPaintTool = "paint";  // Session::tool while it is chosen

struct ObjectBrushSettings {
    std::string set, only;               // the paint set in use; the one entry it paints alone, empty for all
    brush::Mode mode = brush::Mode::Paint;
    float radius = 8, soft = 0.5f;
    float density = 0.6f, keep = 0.3f;   // of the places: how many are taken, how many Thin Out leaves
    std::uint32_t seed = 1;              // of the "Forest" objects it makes
    bool terrain = true, objects = true; // what it paints on
    std::uint32_t layers = ~0u;          // of the objects: their render layers
    bool loose = false;                  // the eraser takes objects of the set's prefabs that somebody placed by hand
    [[nodiscard]] bool operator==(const ObjectBrushSettings&) const = default;
};

class ObjectBrush final : public CommandState {
public:
    explicit ObjectBrush(Session& s) : s_(s) {}
    ~ObjectBrush() override;

    ObjectBrushSettings settings;
    [[nodiscard]] bool active() const { return s_.tool == kPaintTool; }
    [[nodiscard]] const std::vector<std::string>& sets();             // of the project, by name
    [[nodiscard]] std::shared_ptr<const brush::PaintSet> set();       // the one in use, null without one
    [[nodiscard]] std::shared_ptr<const brush::PaintSet> set(const std::string& name, std::string& error);
    void sets_changed();                                              // their files may have: the next look reads them at once

    bool pointer(const ui::PointerEventRef& ev, float x, float y, float width, float height);  // true when the brush took it
    bool key(platform::Key k, bool shift = false);
    void paint(ui::DrawList& out, const ui::Rect& r);
    [[nodiscard]] bool stroking() const noexcept;
    [[nodiscard]] std::string status() const;                         // what the bar says

    void tick();                                                      // between frames
    void frame(renderer::Renderer& renderer);                         // within one of the Scene view: what is on its way is drawn
    void renderer_leaves();
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }  // moves when a still view has to draw again
    [[nodiscard]] bool waiting() const;                               // the next tick has something to look for

    // Released strokes that are not in the scenes yet: a Play waits for them, a close asks.
    using Documents = std::function<bool(const std::string& document)>;
    [[nodiscard]] bool goes_on() const;
    [[nodiscard]] std::vector<std::string> unfinished(const Documents& of) const;
    [[nodiscard]] bool lands_soon(const Documents& of) const;  // a stroke that was let go is on its way into one of them, in the scene the view shows, or anything goes in already
    void settle(const Documents& of, double seconds, bool closes = true);  // closes false: neither ends a drag nor waits for a set painted again
    void give_up(const Documents& of);
    // An undo takes back the stroke that was let go last while nothing newer stands and it is in no scene yet; a redo brings it back.
    [[nodiscard]] bool undo_released(bool any);
    [[nodiscard]] bool redo_released(bool any);
    [[nodiscard]] bool undoes_released(bool any) const;  // what the two would do, for a menu
    [[nodiscard]] bool redoes_released(bool any) const;
    void document_renamed(const std::string& from, const std::string& to);
    void project_leaves();
    [[nodiscard]] core::json::Value kept() const;                     // the brush among the project's view state
    void keep(const core::json::Value& state);

    // A point of a stroke without a pointer; the ground there gives a height that is not named.
    struct Point { double x = 0, z = 0; std::optional<double> y; std::optional<schema::Vec3> normal; float radius = 0; bool joined = true; };
    struct Request {
        std::string set, only;
        brush::Mode mode = brush::Mode::Paint;
        std::vector<Point> points;
        float density = 0.6f, soft = 0.5f;
        std::uint32_t seed = 1;
        bool terrain = true, objects = true, loose = false;
        std::uint32_t layers = ~0u;
        std::uint64_t stable = 0;        // where the new objects' ids begin, as a first run had them
        double limit_seconds = 600;
        std::string command = "paint.stroke";  // whose call it is
    };
    [[nodiscard]] CommandResult stroke(const Request& request);
    struct Again {
        std::string set;                 // empty: of any
        std::vector<scene::LocalId> ids; // of the active scene; empty: every one of the set in the scene or the world
        std::optional<brush::Box> area;  // of the world: the chunks it meets
        std::optional<std::uint32_t> seed;
        std::optional<float> density;    // times the strokes'
        std::uint64_t stable = 0;
        double limit_seconds = 3600;
    };
    [[nodiscard]] CommandResult again(const Again& request, bool person = false);

    // The last stroke's numbers, for the panel.
    struct Tally { std::uint32_t made = 0, gone = 0, chunks = 0; std::array<std::uint32_t, brush::kRefusals> refused{}; bool preview = false; };
    [[nodiscard]] const Tally& tally() const noexcept { return tally_; }

    struct Count { std::uint32_t objects = 0, changed = 0, groups = 0, moved = 0; };
    [[nodiscard]] Count count(const std::string& set);                // in the open scenes
    // What taking painted objects away by hand adds so their places stay free, both one step; false when it takes none.
    [[nodiscard]] static bool keep_free(Session& s, const scene::Document& doc, const scene::Command& command, scene::Command& out);

    // The longest it held a tick and a frame since the last look, in milliseconds, and the ground it asked for at once.
    struct Costs { double tick_ms = 0, frame_ms = 0; std::uint32_t rays = 0; };
    [[nodiscard]] Costs costs() noexcept { return std::exchange(costs_, {}); }
    // How long it waits for a mesh on its way, and for the chunks around a point.
    struct Waits { std::int64_t mesh_ns = 10'000'000'000, ground_ns = 60'000'000'000; };
    Waits waits;

private:
    // What the brush knows of an open scene, read in small parts and kept to the scene's revision.
    struct Under { scene::LocalId group; bool ground = false; std::uint64_t home = 0; };  // of a stable id; ground: a rock, which carries others; home: a hash of its scene
    struct Parent { scene::Mat4 to_world; schema::StringId set; bool fixed = false; };
    struct Held {
        std::uint64_t revision = 0, sets = 0, marks = 0;  // of the scene, the set at work, what is hidden and locked
        bool begun = false, ready = false;
        std::vector<scene::LocalId> ids;
        std::size_t at = 0;
        std::shared_ptr<const brush::Things> things;
        std::shared_ptr<brush::Things> making;
        std::vector<brush::Group> groups;
        std::unordered_map<std::uint32_t, Parent> parents;
        std::unordered_map<std::uint64_t, Under> stables;
        std::string failed;
    };
    // A prefab as the preview draws it and as an instance begins.
    struct Shape {
        struct Part { scene::Mat4 local; std::uint64_t mesh = 0; std::vector<std::uint64_t> materials; std::uint32_t layers = 1; int shadows = 1; int lod = -1; std::uint32_t level = 0; };
        struct Lod { float size = 1; schema::Vec3 point{}; std::vector<float> heights; };
        std::string failed;
        scene::Transform root;
        std::vector<Part> parts;
        std::vector<Lod> lods;
    };
    struct ShapeRead;
    struct Search;                       // the chunks that hold a set's objects, looked for on a job
    struct Answer { bool over = false; CommandResult result; };
    struct Run;                          // a Mind and the counter of its round
    struct Area {
        std::string document;
        std::uint32_t cell = ~0u;        // the grid chunk, ~0: the world's own scene or the only one
        bool paints = true, ready = false;
        std::uint64_t revision = 0, marks = 0;  // of the scene and of what is hidden and locked as its objects were handed over
        std::size_t listed = 0;          // the dabs looked at
        std::uint32_t field = ~0u;
    };
    struct Cell { bool here = false, late = false; };  // whether a grid chunk's ground is in the view, or did not come in time
    struct Part {
        std::shared_ptr<Run> run;
        std::vector<Area> areas;
        std::vector<brush::Dab> dabs;    // of a stroke
        std::vector<Point> raw;          // whose height the ground still gives
        std::size_t raw_at = 0;
        std::map<std::uint32_t, Cell> cells;  // of the ground a call works on, by grid chunk, whether a scene is its own or not
        std::deque<brush::Mind::Ask> asks;
        std::vector<brush::Mind::Answer> answers;
        struct Shore { brush::Mind::Answer answer; float x = 0, y = 0, z = 0; bool listed = false; };
        std::deque<Shore> shores;        // whose distance to water is still looked for
        struct Sample { std::int32_t i = 0, j = 0; float y = 0; };
        std::deque<Sample> samples;      // of the surface, to ask for
        enum class Wet : std::uint8_t { Unknown, Dry, Wet };
        std::unordered_map<std::uint64_t, Wet> water;  // the asked ones and those still to ask
        schema::StringId again;          // the set painted again
        std::vector<scene::LocalId> groups;  // and its objects
        brush::Box box{1, 1, 0, 0};      // where its strokes and what keeps its distance to them lie
        bool listed = false;             // painting again: its strokes were looked at
        bool stays = false;              // painting again: not to be done here, all of it stays as it is
        std::string lacks;               // the ground that never came
        bool stood = false;              // painting again: the ground under the points that carry something was looked at
        std::optional<std::vector<brush::Dab>> carries;  // those points
        std::size_t stood_at = 0;        // how many of them were
        std::int64_t loads_ns = 0;       // since when the view's assets are on their way, 0 while none is
        bool news = true, final = false, solved = false;
        std::int64_t meshes_ns = 0, waters_ns = 0, brings_ns = 0;  // since when a mesh, one over water, a chunk is on its way
        std::vector<std::uint32_t> brings;          // those chunks
    };
    enum class Stage : std::uint8_t { Works, Lands, Lingers, Over };
    // What somebody asked for: all that is needed to begin it once more.
    struct Wish {
        std::shared_ptr<const brush::PaintSet> set;
        brush::Op op;
        ObjectBrushSettings with;        // what it paints on
        std::string document, side;      // the scene that was active, or the world; whose step it is
        std::string named;               // the set it asks for; empty: of any group
        bool world = false, again = false, person = true, bring = false, logs = true;
        std::optional<std::uint32_t> seed;
        std::optional<float> density;    // of a set painted again
        std::uint64_t stable = 0;
        std::vector<scene::LocalId> ids;    // the groups to paint again, all of the set without any
        std::optional<brush::Box> area;
        std::string command = "paint.stroke";
        std::int64_t limit_ns = 0;
    };
    // A look of the pointer whose mesh was still on its way.
    struct Ray { schema::Vec3 eye, direction; float radius = 0; };
    struct Work : Wish {
        std::uint64_t number = 0;
        Stage stage = Stage::Works;
        bool pressed = false, released = false;
        std::vector<Part> parts;
        std::size_t at = 0;              // the part that is worked out
        StrokeRun run;                   // of the pointer
        std::deque<Ray> rays;
        std::int64_t rays_ns = 0;        // since when the first of them waits
        std::uint64_t since = 0;         // the newest undo step as it was let go
        std::shared_ptr<Search> search;
        std::vector<std::string> left_out;  // chunks whose ground never came, groups that were moved
        std::map<std::string, std::string> stays;  // painting again: scenes left as they are, and why
        std::shared_ptr<Answer> answer;
        std::unique_ptr<core::Work> row;    // of a set painted again
        core::json::Value resolved;
        std::int64_t began_ns = 0, lingers_ns = 0;
        // its landing
        std::size_t land_part = 0, land_edit = 0, land_at = 0;
        bool landing = false;
        bool newer = false;              // begun or let go before the stroke that lands now became a step
        std::map<std::string, std::uint64_t> landed;  // by scene, its revision afterwards
        Tally tally;
        int lingers = 0;
        // its preview, of the part it was last taken from
        std::vector<std::vector<scene::Mat4>> shows;
        std::vector<std::uint64_t> hides;  // stable ids
        std::uint64_t shown = 0;
    };

    [[nodiscard]] Work* numbered(std::uint64_t number);
    [[nodiscard]] Work& begin(std::shared_ptr<const brush::PaintSet> set, const brush::Op& op);
    Work& begin(Wish&& wish);
    void drop(Work& w, const std::string& why = {});
    void sweep();
    [[nodiscard]] bool here(const Work& w) const;                     // the Scene view shows its scene
    // One step of a work; `whole`: the caller waits, so reads and jobs end within it. False while it waits for the view or a job.
    [[nodiscard]] bool advance(Work& w, bool whole);
    [[nodiscard]] bool find_groups(Work& w, bool whole);
    [[nodiscard]] Part part_of(const Work& w, const std::string& document, schema::StringId painted, std::shared_ptr<const brush::PaintSet> with);
    void leave(Work& w, const std::string& document, const std::string& why);  // a scene's painted sets stay as they are
    [[nodiscard]] bool give_way(Work& w);                             // over the borders of the parts; true when one is worked out anew
    void read_beside(const Work& w, std::size_t at);
    [[nodiscard]] bool open_areas(Work& w, Part& p, bool whole);
    void meet(const Work& w, Part& p, const brush::Box& box, bool paints);  // the scenes of the ground in a box
    [[nodiscard]] brush::Region region_of(const Work& w, const Area& a);
    [[nodiscard]] bool lift_points(Work& w, Part& p, bool whole);     // the ground under points without a height
    [[nodiscard]] bool ground_stands(Work& w, Part& p, bool whole);   // painting again: the ground its strokes were painted on is there
    [[nodiscard]] bool ask_ground(Work& w, Part& p, bool whole);
    [[nodiscard]] bool measure_shores(Part& p, std::int64_t until, bool whole);
    [[nodiscard]] std::uint32_t cell_at(const Work& w, double x, double z);  // whose ground a call has to bring in, ~0 for what is there anyway
    [[nodiscard]] std::string ground_of(std::uint32_t cell) const;    // the scene of a grid chunk
    static void say_left(Work& w, const std::string& line);
    void bring_in(Part& p, const std::vector<std::uint32_t>& cells);  // these chunks and no others, for a call
    void start_round(Work& w, Part& p, bool final, bool whole);
    void take_round(Work& w, Part& p);
    void land(Work& w, bool whole);
    void landed(Work& w);
    [[nodiscard]] bool landing() const;                               // one of the works goes into its scenes now
    [[nodiscard]] bool stands(const Work& w) const;                   // its scenes are as it worked with them
    void again_from(Work& w);                                         // a scene changed meanwhile
    void prepare(const Work& w, brush::Mind& m);
    void know_ground(const Work& w, brush::Mind& m);
    [[nodiscard]] jobs::Counter& reading_done();

    [[nodiscard]] std::shared_ptr<const brush::PaintSet> set_at_work();
    [[nodiscard]] Held* hold(const std::string& document, bool whole);  // null while it is read; `failed` says why it never is
    void patch(const std::string& document, std::span<brush::Mind::Edit* const> edits, std::uint64_t from);  // after its own landing
    [[nodiscard]] bool ignored(std::uint64_t entity, const Part* p);  // no ground: painted ones, leaves, instances of the set
    [[nodiscard]] LeftOut left_out(const Part* p) { return [this, p](std::uint64_t e) { return ignored(e, p); }; }
    [[nodiscard]] bool shapes_ready(const brush::PaintSet& of, bool whole);
    [[nodiscard]] brush::Dab dab_at(const schema::Vec3& at, const schema::Vec3& normal, float radius, bool joined, bool open_sky);
    void add_dab(Work& w, const brush::Dab& with, bool replaces);
    void dab(Work& w, const SurfaceHit& hit, float radius);
    void stroke_to(Work& w, float x, float y, float width, float height, float share);
    void look_along(Work& w, const Ray& ray, const SurfaceHit* hit);  // a dab where it meets the ground, later when that is still on its way; null: it met nothing
    void follow_rays(Work& w, bool whole);
    [[nodiscard]] Ray ray_at(float x, float y, float width, float height, float share = 1) const;
    [[nodiscard]] bool surface_on(const ObjectBrushSettings& with, const Ray& ray, SurfaceHit& hit, bool wait = false);
    void release();
    [[nodiscard]] CommandResult answer_later(Work& w);
    [[nodiscard]] CommandResult run_whole(Work& w);
    [[nodiscard]] std::string late(const Work& w) const;
    [[nodiscard]] core::json::Value result_of(const Work& w) const;
    [[nodiscard]] core::json::Value replay_of(const Work& w) const;
    void read_ahead();                                                // the scene under the pointer
    [[nodiscard]] Work* newest_released(bool any) const;  // the one an undo takes back now
    [[nodiscard]] bool next_of(const std::string& document, bool world) const;  // an undo now is one of that scene's or world's

    // Where entities are, by stable id: found in parts over the frames, and good as long as the entity bears it.
    struct Found { std::uint64_t world = 0, of = 0; std::size_t chunk = 0; bool all = true; std::unordered_map<std::uint64_t, std::uint64_t> entities; };
    [[nodiscard]] bool find_entities(ecs::World& world, std::uint64_t of, const std::set<std::uint64_t>& stables, std::vector<ecs::Entity>& out);

    Session& s_;
    void take_sets(brush::SetFiles&& read);

    std::vector<std::string> sets_;
    std::map<std::string, std::shared_ptr<const brush::PaintSet>> loaded_;
    std::map<std::string, std::string> refused_;                      // sets that do not load
    std::string said_;
    std::int64_t sets_read_ns_ = 0;
    struct SetsRead;                                                  // a look at them beside the frame
    std::shared_ptr<SetsRead> sets_reading_;
    std::uint64_t set_stamp_ = 1;                                      // moves with the set whose prefabs count as placed by hand
    std::shared_ptr<const brush::PaintSet> stamped_;
    std::map<std::string, Held> held_;
    std::map<std::string, std::shared_ptr<const Shape>> shapes_;
    std::uint64_t shapes_of_ = 0;
    std::shared_ptr<ShapeRead> reading_;
    std::deque<std::unique_ptr<Work>> works_;
    std::uint64_t numbers_ = 0, ticks_ = 0, revision_ = 1;
    std::uint64_t pressed_ = 0;                                       // the work the pointer paints
    // Strokes an undo took back before they were in a scene, for a redo.
    struct Taken { Wish wish; std::vector<brush::Dab> dabs; std::deque<Ray> rays; std::uint64_t since = 0; std::size_t steps = 0; bool stays = false; };
    std::vector<Taken> taken_;
    float at_x_ = 0, at_y_ = 0, share_ = 1;  // the last point, and its share of the radius
    SurfaceHit hover_;
    bool hovers_ = false, erases_ = false;
    struct Known { bool leaves = false, ours = false; Under under; };
    std::unordered_map<std::uint64_t, Known> known_;                  // by world entity, for the world as it is
    std::uint64_t known_of_ = 0, held_stamp_ = 1;
    std::uint32_t asks_a_tick_ = 64, water_a_tick_ = 64, lands_a_tick_ = 48;
    std::int64_t reads_until_ = 0;                                    // of all scenes in this tick
    Costs costs_;
    Found found_;
    Tally tally_;
    std::vector<std::uint64_t> hidden_;                               // world entities the renderer hides
    std::uint64_t hidden_of_ = 0;
    std::size_t looks_ = 0;                                           // cameras that bring chunks in
};

[[nodiscard]] ObjectBrush& object_brush(Session& s);
[[nodiscard]] ObjectBrush* find_object_brush(Session& s);  // null before the first use

}  // namespace jage::editor
