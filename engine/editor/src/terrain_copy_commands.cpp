#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <utility>

#include "jage/core/work.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/schema/schema.hpp"
#include "jage/terrain/copy.hpp"
#include "held_prefabs.hpp"
#include "terrain_copy_objects.hpp"
#include "terrain_edit.hpp"
#include "terrain_tool.hpp"

namespace jage::editor {
namespace {
namespace tr = jage::terrain;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kCopyTitle = "Copy Terrain Area", kStopped = "cancelled";

bool number(const CommandArgs& args, const char* key, double& out, bool required, std::string& error) {
    const Value* v = args.get(key);
    if (v == nullptr && !required) return true;
    if (v == nullptr || !v->is_number() || !std::isfinite(v->as_double()) || std::abs(v->as_double()) > 1073741824.0) { error = std::string(key) + ": a finite number within 2^30 is required"; return false; }
    out = v->as_double();
    return true;
}
bool real(const CommandArgs& args, const char* key, float& out, std::string& error) {
    double v = static_cast<double>(out);
    if (!number(args, key, v, false, error)) return false;
    out = static_cast<float>(v);
    return true;
}
bool flag(const CommandArgs& args, const char* key, bool& out, std::string& error) {
    const Value* v = args.get(key);
    if (v == nullptr) return true;
    if (v->type() != Type::Bool) { error = std::string(key) + ": true or false"; return false; }
    out = v->as_bool();
    return true;
}
template <class E, std::size_t N>
bool choice(const CommandArgs& args, const char* key, const std::array<std::string_view, N>& names, E& out, std::string& error) {
    const Value* v = args.get(key);
    if (v == nullptr) return true;
    const auto it = v->type() == Type::String ? std::find(names.begin(), names.end(), v->as_string()) : names.end();
    if (it != names.end()) { out = static_cast<E>(it - names.begin()); return true; }
    error = std::string(key) + ":";
    for (std::size_t i = 0; i < N; ++i) error += (i == 0 ? " " : i + 1 == N ? " or " : ", ") + std::string(names[i]);
    return false;
}

// All but the source and what it is for.
bool parse_placement(const CommandArgs& args, tr::CopySpec& spec, CopyObjects& objects, bool target, std::string& error) {
    if (args.get("fit_edge") != nullptr && args.flag("fit_edge") && args.get("height_offset") != nullptr) { error = "pass height_offset or fit_edge, not both"; return false; }
    return number(args, "target_x", spec.target_x, target, error) && number(args, "target_z", spec.target_z, target, error) && number(args, "angle", spec.angle, false, error) &&
        number(args, "scale", spec.scale, false, error) && real(args, "height_offset", spec.height_offset, error) && flag(args, "fit_edge", spec.fit_edge, error) &&
        real(args, "falloff", spec.falloff, error) && real(args, "strength", spec.strength, error) && flag(args, "heights", spec.heights, error) &&
        flag(args, "paint", spec.paint, error) && flag(args, "holes", spec.holes, error) && choice(args, "falloff_curve", kTerrainFalloffNames, spec.falloff_curve, error) &&
        choice(args, "blend", kTerrainCopyBlendNames, spec.blend, error) && choice(args, "objects", kTerrainCopyObjectNames, objects, error);
}
bool parse_copy(const CommandArgs& args, tr::CopySpec& spec, CopyObjects& objects, std::string& error) {
    const Value *rect = args.get("rect"), *region = args.get("region");
    if ((rect != nullptr) == (region != nullptr)) { error = "pass the source as rect or as region"; return false; }
    if (!(rect != nullptr ? parse_terrain_rect(*rect, spec.rect, error) : parse_terrain_region(*region, spec.polygon, error)) || !parse_placement(args, spec, objects, true, error)) return false;
    if (spec.heights || spec.paint || spec.holes || objects != CopyObjects::None) return true;
    error = "nothing to copy: heights, paint, holes and objects are all off";
    return false;
}

// One terrain.copy from its call to its undo step.
struct CopyRun {
    tr::CopySpec spec;
    ObjectCopy objects;
    tr::CopyResult result;
    tr::GroundBaseline ground;
    std::string directory, folder, error;
    std::shared_ptr<const platform::ResolvedRoot> root;
    bool files = false;  // no streamed world is open: the objects are written as files
    Value params;
    bool beside = false, done = false;
    CommandResult answer;

