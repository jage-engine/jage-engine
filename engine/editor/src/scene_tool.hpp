#pragma once
#include <array>
#include <cstddef>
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
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scripting/scene_tool.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/element.hpp"

#include "brush_stroke.hpp"
#include "jage/editor/scene_handles.hpp"

// The project's scene tools in the Scene view (manual 14, "Scene tools"): a stroke over the drawn surfaces becomes points, a job of the project's
// C# makes meshes of them, the view shows them while the stroke goes on, and its end writes one model and one object as one undo step.
namespace jage::renderer { class Renderer; }
namespace jage::rhi { class Device; }

namespace jage::editor {

struct SceneToolBrush {
    float radius = 1, density = 1;
    std::uint32_t seed = 0;
    bool erase = false;  // strokes erase in the selected object, as with Ctrl held
};

// How long a stroke has asked for a picture of its scene, tick after tick; a tick in which it waits for something else starts anew.
struct PictureWait {
    std::int64_t since_ns = 0;
    std::uint64_t tick = 0;
    [[nodiscard]] std::int64_t asks(std::uint64_t in_tick, std::int64_t now_ns) noexcept {
        if (std::exchange(tick, in_tick) + 1 != in_tick) since_ns = now_ns;
        return now_ns - since_ns;
    }
};

class SceneTools final : public CommandState {
public:
    explicit SceneTools(Session& s) : s_(s) {}
    ~SceneTools() override;

    struct Tool { scripting::SceneToolInfo info; scripting::SchemaUnit unit; std::size_t index = 0; };
    [[nodiscard]] const std::vector<Tool>& list();            // of the loaded scripts, by name
    [[nodiscard]] const Tool* find(std::string_view name);    // by type or title
    [[nodiscard]] const Tool* active();                       // null unless the Scene view's tool is one of them
    [[nodiscard]] bool choose(std::string_view name, std::string& error);
    void scripts_leave();                                     // before the units unload: the strokes wait for the next build
    void scripts_stay();                                      // a build that changed nothing: a tool that did not stop may run again
    void project_leaves();                                    // nothing stays
    [[nodiscard]] core::json::Value& settings(const Tool& tool);  // of the next new object
    SceneToolBrush brush;

    // The object of the selection a tool made; `points` in its space.
    struct Made {
        scene::LocalId id;
        const Tool* tool = nullptr;
        scene::SceneToolRecipe recipe;
        core::json::Value settings;
        std::uint64_t hash = 0;  // of what stands there now; recipe.made is of what its meshes were made from
    };
    [[nodiscard]] const Made* made(scene::LocalId id);        // null for any other object; good until the next call or edit
    [[nodiscard]] bool outdated();                            // the selected object's meshes are of other settings or of another version of the tool
    void grow_again();                                        // makes them anew, as one undo step; first of all what did not grow

    bool pointer(const ui::PointerEventRef& ev, float x, float y, float width, float height);  // true when a tool took it
    bool key(platform::Key key);
    void paint(ui::DrawList& out, const ui::Rect& r);
    [[nodiscard]] bool stroking() const noexcept { return stroke_.pressed; }
    [[nodiscard]] std::string status() const;                 // what the bar says

    void tick();                                              // between frames: surfaces, jobs, the end of a stroke
    void frame(renderer::Renderer& renderer, rhi::Device& device);  // within a frame of the Scene view: the meshes that grow
    void renderer_leaves(renderer::Renderer& renderer, rhi::Device& device);
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }  // moves when a still view has to draw again
    [[nodiscard]] bool waiting() const;                       // the next tick has something to look for
    [[nodiscard]] std::size_t growing() const noexcept { return drafts_.size(); }
    [[nodiscard]] std::size_t blocks() const noexcept;        // of surface the strokes on their way need

    // Released strokes that are not in the scene yet: a file step and a Play wait for those that go on, a close asks for all.
    using Documents = std::function<bool(const std::string& document)>;
    [[nodiscard]] bool goes_on() const;
    [[nodiscard]] std::string going_on() const;               // the tools whose strokes do: "Ivy, Moss"
    void edited(const Session::EditMark& began);                            // after a command: the objects it changed grow again, selected or not
    [[nodiscard]] std::vector<std::string> unfinished(const Documents& of) const;  // "a stroke of Ivy that still grows"
    void settle(const Documents& of, double seconds);         // lets them end, the caller waiting at most that long
    void give_up(const Documents& of);
    void document_renamed(const std::string& from, const std::string& to);