    void compute(core::Work& work);
    void computed(Session& s, bool cancelled, const std::shared_ptr<CopyRun>& self);
    void end(Session& s, CommandResult r);
};

void CopyRun::compute(core::Work& work) {
    const schema::ReadScope scope("editor");
    const scene::FileStepNow before = scene::file_step_now(folder);
    if (before.elsewhere()) { error = before.text() + " changes files of this project now"; return; }
    const tr::CopyProgress progress = [&work](std::string_view step, std::uint64_t at, std::uint64_t of) { work.step(step, at, of); return !work.cancelled(); };
    scene::Project project;
    if (!project.open(folder, error)) return;
    const bool carries = objects.mode != CopyObjects::None;
    if (carries && !objects.pick(project, spec, progress, error)) return;
    if (!tr::prepare_copy(directory, objects.world->terrain(), objects.world->grid(), spec, result, error, root.get(), objects.points, progress)) return;
    if (carries && !objects.place(project, spec, result, progress, error)) return;
    if (files && !objects.write_files(project, result.edit, error)) return;
    if (!result.edit.tiles.empty() && !tr::capture_ground(*objects.world, result.edit, ground, error, root.get())) return;
    if (const scene::FileStepNow after = scene::file_step_now(folder); after.elsewhere() || after.last_elsewhere != before.last_elsewhere) error = "another program changed files of this project meanwhile";
}

void CopyRun::end(Session& s, CommandResult r) {
    done = true;
    if (beside) {
        if (r.ok) s.record_command("terrain.copy", params);
        else s.log(r.error == kStopped ? core::Severity::Info : core::Severity::Warning, "editor", "terrain.copy: " + r.error + ", nothing was changed");
    }
    answer = std::move(r);
}

void CopyRun::computed(Session& s, bool cancelled, const std::shared_ptr<CopyRun>& self) {
    if (cancelled || !error.empty()) { end(s, CommandResult::fail(cancelled ? std::string(kStopped) : error)); return; }
    TerrainSubject at;
    if (!terrain_subject(s, at, error)) { end(s, CommandResult::fail(error)); return; }
    if (at.world->name != objects.world_name || at.directory != directory) { end(s, CommandResult::fail("another world was opened meanwhile")); return; }
    static constexpr std::array<std::string_view, 4> kLayers{"sculpt", "paint", "holes", "blend"};  // by EditLayer
    Array tiles, chunks;
    for (const tr::TileDiff& t : result.edit.tiles)
        tiles.emplace_back(Object{{"chunk", Value(std::string(platform::file_name(t.directory)))}, {"layer", Value(std::string(kLayers[static_cast<std::size_t>(t.layer)]))},
            {"region", Value(Array{Value(std::int64_t{t.region.x0}), Value(std::int64_t{t.region.z0}), Value(std::int64_t{t.region.x1}), Value(std::int64_t{t.region.z1})})}});
    std::vector<ChunkEdit> edits;
    for (auto& [chunk, command] : objects.commands) {
        const std::string name = objects.world_name + "/" + chunk;
        chunks.emplace_back(chunk);
        if (files) {
            if (s.document(name) == nullptr) continue;
            end(s, CommandResult::fail("close the chunk document " + name + " first, or open the world: its objects are written as files"));
            return;
        }
        ChunkEdit e;
        e.document = name;
        e.command = std::move(command);
        if (const auto read = objects.read.find(chunk); read != objects.read.end()) { e.read = std::make_unique<scene::Document>(std::move(objects.documents.find(chunk)->second)); e.issues = std::move(read->second); }
        edits.push_back(std::move(e));
    }
    const std::size_t moved = objects.points.size();
    Object out{{"changed", Value(static_cast<std::int64_t>(result.edit.changed + moved))}, {"heights", Value(static_cast<std::int64_t>(result.heights))}, {"paint", Value(static_cast<std::int64_t>(result.paint))},
        {"holes", Value(static_cast<std::int64_t>(result.holes))}, {"objects", Value(static_cast<std::int64_t>(moved))}, {"objects_off_ground", Value(static_cast<std::int64_t>(objects.off_ground))}, {"buildings", Value(static_cast<std::int64_t>(objects.buildings()))}, {"objects_unmeasured", Value(static_cast<std::int64_t>(objects.unmeasured))},
        {"always_loaded", Value(static_cast<std::int64_t>(objects.always_loaded))}, {"height_offset", Value(result.height_offset)}, {"tiles", Value(std::move(tiles))}, {"object_chunks", Value(std::move(chunks))}};
    CommandResult made = CommandResult::success(Value(std::move(out)));
    if (result.edit.tiles.empty() && result.edit.files.empty() && edits.empty()) { end(s, std::move(made)); return; }
    apply_wide_edit(s, at, std::string(kCopyTitle), std::move(result.edit), std::move(ground), std::move(edits), [self, made = std::move(made)](Session& now, const std::string& stopped) {
        self->end(now, stopped.empty() ? made : CommandResult::fail(stopped));
    });
}

CommandResult terrain_copy(Session& s, const CommandArgs& args) {
    TerrainSubject at;
    std::string error;
    const auto run = std::make_shared<CopyRun>();
    if (!terrain_subject(s, at, error) || !parse_copy(args, run->spec, run->objects.mode, error)) return CommandResult::fail(error);
    tr::CopyTransform pose;
    if (!tr::check_copy(at.doc().terrain(), at.doc().grid(), run->spec, pose, error)) return CommandResult::fail(error);
    if (error = s.edit_refusal(); !error.empty()) return CommandResult::fail(error);
    if (error = s.read_only_reason(at.world->name); !error.empty()) return CommandResult::fail(error);
    run->files = s.world_editing() == nullptr;
    run->directory = at.directory;
    run->folder = s.project_folder();
    run->root = at.root;
    run->params = args.params;
    run->ground = ground_baseline(s, at);
    run->objects.world_name = at.world->name;
    run->objects.world = std::make_shared<const scene::Document>(at.doc().copy());
    if (run->objects.mode != CopyObjects::None)
        for (const auto& d : s.documents()) {
            if (d->doc->is_prefab() && d->dirty) {
                if (const scene::DocumentEntry* entry = s.project()->document(d->name); entry != nullptr) run->objects.prefabs.emplace(entry->path, d->doc->copy());
            } else if (!run->files && d->name.starts_with(at.world->name + "/")) {
                run->objects.documents.emplace(d->name.substr(at.world->name.size() + 1), d->doc->copy());
            }
        }
    const Session::Aside how{.client = true, .edits = true, .yields = true};
    run->beside = s.goes_beside(how);
    if (!s.look_beside_frame(std::string(kCopyTitle), [run](core::Work& work) { run->compute(work); }, [run](Session& now, bool cancelled) { run->computed(now, cancelled, run); }, error, how)) return CommandResult::fail(error);
    if (run->done) return run->answer;
    CommandResult r = CommandResult::success(Value(Object{{"running", Value(true)}}));
    r.later = [run](Session&, CommandResult& out) { if (run->done) out = run->answer; return run->done; };
    return r;
}

Object placement(const tr::CopySpec& c, CopyObjects objects) {
    return Object{{"target_x", Value(c.target_x)}, {"target_z", Value(c.target_z)}, {"angle", Value(c.angle)}, {"scale", Value(c.scale)},
        c.fit_edge ? std::pair<std::string, Value>{"fit_edge", Value(true)} : std::pair<std::string, Value>{"height_offset", Value(static_cast<double>(c.height_offset))},
        {"falloff", Value(static_cast<double>(c.falloff))}, {"falloff_curve", Value(std::string(kTerrainFalloffNames[static_cast<std::size_t>(c.falloff_curve)]))},
        {"blend", Value(std::string(kTerrainCopyBlendNames[static_cast<std::size_t>(c.blend)]))}, {"strength", Value(static_cast<double>(c.strength))},
        {"heights", Value(c.heights)}, {"paint", Value(c.paint)}, {"holes", Value(c.holes)}, {"objects", Value(std::string(kTerrainCopyObjectNames[static_cast<std::size_t>(objects)]))}};
}

// The tool's side: the outline as the source, and the pose its gizmo drags.
CommandResult copy_mode(Session& s, const CommandArgs& args) {
    TerrainEditing* editing = scene_view(s).terrain_editing();
    if (editing == nullptr) return CommandResult::fail("no streamed world with terrain is open: world.open");
    TerrainCopyMode& c = terrain_brush(s).copy;
    std::string error;
    bool active = c.active;
    tr::CopySpec checked = c.spec;
    CopyObjects objects = c.objects;
    if (!flag(args, "active", active, error) || !parse_placement(args, checked, objects, false, error)) return CommandResult::fail(error);
    if (active && !c.active && !editing->copy_enter(error)) return CommandResult::fail(error);
    if (!active) editing->copy_leave();
    (void)parse_placement(args, c.spec, c.objects, false, error);  // entering chose the pose the parameters change
    if (c.spec.fit_edge && args.get("fit_edge") != nullptr) c.spec.height_offset = 0;
    else if (args.get("height_offset") != nullptr) c.spec.fit_edge = false;
    editing->copy_place();
    s.touch("tool");
    Object out{{"active", Value(c.active)}};
    for (auto& field : placement(c.spec, c.objects)) out.push_back(std::move(field));
    if (!c.issue.empty()) out.emplace_back("issue", Value(c.issue));
    return CommandResult::success(Value(std::move(out)));
}

CommandResult copy_apply(Session& s, const CommandArgs&) {
    TerrainEditing* editing = scene_view(s).terrain_editing();
    const TerrainBrush& b = terrain_brush(s);
    if (editing == nullptr || !b.copy.active) return CommandResult::fail("no copy stands on the gizmo: terrain.copy.mode active=true");
    if (!b.copy.issue.empty()) return CommandResult::fail(b.copy.issue);
    const tr::Polygon source = outline_polygon(b.outline);
    const auto ring = [](const std::vector<tr::Point2>& r) { Array a; for (const tr::Point2& p : r) a.emplace_back(Array{Value(p.x), Value(p.z)}); return Value(std::move(a)); };
    Array holes;
    for (const std::vector<tr::Point2>& h : source.holes) holes.push_back(ring(h));
    Object params = placement(b.copy.spec, b.copy.objects);
    params.emplace(params.begin(), "region", Value(Object{{"outline", ring(source.outline)}, {"holes", Value(std::move(holes))}}));
    // run from here it would be a part of this command, which nothing leaves its frame for
    CommandArgs call;
    call.command = "terrain.copy";
    call.params = Value(std::move(params));
    // the one that waits is laid down where the gizmo stands now, not where it stands by then
    if (s.saves_beside() && !s.files_running().empty()) return in_turn(s, "terrain.copy", call);
    CommandResult r = s.goes_beside({.client = true, .edits = true}) ? terrain_copy(s, call) : s.run(call.command, call.params);
    if (r.ok && !r.later) editing->copy_landed();
    return r;
}

constexpr CommandParam kPlace[] = {
    {"target_x", "number", "where the middle of the source's bounds lands, x in global samples", true},
    {"target_z", "number", "the same, z", true},
    {"angle", "number", "degrees from +x towards +z, default 0; whole quarter turns lay samples onto samples"},
    {"scale", "number", "of the ground plan and the objects, 0.01 to 100, default 1; heights keep their metres"},
    {"height_offset", "number", "metres added to the copied heights, default 0; or fit_edge"},
    {"fit_edge", "bool", "the height offset that brings the copy's edge onto the target's ground, in the mean; default false"},
    {"falloff", "number", "metres at the target the copy fades in from its edge, default 0"},
    {"falloff_curve", "string", "constant, linear or smooth (default)"},
    {"blend", "string", "of the heights: replace (default), add, min or max"},
    {"strength", "number", "of the whole copy, 0 to 1, default 1"},
    {"heights", "bool", "copies the heights, default true"},
    {"paint", "bool", "copies the painted layers, default true"},
    {"holes", "bool", "copies the holes, default true"},
    {"objects", "string", "none (default), copy or move: the objects of the chunks' documents standing in the source"},
};
constexpr CommandParam kCopy[] = {
    {"rect", "object", "the source: {x, z, width, depth} in global samples; or region"},
    {"region", "object", "the source: {outline: [[x, z], ...], holes?: [[[x, z], ...]], falloff_in?: m, falloff_out?: m} in global samples, its falloffs in metres at the target; or rect"},
    kPlace[0], kPlace[1], kPlace[2], kPlace[3], kPlace[4], kPlace[5], kPlace[6], kPlace[7], kPlace[8], kPlace[9], kPlace[10], kPlace[11], kPlace[12], kPlace[13],
};
constexpr CommandParam kMode[] = {
    {"active", "bool", "the outline as the source of a copy that stands on the gizmo, or back to the outline"},
    {"target_x", "number", "where the middle of the outline's bounds lands, x in global samples; a whole quarter turn at scale 1 takes the nearest place where samples lie on samples"},
    {"target_z", "number", "the same, z"},
    kPlace[2], kPlace[3],
    {"height_offset", "number", "metres added to the copied heights; turns fit_edge off"},
    {"fit_edge", "bool", "the height offset that brings the copy's edge onto the target's ground, in the mean; sets height_offset to 0"},
    {"falloff", "number", "metres at the target the copy fades in from its edge, 12 at first"},
    kPlace[7], kPlace[8], kPlace[9], kPlace[10], kPlace[11], kPlace[12], kPlace[13],
};
constexpr CommandParam kNoParams[] = {{"", "", "", false}};

}  // namespace

void link_terrain_copy_commands() noexcept {}

}  // namespace jage::editor

JAGE_EDITOR_COMMAND("terrain.copy", "Copy Terrain Area", "Terrain", "", "lays a rectangle or an outlined area of the ground, with its objects on request, down elsewhere, turned and scaled, as one undo step", jage::editor::kCopy, &jage::editor::terrain_copy, true, true, true, None);
JAGE_EDITOR_COMMAND("terrain.copy.mode", "Terrain Copy on the Gizmo", "Terrain", "", "takes the Terrain tool's outline as the source of a copy that is moved and turned on the gizmo, and sets its pose and what goes along; answers them", jage::editor::kMode, &jage::editor::copy_mode, true, false, false, None);
JAGE_EDITOR_COMMAND("terrain.copy.apply", "Lay Down Terrain Copy", "Terrain", "", "the copy on the gizmo as one terrain.copy", jage::editor::kNoParams, &jage::editor::copy_apply, true, true, false, None);