    // A stroke without a pointer: points in the world. With a frame loop the answer comes later. `id`: the object it changes, invalid for a new one.
    struct Request {
        scene::LocalId id, parent;                  // the moving object a new one grows on
        std::vector<scene::SceneToolPoint> points;  // a normal of 0 takes the nearest surface's
        bool replace = false, join = false;         // join: one undo step with the change before it
        std::optional<std::uint32_t> seed;
        std::uint64_t stable = 0;                   // of a new object and its model, as a first run made them
        assets::AssetId asset;
        core::json::Value settings;                 // fields over the present ones, null for none
        double limit_seconds = 120;
    };
    [[nodiscard]] CommandResult stroke(const Tool& tool, const Request& request);

private:
    using Cell = std::array<std::int32_t, 3>;
    using Triangles = std::shared_ptr<const std::vector<scripting::SceneToolTriangle>>;
    using Piece = std::array<float, 7>;             // from, to and how far around: what a point needs of the surface, all 0 for an eraser
    struct Run;
    struct Answer { bool over = false; CommandResult result; };
    struct Shown { int patch = 0; std::uint64_t hash = 0, mesh = 0; std::vector<std::uint64_t> materials; };
    // An object on its way: the points so far, the last finished result and what the end of the stroke still needs.
    struct Draft {
        std::uint64_t number = 0, after = 0;        // `after`: the draft whose object it changes, until that one is in the scene
        Tool tool;
        CallerMarks caller;                         // whose it is: what its runs and its files reach
        bool lost = false;                          // the scripts were unloaded: the next ones' tool of this name takes it
        std::string stuck;                          // why it does not grow, until the next build, Grow Again or Escape
        bool painted = true, full = false;          // a person's strokes stand in it alone; no point more fits
        std::shared_ptr<Answer> answer;             // of the command that waits for it
        bool client = false, logs = true;           // the command's own turn writes it; its landing goes into the command log
        [[nodiscard]] bool told_by_answer() const noexcept { return answer != nullptr && (client || !logs); }
        bool holds = false;                         // the strokes before it on the same object stand in it too
        bool told = false;                          // that it waits for its scene
        int unasked = 0;                            // ticks since its client looked
        PictureWait picture;                        // for the Scene view to have its scene as it is now
        std::int64_t began_ns = 0, limit_ns = 0;    // when its command came, and how long that waits at most
        bool runaway = false;                       // its last run did not stop: Grow Again alone starts another
        std::vector<scene::LocalId> selected;       // when it began
        std::uint64_t stable = 0;
        assets::AssetId asset;                      // of a model made for it
        std::string document;
        std::uint64_t planned_at = 0;               // the document's revision its step was made for
        int tries = 0;
        scene::LocalId id, parent;                  // the object it changes; the moving object a new one stands on
        scene::Mat4 to_world;
        std::uint32_t seed = 0;
        core::json::Value settings;
        std::vector<scene::SceneToolPoint> points;
        std::uint64_t wanted = 1, reached = 0;      // the state of the points, the one `result` was made from
        bool final = false, handed = false;         // nothing changes any more; its files are being written
        std::int64_t rests_ns = 0;                  // a change of the settings: when the last one came
        std::size_t joins = 0;                      // the undo history after that change, 0 for a stroke
        std::map<Cell, Triangles> cells;
        float block = 0;                            // the edge of its cells in metres
        std::vector<Piece> pieces;                  // of each point as `need` counts them, true below `measured`
        std::size_t measured = 0;
        std::map<Cell, std::uint32_t> need;
        std::set<Cell> unread;
        std::uint64_t cells_from = 0;               // the document's revision they were read at
        std::vector<std::uint64_t> only;            // the moving object's world entities
        std::shared_ptr<Run> run;
        std::shared_ptr<const scripting::SceneToolResult> result;
        std::vector<Shown> shown;
        std::uint64_t shown_of = 0;
        std::vector<std::uint8_t> glb;              // its model, and the hash of the file it takes the place of
        std::optional<core::ContentHash> before;
        bool ready = false, over = false;           // `glb` is of the wanted state; nothing of it stays
        int lingers = 0;                            // frames the preview stays once the object is in the scene
    };
    struct Stroke { bool pressed = false; std::uint64_t draft = 0; float x = 0, y = 0, width = 1; StrokeRun run; std::size_t handle = ~std::size_t{0};
        SceneHandle grabbed; bool moved = false; };

    [[nodiscard]] Draft& begin(const Tool& tool, const Made* made);
    [[nodiscard]] Draft* numbered(std::uint64_t number);
    [[nodiscard]] bool here(const Draft& d) const;       // the Scene view shows its scene
    [[nodiscard]] bool lands(const Draft& d) const;      // and its step can be made there now
    [[nodiscard]] bool first_of(const Draft& d) const;   // no earlier draft still has its step to make
    [[nodiscard]] bool surface_at(float x, float y, float width, float height, const Draft* on, std::span<const std::uint64_t> skip, SurfaceHit& hit);
    void release();                                  // a press that ends without its release keeps what it painted
    static void changed(Draft& d, std::size_t from);  // its points from there on
    void dab(Draft& d, const SurfaceHit& hit, float share);
    void stroke_to(Draft& d, float x, float y, float width, float height, float share);
    static void count(Draft& d, const Piece& piece, bool more);
    [[nodiscard]] static bool measure(Draft& d, std::int64_t until);  // the cells the points need; false when `until` came first
    [[nodiscard]] bool gather(Draft& d, bool wait);  // the surfaces the points need; false while some are still read
    void start(Draft& d, bool file);
    bool take(Draft& d);                             // a finished job's result; true when it changed the draft
    [[nodiscard]] bool plan(Draft& d, FilePlan& files, scene::Command& command, scene::LocalId& root, std::string& error);
    void finish(Draft& d, bool now);                 // now: its files are written before it returns
    void landed(Draft& d, scene::LocalId root);
    void drop(Draft& d, std::string_view why = {});  // nothing of it stays
    void stick(Draft& d, const std::string& why);    // a person's stroke stays and waits, anything else is dropped
    [[nodiscard]] bool pass_on(Draft& d);            // to the first of the strokes that wait for the object it makes; false without one
    void yield(Draft& d);                            // a later stroke of the same object holds what this one painted
    void end_run();                                  // the last job; without a window it is waited for, at most a second
    void leave_run();                                // one that does not end
    void sweep();                                    // drafts that are over
    void watch();                                    // the selected objects' settings, changed elsewhere
    void grow_now(Draft& d, std::int64_t limit_ns, bool whole = false);  // the caller waits; whole: the surface is read in one go
    [[nodiscard]] std::string late(const Draft& d) const;  // why its command waited in vain
    [[nodiscard]] bool draw_for(Draft& d, std::int64_t now);  // the Scene view has its scene as it is now, drawn here when no panel shows it
    bool grow_changed(const Made& m, bool undone);   // its settings may be others than its meshes are of; true when it grows
    [[nodiscard]] bool answered(std::uint64_t number, const Answer& answer, CommandResult& out);
    [[nodiscard]] core::json::Value made_of(const Draft& d, const LandedEntity& at);
    [[nodiscard]] core::json::Value replay_of(const Draft& d, bool fresh, bool joined);
    [[nodiscard]] std::string file_of(const Draft& d);
    [[nodiscard]] std::vector<std::uint64_t> own_entities(std::string_view tool, scene::LocalId id);
    [[nodiscard]] std::span<const scene::SceneToolPoint> points_now(const Made& m, scene::Mat4& to_world);
    [[nodiscard]] std::vector<SceneHandle> handles(std::span<const scene::SceneToolPoint> points, const scene::Mat4& to_world);

    Session& s_;
    std::vector<Tool> tools_;
    bool listed_ = false;
    std::uint64_t ticks_ = 0;
    Made made_;                                      // the last answer of made(), of this document at this revision
    std::string made_in_;
    std::uint64_t made_at_ = 0;
    std::string wrong_;                              // why the last run made nothing
    std::map<std::string, core::json::Value> settings_;
    std::map<std::string, std::string> refused_;     // by tool: why it may not run
    std::vector<std::string> checked_;
    std::map<std::pair<std::string, scene::LocalId>, CallerMarks> edited_;  // by document: what commands changed since watch last looked there, and whose they were
    std::map<std::uint64_t, assets::AssetId> parts_;  // by mesh: the model this session wrote it into
    std::deque<std::unique_ptr<Draft>> drafts_;
    std::uint64_t numbers_ = 0;
    std::shared_ptr<Run> busy_;                      // the last job: a tool runs once at a time
    std::uint64_t scripts_ = 0;                      // counts the loads of the scripts: a run left behind may be of earlier ones
    std::vector<std::uint64_t> left_;                // meshes of drafts that are over, to destroy in the next frame
    Stroke stroke_;
    bool stroke_erases_ = false, hover_erases_ = false;
    std::size_t picked_ = ~std::size_t{0};           // the point of the selected object with a ring
    SurfaceHit hover_;
    bool hovers_ = false;
    std::map<scene::LocalId, std::uint64_t> watched_;  // the selected objects of tools and what they are of
    std::string watched_in_;
    std::uint64_t watched_at_ = 0;
    std::vector<scene::LocalId> watched_of_;
    scene::LocalId picked_of_;
    std::uint64_t revision_ = 1, stage_ = 0;
    bool was_outdated_ = false;
    std::vector<std::uint64_t> held_;                // the world's entities the renderer hides, since a draft replaces them
    std::uint64_t held_in_ = 0;
};

[[nodiscard]] SceneTools& scene_tools(Session& s);
[[nodiscard]] SceneTools* find_scene_tools(Session& s);  // null before the first use
// Points in the world, as tool.recipe answers and tool.stroke takes them.
[[nodiscard]] core::json::Array scene_tool_points(std::span<const scene::SceneToolPoint> points, const scene::Mat4& to_world);

}  // namespace jage::editor
