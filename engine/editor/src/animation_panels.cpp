// Animation editor commands (anim.*) and the Animation Graph, Animation Timeline and Avatar panels (manual chapter 32, "Editor").
// Every panel action is one command, so `jage edit` and the MCP server do what the panels do.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <utility>

#include "animation_docs.hpp"
#include "animation_graph.hpp"
#include "edit_step.hpp"
#include "animation_docs.hpp"
#include "jage/core/file_format.hpp"
#include "jage/animation/clip_solve.hpp"
#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/constraint.hpp"
#include "jage/animation/hands.hpp"
#include "jage/animation/ik.hpp"
#include "jage/animation/loop_time.hpp"
#include "jage/animation/motion_matching.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/record.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/posture.hpp"
#include "jage/animation/tools.hpp"
#include "cloth_editor.hpp"
#include "held_prefabs.hpp"
#include "pose_views.hpp"
#include "document_world.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/assets/assets.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/ragdoll.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/choices.hpp"

namespace jage::editor {
void name_play_entities(const ecs::World& world, const scene::Instantiated& inst);  // session.cpp
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace an = animation;

std::string assets_dir(Session& s) {
    if (assets::Database* db = s.assets()) return std::string(db->assets_dir());
    return platform::join(s.project_folder(), "assets");
}

// the undo history of every animation document: its text before and after each edit
struct HistoryStep { std::uint64_t serial = 0; std::string before, after; };
struct History { std::vector<HistoryStep> undo, redo; };
struct Histories { std::map<std::string, History> files; std::string project; };
// the histories of the session's project: another project's go when this one is asked for
std::map<std::string, History>& histories(Session& s) {
    static Histories h;
    if (h.project != s.project_folder()) { h.files.clear(); h.project = s.project_folder(); }
    return h.files;
}
std::size_t history_bytes(const std::map<std::string, History>& files) {
    std::size_t bytes = 0;
    for (const auto& [file, h] : files) {
        for (const HistoryStep& st : h.undo) bytes += st.before.size() + st.after.size() + sizeof st;
        for (const HistoryStep& st : h.redo) bytes += st.before.size() + st.after.size() + sizeof st;
    }
    return bytes;
}
// over the user's undo limit the oldest undo text of any file goes first, never one of a file's newest kUndoStepsKept
void trim_histories(Session& s, std::map<std::string, History>& files, const History& keep) {
    std::size_t gone = 0;
    for (std::size_t held = history_bytes(files); held > s.undo_megabytes << 20; ++gone) {
        History* oldest = nullptr;
        for (auto& [file, h] : files) {
            if (h.undo.size() <= Session::kUndoStepsKept) continue;
            if (oldest == nullptr || h.undo.front().serial < oldest->undo.front().serial) oldest = &h;
        }
        if (oldest == nullptr) break;
        held -= oldest->undo.front().before.size() + oldest->undo.front().after.size() + sizeof(HistoryStep);
        oldest->undo.erase(oldest->undo.begin());
    }
    if (gone != 0) s.log(core::Severity::Info, "animation", "Undo: the " + std::to_string(gone) + " oldest animation steps are gone, they held more than " + std::to_string(s.undo_megabytes) + " MB (Settings, Undo memory)");
    std::erase_if(files, [&](const auto& f) { return &f.second != &keep && f.second.undo.empty() && f.second.redo.empty(); });
}
std::uint64_t next_history_serial() { static std::uint64_t serial = 0; return ++serial; }

}  // namespace

namespace anim_docs {
// a file below assets/ as assets_path checks it; empty when refused
std::string file_of(Session& s, const std::string& path) { std::string full, error; return assets_path(s, "path", path, full, error) ? full : std::string(); }
bool below_assets(Session& s, const std::string& path, std::string_view ext) { return !path.empty() && path.ends_with(ext) && !file_of(s, path).empty(); }

bool read_doc(Session& s, const std::string& path, Value& v, std::string& error, std::string* raw, std::optional<core::ContentHash>* read_as) {
    std::string bytes;
    std::optional<core::ContentHash> hash;
    if (!read_guarded_file(s, "assets/" + path, bytes, hash, error)) return false;
    if (!hash.has_value()) { error = "cannot read " + file_of(s, path); return false; }
    core::json::ParseError pe;
    if (!core::json::parse(bytes, v, pe)) { error = file_of(s, path) + ": " + pe.message; return false; }
    if (raw != nullptr) *raw = std::move(bytes);
    if (read_as != nullptr) *read_as = hash;
    return true;
}
CommandResult write_doc(Session& s, const std::string& path, const Value& doc, const std::string& before, std::optional<core::ContentHash> read_as, Value result) {
    const std::string file = file_of(s, path);
    const std::string text = core::json::write(doc) + "\n";
    std::string error;
    EditStep step(s, "Edit " + std::string(platform::file_name(path)), "animation " + path);
    if (!step.write("assets/" + path, text, read_as, error) || !step.done(error)) return CommandResult::fail("cannot write " + path + ": " + error);
    std::map<std::string, History>& files = histories(s);
    History& h = files[file];
    h.undo.push_back(HistoryStep{next_history_serial(), before, text});
    h.redo.clear();
    trim_histories(s, files, h);
    s.touch("animation");
    // a new file is an asset at once: the next command may name it
    if (!read_as.has_value() && s.assets() != nullptr && !take_in(s, {path}, error)) return CommandResult::fail(path + " is written, but the asset manifest was not: " + error);
    if (result.type() != Type::Object) result = Value(Object{});
    result.set("path", Value(path));
    return CommandResult::success(std::move(result));
}

bool is_asset_id(std::string_view t) { return t.size() == 16 && std::all_of(t.begin(), t.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }); }
// the record of the asset a path below the assets folder names, or null with the error
std::shared_ptr<const assets::AssetRecord> record_at(Session& s, std::string_view what, const std::string& path, std::string& error) {
    assets::Database* db = s.assets();
    if (db == nullptr) { error = "no asset database: open a project first"; return nullptr; }
    const auto hold = s.asset_lock();
    const auto r = path.find("..") == std::string::npos && !path.starts_with("/") ? db->find_path(path) : nullptr;
    if (r == nullptr) error = std::string(what) + " " + path + " names no asset (a graph takes an asset id of 16 hex digits or a path below the assets folder; a new file needs a rescan)";
    return r;
}
// the asset id a graph stores for a clip: an id as given, a .clip.json's own id, or the id of a model's take (`ref` the model, `take` the clip in it)
bool clip_id_of(Session& s, const std::string& ref, const std::string& take, std::string& id, std::string& error) {
    if (is_asset_id(ref)) {
        if (!take.empty()) { error = "clip_name names a take of a model; clip is an asset id already"; return false; }
        id = assets::AssetId::parse(ref).str();
        return true;
    }
    const auto r = record_at(s, "clip", ref, error);
    if (r == nullptr) return false;
    std::vector<const assets::SubAsset*> takes;
    for (const assets::SubAsset& sub : r->subassets) if (sub.name.starts_with("clip:")) takes.push_back(&sub);
    if (takes.empty()) {
        if (!ref.ends_with(".clip.json")) { error = ref + " is no clip (a .clip.json, or a model with clips)"; return false; }
        if (!take.empty()) { error = ref + " is one clip; clip_name names a take of a model"; return false; }
        id = r->id.str();
        return true;
    }
    std::string names;
    for (const assets::SubAsset* t : takes) names += (names.empty() ? "" : ", ") + t->name.substr(5);
    if (take.empty() && takes.size() > 1) { error = ref + " has " + std::to_string(takes.size()) + " clips, name one with clip_name: " + names; return false; }
    for (const assets::SubAsset* t : takes) if (take.empty() || t->name.substr(5) == take) { id = t->id.str(); return true; }
    error = ref + " has no clip " + take + "; its clips: " + names;
    return false;
}
// the asset id a layer stores for an avatar mask: empty (every bone), an id as given, or the id of an .avatarmask.json
bool mask_id_of(Session& s, const std::string& ref, std::string& id, std::string& error) {
    if (ref.empty() || is_asset_id(ref)) { id = ref.empty() ? ref : assets::AssetId::parse(ref).str(); return true; }
    const auto r = record_at(s, "mask", ref, error);
    if (r == nullptr) return false;
    if (!ref.ends_with(".avatarmask.json")) { error = ref + " is no avatar mask (an .avatarmask.json)"; return false; }
    id = r->id.str();
    return true;
}
}  // namespace anim_docs

namespace {
using namespace anim_docs;

// The clips and the rig of a model as its import wrote them, the ones asked for last kept: a timeline asks for the same take every frame it plays.
struct Motion { std::vector<an::Clip> clips; an::Skeleton rig; std::string error; };
struct HeldMotions : CommandState {
    std::vector<std::pair<std::string, std::shared_ptr<const Motion>>> newest;
    std::set<std::string> reading;
    std::uint64_t project = 0;  // the opening they are of
};
constexpr std::size_t kMotionsHeld = 4;

using MotionThen = std::function<CommandResult(Session&, const Motion&)>;
// `then` with the clips of a model or a .clip.json; a window reads a model beside its frames.
CommandResult clips_first(Session& s, const CommandArgs& a, const std::string& path, MotionThen then) {
    const auto read = std::make_shared<Motion>();
    const auto load = [read, path, project = s.project_folder()] {
        if (!an::project_clips_of(project, path, read->clips, &read->rig, read->error) && read->error.empty()) read->error = "cannot read " + path;
        return CommandResult::success();
    };
    const auto go = [then = std::move(then)](Session& to, const Motion& m) { return m.error.empty() ? then(to, m) : CommandResult::fail(m.error); };
    if (path.ends_with(".json") || !s.saves_beside()) { (void)load(); return go(s, *read); }
    std::string key = s.project_folder() + "|" + path;
    if (s.assets() != nullptr) {
        const auto hold = s.asset_lock();
        if (const auto r = s.assets()->find_path(path)) key += "|" + r->intermediate_dir;
    }
    const auto held = [](Session& of) -> auto& {
        std::unique_ptr<CommandState>& slot = of.command_state("anim.motions");
        if (slot == nullptr) slot = std::make_unique<HeldMotions>();
        auto& motions = static_cast<HeldMotions&>(*slot);
        if (std::exchange(motions.project, of.project_revision()) != of.project_revision()) { motions.newest.clear(); motions.reading.clear(); }
        return motions;
    };
    const std::vector<std::pair<std::string, std::shared_ptr<const Motion>>>& there = held(s).newest;
    if (const auto it = std::ranges::find(there, key, [](const auto& m) { return m.first; }); it != there.end()) return go(s, *it->second);
    // who asks for the clips a job already reads waits for that job
    if (!held(s).reading.insert(key).second) return run_when(s, a.command, a, [held, key](Session& to) { return !held(to).reading.contains(key); });
    return answer_beside(s, a, "Read the clips of " + std::string(platform::file_name(path)), load, [read, key, held, go](Session& to, CommandResult) {
        auto& newest = held(to).newest;
        held(to).reading.erase(key);
        newest.insert(newest.begin(), {key, read});
        if (newest.size() > kMotionsHeld) newest.pop_back();
        return go(to, *read);
    });
}

// the `index` a command names, a whole number below `count`; every other value is refused by its name
bool index_of(const CommandArgs& a, std::size_t count, std::string_view what, std::size_t& out, std::string& error) {
    std::uint64_t i = 0;
    if (a.get("index") == nullptr) { error = "index names the " + std::string(what); return false; }
    if (!a.whole("index", 0, 0, 1u << 24, i, error)) return false;
    if (i >= count) { error = "no " + std::string(what) + " " + std::to_string(i); return false; }
    out = static_cast<std::size_t>(i);
    return true;
}

constexpr CommandParam kDoc[] = {{"path", "string", "an animation document below the assets folder (.animgraph.json, .clip.json, .avatar.json, .posedb.json)", true}, {"live", "bool", "while playing: a step among the edits of the running graph that wait for anim.graph.keep", false}};
constexpr CommandParam kClip[] = {{"clip", "string", "a model file or a .clip.json below the assets folder", true}, {"name", "string", "one clip of a model", false}};
constexpr CommandParam kClipEvent[] = {{"path", "string", "a .clip.json below the assets folder", true}, {"time", "number", "seconds", true}, {"name", "string", "the event (Unity's function name)", true}, {"float", "number", "its float value", false}, {"int", "number", "its int value", false}, {"string", "string", "its string value", false}};
constexpr CommandParam kClipMarker[] = {{"path", "string", "a .clip.json below the assets folder", true}, {"time", "number", "seconds", true}, {"name", "string", "the marker", true}};
constexpr CommandParam kClipWarp[] = {{"path", "string", "a .clip.json or a model below the assets folder", true}, {"name", "string", "the model's take (a model with one take needs none)", false},
                                      {"index", "number", "the window to change (default: a new window)", false}, {"target", "string", "the target the game sets", false},
                                      {"start", "number", "clip seconds", false}, {"end", "number", "clip seconds", false},
                                      {"min_scale", "array", "the smallest scale per axis x, y, z of the character's frame (default 0.5 each)", false},
                                      {"max_scale", "array", "the largest scale per axis (default 2 each)", false}, {"max_offset", "number", "metres along an axis the clip travels less than 0.1 m along (default 0.1)", false},
                                      {"max_turn", "number", "degrees beyond the clip's own turn (default 45)", false}, {"pin", "string", "a hand or foot held on the target (empty: none)", false},
                                      {"pin_offset", "array", "the hold in the target's frame", false}, {"pin_start", "number", "clip seconds", false}, {"pin_end", "number", "clip seconds", false},
                                      {"pin_blend", "number", "seconds the hold grows and lets go (default 0.1)", false}};
constexpr CommandParam kClipWarpIndex[] = {{"path", "string", "a .clip.json or a model below the assets folder", true}, {"name", "string", "the model's take", false}, {"index", "number", "the window", true}};
constexpr CommandParam kClipContact[] = {{"path", "string", "a .clip.json or a model below the assets folder", true}, {"name", "string", "the model's take (a model with one take needs none)", false}, {"index", "number", "the contact to change; none adds one", false}, {"limb", "string", "foot.L, foot.R, hand.L, hand.R; four legs: foot.FL, foot.FR, foot.BL, foot.BR", false}, {"part", "string", "heel or ball; a new foot contact without it is both", false}, {"from", "number", "seconds the contact begins", false}, {"to", "number", "seconds it ends; before from: over a loop's end", false}, {"on", "string", "a hand: the avatar slot, bone or socket that carries what it holds; empty: a place in the world", false}};
constexpr CommandParam kClipContactIndex[] = {{"path", "string", "a .clip.json or a model below the assets folder", true}, {"name", "string", "the model's take", false}, {"index", "number", "the contact", true}};
constexpr CommandParam kClipFindContacts[] = {{"path", "string", "a .clip.json or a model below the assets folder", true}, {"name", "string", "the model's take (a model with one take needs none)", false}, {"avatar", "string", "the .avatar.json or the model of the clip's rig; a model's take needs none", false}};
constexpr CommandParam kClipCheck[] = {{"clip", "string", "a .clip.json or a model below the assets folder", true}, {"name", "string", "one clip of a model", false}, {"avatar", "string", "the .avatar.json or the model of the clip's rig; a model's take needs none", false}, {"source", "string", "the clip it was carried over from, for the hands' miss and the turn speeds", false}, {"source_name", "string", "that clip's name in its model (default: the clip's own)", false}, {"source_avatar", "string", "the avatar of the source's rig", false}};
constexpr CommandParam kClipSolve[] = {{"path", "string", "a .clip.json or a model below the assets folder", true}, {"name", "string", "one clip of a model", false}, {"avatar", "string", "the .avatar.json or the model of the clip's rig; a model's take needs none", false}, {"moves", "array", "contacts at a new place: {limb: foot.L, time: a second within the contact, by: [x, y, z] metres}; a hand on a slot moves in that bone's frame", false}, {"end", "array", "the end point of the way moved by [x, y, z] metres", false}, {"end_turn", "number", "and turned by degrees about up", false}, {"out", "string", "the .clip.json to write (default: the one it changes; a model's take needs one)", false}};
constexpr CommandParam kClipRetarget[] = {{"clip", "string", "a .clip.json or a model below the assets folder", true}, {"name", "string", "one clip of a model", false}, {"source_avatar", "string", "the .avatar.json or the model of the clip's rig; a model's take needs none", false}, {"avatar", "string", "the .avatar.json or the model of the body it goes to", true}, {"path", "string", "the .clip.json to write below the assets folder", true}, {"contacts", "string", "solve (default: feet and grips keep still) or off (the joints' turns alone)", false}, {"places", "string", "moved (default: steps in the body's own size) or kept (the source's metres)", false}};
constexpr CommandParam kClipIndex[] = {{"path", "string", "a .clip.json below the assets folder", true}, {"index", "number", "the event's index", true}};
constexpr CommandParam kIkList[] = {{"id", "string", "local id of one character (default: every one with a solver)", false}};
constexpr CommandParam kIkBake[] = {{"path", "string", "the .clip.json to write below the assets folder", true}, {"id", "string", "local id of the character with the Animator (default: the primary selection)", false},
                                    {"clip", "string", "a model file or a .clip.json to play under the solvers (default: the animator's own graph)", false}, {"clip_name", "string", "one take of a model", false},
                                    {"seconds", "number", "how long (default: the clip's duration)", false}, {"rate", "number", "keys per second, 1 to 240 (default 30)", false},
                                    {"name", "string", "the clip's name (default: the file's)", false}, {"loop", "bool", "the clip repeats (default: as the source clip)", false}};
constexpr CommandParam kPose[] = {{"clip", "string", "a model file or a .clip.json below the assets folder", true}, {"name", "string", "one clip of a model", false}, {"rig", "string", "the model whose skeleton poses (default: the clip's model)", false}, {"time", "number", "seconds", false}};
constexpr CommandParam kHandsCatalog[] = {{"library", "string", "a hand library folder (catalog.json, bindings.json, objects.json and the glTF bank) below the project or absolute", true},
                                         {"take", "string", "one take with its object path", false}, {"group", "string", "only the takes of a group", false}};
constexpr CommandParam kHandsImport[] = {{"library", "string", "a hand library folder below the project or absolute, with its LICENSE beside it or one folder above", true},
                                         {"avatar", "string", "the target's .avatar.json below the assets folder", false}, {"model", "string", "the target model below the assets folder, mapped onto humanoid, when no avatar is given", false},
                                         {"out", "string", "the folder below the assets folder the clips, masks and notice go to", true}, {"takes", "array", "take ids (default every take)", false},
                                         {"side", "string", "l, r or both (default both)", false}, {"wrist", "bool", "the wrist layer on the hand bone too", false},
                                         {"prop", "string", "the entity below the animator whose Attachment follows a carried prop's object path (default none)", false}};
constexpr CommandParam kAvatar[] = {{"path", "string", "a .avatar.json below the assets folder", true}};
constexpr CommandParam kAvatarNew[] = {{"model", "string", "a model below the assets folder", true}, {"path", "string", "the .avatar.json to write", true}, {"profile", "string", "humanoid, humanoid-24, quadruped (default humanoid)", false}};
constexpr CommandParam kSlot[] = {{"path", "string", "a .avatar.json below the assets folder", true}, {"slot", "string", "the profile slot", true}, {"bone", "string", "the rig's bone (empty: unmapped)", true}, {"locked", "bool", "keep the slot when the mapper runs again (default true)", false}};
constexpr CommandParam kLive[] = {{"entity", "number", "one animator entity (default: every animator of the play world)", false}};
constexpr CommandParam kPoseDbPath[] = {{"path", "string", "a .posedb.json below the assets folder", true}};
constexpr CommandParam kPoseDbNew[] = {{"path", "string", "the new .posedb.json below the assets folder", true}, {"name", "string", "database name (default: file stem)", false}, {"avatar", "string", "avatar asset id (16 hex) or .avatar.json below assets", false}, {"sample_rate", "number", "sampling rate in Hz (default 30)", false}};
constexpr CommandParam kPoseDbTags[] = {{"path", "string", "a .posedb.json below the assets folder", true}, {"tags", "array", "up to 32 names, of tag_mask's bits 1, 2, 4, 8 and so on; an empty one stays a number", true}};
constexpr CommandParam kPoseDbAddClip[] = {{"path", "string", "a .posedb.json below the assets folder", true}, {"clip", "string", "a .clip.json, model path below assets or 16-hex clip asset id", true}, {"clip_name", "string", "take name when clip names a model", false}, {"tag_mask", "number", "chooser tag bitmask (default 1)", false}, {"loop", "bool", "whether the clip loops (default true)", false}, {"cost_bias", "number", "additive cost bias (default 0)", false}, {"exclude_start", "number", "seconds excluded at start (default 0)", false}, {"exclude_end", "number", "seconds excluded at end (default 0)", false}, {"no_reselection", "bool", "while the clip plays, a search chooses no other frame of it (default false)", false}, {"continuing_bias", "number", "the matcher's continuing_bias while the clip plays (default: the component's)", false}};
constexpr CommandParam kPoseDbRemoveClip[] = {{"path", "string", "a .posedb.json below the assets folder", true}, {"index", "number", "zero-based clip entry index to remove", true}};
constexpr CommandParam kPlay[] = {{"entity", "number", "the animator entity in the play world", true}, {"state", "string", "the state's name or path", true}, {"layer", "number", "the layer (default 0)", false}, {"time", "number", "normalised time", false}, {"fade", "number", "a cross-fade in seconds (default: none)", false}};
constexpr CommandParam kSet[] = {{"entity", "number", "the animator entity in the play world", true}, {"parameter", "string", "the parameter", true}, {"value", "number", "its value (bools and triggers 0 or 1)", true}};

CommandResult undo_redo(Session& s, const CommandArgs& a, bool undo) {
    const std::string path = a.str("path");
    if (path.empty() || path.find("..") != std::string::npos) return CommandResult::fail("path must name an animation document below the assets folder");
    if (a.flag("live")) return step_live_graph(s, path, undo);
    std::map<std::string, History>& files = histories(s);
    const auto found = files.find(file_of(s, path));
    if (found == files.end() || (undo ? found->second.undo.empty() : found->second.redo.empty())) return CommandResult::fail(undo ? "nothing to undo" : "nothing to redo");
    History& h = found->second;
    const std::string rel = "assets/" + path;
    std::string now, error;
    std::optional<core::ContentHash> now_hash;
    if (!read_guarded_file(s, rel, now, now_hash, error)) return CommandResult::fail(error);
    const HistoryStep top = undo ? h.undo.back() : h.redo.back();
    const std::string& expected = undo ? top.after : top.before;
    const std::string& target = undo ? top.before : top.after;
    std::optional<FilesChoice> choice = s.files_choice;
    if (now != expected) {
        if (!choice && s.ask_changed_files && !s.asks_nobody()) {
            choice = s.ask_changed_files(rel + " was changed since", true);
            if (!choice) return CommandResult::fail("cancelled, nothing was changed");
        }
        if (!choice) return CommandResult::fail(rel + " was changed since\nnothing was changed; files=leave keeps this file as it is, files=replace takes it along, files=skip steps past the file");
        if (choice == FilesChoice::Skip || choice == FilesChoice::Leave) {
            if (undo) { h.undo.pop_back(); h.redo.push_back(top); } else { h.redo.pop_back(); h.undo.push_back(top); }
            trim_histories(s, files, h);
            s.touch("animation");
            return CommandResult::success(obj({{"path", Value(path)}}));
        }
    }
    if (!(target.empty() && !now_hash.has_value())) {
        GuardedOptions opts;
        opts.passing = false;
        opts.allow_play = true;
        GuardedWrite gw{rel, target, now_hash, target.empty()};
        if (!write_guarded_files(s, std::string(undo ? "Undo " : "Redo ") + std::string(platform::file_name(path)), {std::move(gw)}, error, opts))
            return CommandResult::fail(error);
    }
    if (undo) {
        h.undo.pop_back();
        h.redo.push_back(HistoryStep{next_history_serial(), target, now});
    } else {
        h.redo.pop_back();
        h.undo.push_back(HistoryStep{next_history_serial(), now, target});
    }
    trim_histories(s, files, h);
    s.touch("animation");
    return CommandResult::success(obj({{"path", Value(path)}}));
}
CommandResult cmd_undo(Session& s, const CommandArgs& a) { return undo_redo(s, a, true); }
CommandResult cmd_redo(Session& s, const CommandArgs& a) { return undo_redo(s, a, false); }

// clips: the summary of a model's clips or a .clip.json, their events and markers
CommandResult cmd_clip_get(Session& s, const CommandArgs& a) {
    const std::string clip = a.str("clip");
    if (clip.empty() || clip.find("..") != std::string::npos) return CommandResult::fail("clip must name a model or a .clip.json below the assets folder");
    return clips_first(s, a, clip, [clip, only = a.str("name")](Session&, const Motion& m) {
        Array rows;
        for (const an::Clip& c : m.clips) if (only.empty() || c.name == only) rows.emplace_back(an::clip_summary(c));
        if (rows.empty()) return CommandResult::fail(only.empty() ? clip + " has no clips" : "no clip " + only + " in " + clip);
        return CommandResult::success(obj({{"clip", Value(clip)}, {"clips", Value(std::move(rows))}}));
    });
}
template <typename F> CommandResult edit_clip(Session& s, const CommandArgs& a, F&& op) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, ".clip.json")) return CommandResult::fail("path must name a .clip.json below the assets folder (a model's clips change in the model)");
    Value v;
    std::string error, before;
    std::optional<core::ContentHash> read_as;
    if (!read_doc(s, path, v, error, &before, &read_as)) return CommandResult::fail(error);
    an::ClipSource c;
    if (!an::clip_from_json(v, c, error)) return CommandResult::fail(error);
    Value result = Value(Object{});
    if (!op(c, error, result)) return CommandResult::fail(error);
    return write_doc(s, path, an::clip_to_json(c), before, read_as, std::move(result));
}
CommandResult cmd_clip_add_event(Session& s, const CommandArgs& a) {
    return edit_clip(s, a, [&](an::ClipSource& c, std::string& error, Value& result) {
        const float t = static_cast<float>(a.num("time", -1));
        if (t < 0 || t > c.duration + 1e-4f) { error = "time must lie in the clip (0.." + std::to_string(c.duration) + " s)"; return false; }
        if (a.str("name").empty()) { error = "an event needs a name"; return false; }
        an::ClipEvent e{t, a.str("name"), static_cast<float>(a.num("float", 0)), static_cast<std::int32_t>(a.num("int", 0)), a.str("string")};
        const auto at = std::upper_bound(c.events.begin(), c.events.end(), t, [](float x, const an::ClipEvent& y) { return x < y.time; });
        result.set("index", num(static_cast<double>(at - c.events.begin())));
        c.events.insert(at, std::move(e));
        return true;
    });
}
CommandResult cmd_clip_remove_event(Session& s, const CommandArgs& a) {
    return edit_clip(s, a, [&](an::ClipSource& c, std::string& error, Value&) {
        std::size_t i = 0;
        if (!index_of(a, c.events.size(), "event", i, error)) return false;
        c.events.erase(c.events.begin() + static_cast<std::ptrdiff_t>(i));
        return true;
    });
}
CommandResult cmd_clip_add_marker(Session& s, const CommandArgs& a) {
    return edit_clip(s, a, [&](an::ClipSource& c, std::string& error, Value&) {
        const float t = static_cast<float>(a.num("time", -1));
        if (t < 0 || t > c.duration + 1e-4f) { error = "time must lie in the clip"; return false; }
        if (a.str("name").empty()) { error = "a marker needs a name"; return false; }
        c.markers.push_back(an::ClipMarker{t, a.str("name")});
        std::stable_sort(c.markers.begin(), c.markers.end(), [](const an::ClipMarker& x, const an::ClipMarker& y) { return x.time < y.time; });
        return true;
    });
}

// warp windows: a .clip.json's `warp`, or a model take's `warp` import setting through asset.settings.set
template <typename F> CommandResult edit_take_warp(Session& s, const std::string& path, const std::string& take, const std::vector<an::Clip>& clips, const F& op) {
    const an::Clip* clip = nullptr;
    for (const an::Clip& c : clips) if (take.empty() ? clips.size() == 1 : c.name == take) clip = &c;
    if (clip == nullptr) {
        std::string names;
        for (const an::Clip& c : clips) names += (names.empty() ? "" : ", ") + c.name;
        return CommandResult::fail(take.empty() ? path + " has several takes, name one: " + names : "no take " + take + " in " + path + " (" + names + ")");
    }
    std::vector<an::WarpWindow> windows = clip->warp;
    Value result = Value(Object{});
    std::string error;
    if (!op(windows, clip->duration, error, result)) return CommandResult::fail(error);
    const CommandResult set = s.run("asset.settings.set", obj({{"path", Value(path)}, {"field", Value("clips." + clip->name)}, {"value", obj({{"warp", assets::warp_windows_to_json(windows)}})}}));
    if (!set.ok) return set;
    result.set("path", Value(path));
    result.set("take", Value(clip->name));
    return CommandResult::success(std::move(result));
}
template <typename F> CommandResult edit_warp(Session& s, const CommandArgs& a, F&& op) {
    const std::string path = a.str("path");
    if (path.ends_with(".clip.json")) return edit_clip(s, a, [&](an::ClipSource& c, std::string& error, Value& result) { return op(c.warp, c.duration, error, result); });
    if (path.empty() || path.find("..") != std::string::npos || path.starts_with("/")) return CommandResult::fail("path must name a .clip.json or a model below the assets folder");
    return clips_first(s, a, path, [path, take = a.str("name"), op = std::forward<F>(op)](Session& to, const Motion& m) { return edit_take_warp(to, path, take, m.clips, op); });
}
bool warp_vector(const Value* v, float out[3]) {
    if (v == nullptr) return true;
    if (v->is_number()) { out[0] = out[1] = out[2] = static_cast<float>(v->as_double()); return true; }
    if (v->type() != core::json::Type::Array || v->as_array().size() != 3) return false;
    for (std::size_t i = 0; i < 3; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = static_cast<float>(v->as_array()[i].as_double()); }
    return true;
}
CommandResult cmd_clip_set_warp(Session& s, const CommandArgs& a) {
    return edit_warp(s, a, [a](std::vector<an::WarpWindow>& list, float duration, std::string& error, Value& result) {
        const bool fresh = a.get("index") == nullptr;
        std::size_t i = list.size();
        if (!fresh && !index_of(a, list.size(), "warp window", i, error)) return false;
        an::WarpWindow w = fresh ? an::WarpWindow{} : list[i];
        if (fresh) w.end = duration;
        if (a.get("target") != nullptr) w.target = a.str("target");
        if (a.get("pin") != nullptr) w.pin = a.str("pin");
        for (const auto& [key, field] : {std::pair<const char*, float*>{"start", &w.start}, {"end", &w.end}, {"max_offset", &w.max_offset}, {"max_turn", &w.max_turn}, {"pin_start", &w.pin_start}, {"pin_end", &w.pin_end}, {"pin_blend", &w.pin_blend}})
            if (a.get(key) != nullptr) *field = static_cast<float>(a.num(key));
        for (const auto& [key, field] : {std::pair<const char*, float*>{"min_scale", w.min_scale}, {"max_scale", w.max_scale}, {"pin_offset", w.pin_offset}})
            if (!warp_vector(a.get(key), field)) { error = std::string(key) + " is a number or an array of three numbers"; return false; }
        if (w.end > duration + 1e-4f) { error = "the window must lie in the clip (0.." + std::to_string(duration) + " s)"; return false; }
        if (fresh) list.push_back(w); else list[i] = w;
        std::vector<an::WarpWindow> checked;
        if (!assets::warp_windows_from_json(assets::warp_windows_to_json(list), checked, error)) return false;
        result.set("index", num(static_cast<double>(i)));
        result.set("warp", assets::warp_windows_to_json(list));
        return true;
    });
}
CommandResult cmd_clip_remove_warp(Session& s, const CommandArgs& a) {
    return edit_warp(s, a, [a](std::vector<an::WarpWindow>& list, float, std::string& error, Value& result) {
        std::size_t i = 0;
        if (!index_of(a, list.size(), "warp window", i, error)) return false;
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
        result.set("warp", assets::warp_windows_to_json(list));
        return true;
    });
}

// contacts: planted feet and held grips, kept as markers of a .clip.json or of a model's take
template <typename F> CommandResult edit_contacts(Session& s, const CommandArgs& a, F&& op) {
    const std::string path = a.str("path");
    const auto change = [op = std::forward<F>(op)](std::vector<an::ClipMarker>& markers, float duration, bool loop, std::string& error, Value& result) {
        std::vector<an::Contact> contacts = an::contacts_of(markers, duration, loop);
        if (!op(contacts, duration, loop, error, result)) return false;
        an::set_contacts(markers, contacts, duration, loop);
        // the index is the one anim.clip.get gives the contact, in the order of the markers
        const std::vector<an::Contact> kept = an::contacts_of(markers, duration, loop);
        if (const Value* i = result.find("index"); i != nullptr) {
            const an::Contact& set = contacts[static_cast<std::size_t>(i->as_double())];
            const auto is = std::ranges::find_if(kept, [&](const an::Contact& c) { return c.limb == set.limb && c.part == set.part && c.on == set.on && std::fabs(c.from - set.from) < 1e-3f; });
            if (is == kept.end()) { error = "the clip's markers do not hold " + an::contact_name(set); return false; }
            result.set("index", num(static_cast<double>(is - kept.begin())));
        }
        result.set("contacts", an::contacts_to_json(kept));
        return true;
    };
    if (path.ends_with(".clip.json")) return edit_clip(s, a, [&](an::ClipSource& c, std::string& error, Value& result) { return change(c.markers, c.duration, c.settings.loop, error, result); });
    if (path.empty() || path.find("..") != std::string::npos || path.starts_with("/")) return CommandResult::fail("path must name a .clip.json or a model below the assets folder");
    return clips_first(s, a, path, [path, take = a.str("name"), change](Session& to, const Motion& m) {
        const an::Clip* clip = nullptr;
        for (const an::Clip& c : m.clips) if (take.empty() ? m.clips.size() == 1 : c.name == take) clip = &c;
        if (clip == nullptr) return CommandResult::fail(take.empty() ? path + " has several takes, name one" : "no take " + take + " in " + path);
        std::vector<an::ClipMarker> markers = clip->markers;
        const bool had = an::has_contact_markers(markers);
        Value result = Value(Object{});
        std::string error;
        if (!change(markers, clip->duration, clip->settings.loop, error, result)) return CommandResult::fail(error);
        std::vector<assets::TakeMarker> kept;
        for (const an::ClipMarker& k : markers) kept.push_back(assets::TakeMarker{k.time, k.name});
        Value settings = obj({{"markers", assets::take_markers_to_json(kept)}});
        // a take whose last contact went has none: the import looks for no others until one is set again
        if (const bool has = an::has_contact_markers(markers); has != had) settings.set("contacts", has ? Value() : Value("off"));
        const CommandResult set = to.run("asset.settings.set", obj({{"path", Value(path)}, {"field", Value("clips." + clip->name)}, {"value", settings}}));
        if (!set.ok) return set;
        result.set("path", Value(path));
        result.set("take", Value(clip->name));
        return CommandResult::success(std::move(result));
    });
}
// whether two contacts of one part of a limb stand at the same time; one may begin where the other ends
bool contacts_meet(const an::Contact& a, const an::Contact& b, float duration) {
    if (a.limb != b.limb || a.part != b.part) return false;
    const auto spans = [duration](const an::Contact& c) { return c.from <= c.to ? std::vector<std::pair<float, float>>{{c.from, c.to}} : std::vector<std::pair<float, float>>{{c.from, duration}, {0.0f, c.to}}; };
    for (const auto& x : spans(a)) for (const auto& y : spans(b)) if (std::max(x.first, y.first) + 1e-3f < std::min(x.second, y.second)) return true;
    return false;
}
CommandResult cmd_clip_set_contact(Session& s, const CommandArgs& a) {
    return edit_contacts(s, a, [a](std::vector<an::Contact>& list, float duration, bool loop, std::string& error, Value& result) {
        const bool fresh = a.get("index") == nullptr;
        std::size_t i = list.size();
        if (!fresh && !index_of(a, list.size(), "contact", i, error)) return false;
        an::Contact c = fresh ? an::Contact{} : list[i];
        if ((fresh || a.get("limb") != nullptr) && !an::limb_from_name(a.str("limb"), c)) { error = "limb is foot.L, foot.R, hand.L or hand.R (four legs: foot.FL, foot.FR, foot.BL, foot.BR)"; return false; }
        const std::string part = a.str("part");
        if (!part.empty() && part != "heel" && part != "ball") { error = "part is heel or ball"; return false; }
        if (!part.empty() && c.part != an::ContactPart::Palm) c.part = part == "heel" ? an::ContactPart::Heel : an::ContactPart::Ball;
        if (a.get("on") != nullptr) c.on = a.str("on");
        if (a.get("from") != nullptr) c.from = static_cast<float>(a.num("from"));
        if (a.get("to") != nullptr || fresh) c.to = static_cast<float>(a.num("to", static_cast<double>(duration)));
        if (!(c.from >= 0 && c.to >= 0 && c.from <= duration + 1e-4f && c.to <= duration + 1e-4f)) { error = "from and to must lie in the clip (0.." + std::to_string(duration) + " s)"; return false; }
        if (!loop && c.from > c.to) { error = "from lies after to, and the clip does not loop"; return false; }
        if (!c.on.empty() && c.part != an::ContactPart::Palm) { error = "only a hand holds something on a bone"; return false; }
        if (fresh) list.push_back(c); else list[i] = c;
        // a foot named without a part stands on heel and ball
        if (fresh && part.empty() && c.part == an::ContactPart::Heel) { c.part = an::ContactPart::Ball; list.push_back(c); }
        for (std::size_t k = i; k < (fresh ? list.size() : i + 1); ++k) for (std::size_t o = 0; o < list.size(); ++o) if (o != k && contacts_meet(list[k], list[o], duration)) {
            error = an::contact_name(list[k]) + " meets the contact " + an::contact_name(list[o]) + " from " + std::to_string(list[o].from) + " to " + std::to_string(list[o].to) + " s: change that one";
            return false;
        }
        result.set("index", num(static_cast<double>(i)));
        return true;
    });
}
CommandResult cmd_clip_remove_contact(Session& s, const CommandArgs& a) {
    return edit_contacts(s, a, [a](std::vector<an::Contact>& list, float, bool, std::string& error, Value&) {
        std::size_t i = 0;
        if (!index_of(a, list.size(), "contact", i, error)) return false;
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
        return true;
    });
}

// a take with the avatar of its rig: the one named (an .avatar.json, or a model the mapper maps), else the model's own
struct Worn { an::Clip clip; an::Avatar avatar; };
using WornThen = std::function<CommandResult(Session&, const Worn&)>;
CommandResult avatar_first(Session& s, const CommandArgs& a, const std::string& path, std::function<CommandResult(Session&, const an::Avatar&)> then) {
    if (path.ends_with(".avatar.json")) {
        Value v;
        std::string error;
        an::Avatar avatar;
        if (!below_assets(s, path, ".avatar.json")) return CommandResult::fail("avatar must name an .avatar.json or a model below the assets folder");
        if (!read_doc(s, path, v, error) || !an::avatar_from_json(v, avatar, error)) return CommandResult::fail(path + ": " + error);
        return then(s, avatar);
    }
    if (!below_assets(s, path, "") || path.find("..") != std::string::npos) return CommandResult::fail("avatar must name an .avatar.json or a model below the assets folder");
    return clips_first(s, a, path, [path, then = std::move(then)](Session& to, const Motion& m) {
        if (m.rig.size() == 0) return CommandResult::fail(path + " has no rig");
        return then(to, an::auto_map(m.rig, *an::builtin_profile("humanoid")));
    });
}
CommandResult worn_first(Session& s, const CommandArgs& a, const std::string& path, const std::string& take, const std::string& avatar, WornThen then) {
    if (path.empty() || path.find("..") != std::string::npos) return CommandResult::fail("clip must name a model or a .clip.json below the assets folder");
    if (avatar.empty() && path.ends_with(".json")) return CommandResult::fail("a .clip.json has no rig: name its .avatar.json or its model as the avatar");
    return clips_first(s, a, path, [a, path, take, avatar, then = std::move(then)](Session& to, const Motion& m) {
        Worn worn;
        bool found = false;
        for (const an::Clip& c : m.clips) if (!found && (take.empty() || c.name == take)) { worn.clip = c; found = true; }
        if (!found) return CommandResult::fail("no clip " + take + " in " + path);
        return avatar_first(to, a, avatar.empty() ? path : avatar, [worn, then](Session& on, const an::Avatar& av) mutable { worn.avatar = av; return then(on, worn); });
    });
}

CommandResult cmd_clip_find_contacts(Session& s, const CommandArgs& a) {
    return worn_first(s, a, a.str("path"), a.str("name"), a.str("avatar"), [a](Session& to, const Worn& w) {
        const auto worn = std::make_shared<Worn>(w);
        const auto found = std::make_shared<std::vector<an::Contact>>();
        return answer_beside(to, a, "Find the contacts of " + w.clip.name, [worn, found] { *found = an::find_contacts(worn->clip, worn->avatar); return CommandResult::success(); }, [a, found](Session& on, CommandResult done) {
            if (!done.ok) return done;
            return edit_contacts(on, a, [found](std::vector<an::Contact>& list, float, bool, std::string&, Value&) { list = *found; return true; });
        });
    });
}
CommandResult cmd_clip_check(Session& s, const CommandArgs& a) {
    const auto check = [a](Session& to, const Worn& w, const Worn* from) {
        const auto clip = std::make_shared<Worn>(w);
        const auto source = from != nullptr ? std::make_shared<Worn>(*from) : nullptr;
        return answer_beside(to, a, "Check " + w.clip.name, [clip, source] {
            const an::ClipSide against = source != nullptr ? an::ClipSide{&source->clip, &source->avatar} : an::ClipSide{};
            return CommandResult::success(an::check_to_json(an::check_clip({&clip->clip, &clip->avatar}, an::clip_contacts(clip->clip, clip->avatar), against)));
        });
    };
    return worn_first(s, a, a.str("clip"), a.str("name"), a.str("avatar"), [a, check](Session& to, const Worn& w) {
        const std::string source = a.str("source");
        if (source.empty()) return check(to, w, nullptr);
        return worn_first(to, a, source, a.get("source_name") != nullptr ? a.str("source_name") : w.clip.name, a.str("source_avatar"), [w, check](Session& on, const Worn& from) { return check(on, w, &from); });
    });
}

// the document a solved clip goes into, as it stands before the clip is read: a change to it meanwhile refuses the write
struct SolveTarget { std::string path, old; std::optional<core::ContentHash> read_as; };
bool solve_target(Session& s, const std::string& path, SolveTarget& out, std::string& error) {
    out.path = path;
    if (!below_assets(s, path, ".clip.json")) { error = "the result needs a .clip.json below the assets folder"; return false; }
    return read_guarded_file(s, "assets/" + path, out.old, out.read_as, error);
}
// a solved clip into its document, what it kept and what not beside it
CommandResult write_solved(Session& s, const CommandArgs& a, const std::string& title, const SolveTarget& target, std::function<bool(an::ClipSource&, an::SolveReport&, std::string&)> work) {
    const auto made = std::make_shared<an::ClipSource>();
    const auto report = std::make_shared<an::SolveReport>();
    return answer_beside(s, a, title, [made, report, work = std::move(work)] {
        std::string error;
        return work(*made, *report, error) ? CommandResult::success() : CommandResult::fail(error);
    }, [made, report, target](Session& to, CommandResult done) {
        return done.ok ? write_doc(to, target.path, an::clip_to_json(*made), target.old, target.read_as, an::report_to_json(*report)) : done;
    });
}
bool read_places(const CommandArgs& a, an::SolveSettings& out, std::string& error) {
    const std::string places = a.str("places");
    if (!places.empty() && places != "moved" && places != "kept") { error = "places is moved (steps in the body's own size) or kept (in the source's metres)"; return false; }
    out.places = places == "kept" ? an::Places::Kept : an::Places::Moved;
    return true;
}
// three metres of a request, none further than a clip can sensibly go
bool read_metres(const Value* v, an::Vec3& out) {
    float m[3] = {0, 0, 0};
    if (!warp_vector(v, m) || std::ranges::any_of(m, [](float x) { return !(std::fabs(x) <= 1000); })) return false;
    out = {m[0], m[1], m[2]};
    return true;
}
CommandResult cmd_clip_solve(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path"), out = a.str("out").empty() ? path : a.str("out");
    if (!out.ends_with(".clip.json")) return CommandResult::fail("a model's take is not rewritten: name a .clip.json as out");
    an::SolveSettings settings;
    if (!read_metres(a.get("end"), settings.end)) return CommandResult::fail("end is an array of three metres, none above 1000");
    const double turn = a.num("end_turn", 0);
    if (!(std::fabs(turn) <= 360)) return CommandResult::fail("end_turn is degrees from -360 to 360");
    settings.end_turn = static_cast<float>(turn);
    // the contacts that move, by limb and time: which they are is known where the clip's contacts are
    struct Move { std::string limb; float time = 0; an::Vec3 by{}; };
    std::vector<Move> wanted;
    if (const Value* moves = a.get("moves"); moves != nullptr) {
        if (moves->type() != Type::Array) return CommandResult::fail("moves is an array of {limb, time, by}");
        for (const Value& m : moves->as_array()) {
            Move w;
            const Value *limb = m.find("limb"), *time = m.find("time");
            if (limb == nullptr || limb->type() != Type::String || time == nullptr || !time->is_number() || m.find("by") == nullptr || !read_metres(m.find("by"), w.by)) return CommandResult::fail("a move names a limb, a time in the contact and by, three metres, none above 1000");
            w.limb = limb->as_string();
            w.time = static_cast<float>(time->as_double());
            wanted.push_back(std::move(w));
        }
    }
    SolveTarget target;
    std::string error;
    if (!solve_target(s, out, target, error)) return CommandResult::fail(error);
    return worn_first(s, a, path, a.str("name"), a.str("avatar"), [a, target, settings, wanted](Session& to, const Worn& w) {
        const auto worn = std::make_shared<Worn>(w);
        return write_solved(to, a, "Solve " + w.clip.name, target, [worn, settings, wanted](an::ClipSource& made, an::SolveReport& r, std::string& why) {
            an::SolveSettings with = settings;
            const std::vector<an::Contact> contacts = wanted.empty() ? std::vector<an::Contact>{} : an::clip_contacts(worn->clip, worn->avatar);
            for (const Move& m : wanted) {
                const std::vector<std::size_t> found = an::contacts_named(contacts, m.limb, m.time);
                if (found.empty()) { why = "no contact of " + m.limb + " at that time"; return false; }
                for (const std::size_t c : found) with.moves.push_back(an::ContactMove{c, m.by});
            }
            made = an::solve_clip(worn->clip, worn->avatar, with, r);
            return true;
        });
    });
}
CommandResult cmd_clip_retarget(Session& s, const CommandArgs& a) {
    an::SolveSettings settings;
    std::string error;
    if (!read_places(a, settings, error)) return CommandResult::fail(error);
    const std::string contacts = a.str("contacts");
    if (!contacts.empty() && contacts != "solve" && contacts != "off") return CommandResult::fail("contacts is solve or off");
    settings.solve = contacts != "off";
    SolveTarget target;
    if (!solve_target(s, a.str("path"), target, error)) return CommandResult::fail(error);
    return worn_first(s, a, a.str("clip"), a.str("name"), a.str("source_avatar"), [a, settings, target](Session& to, const Worn& w) {
        return avatar_first(to, a, a.str("avatar"), [a, settings, target, w](Session& on, const an::Avatar& avatar) {
            const auto worn = std::make_shared<Worn>(w);
            const auto body = std::make_shared<an::Avatar>(avatar);
            return write_solved(on, a, "Retarget " + w.clip.name, target, [worn, body, settings](an::ClipSource& made, an::SolveReport& r, std::string&) { made = an::carry_clip(worn->clip, worn->avatar, *body, settings, r); return true; });
        });
    });
}

CommandResult pose_of(const CommandArgs& a, const std::vector<an::Clip>& clips, const an::Skeleton& rig) {
    if (rig.size() == 0) return CommandResult::fail("no skeleton to pose: pass a rig model");
    const std::string only = a.str("name");
    const an::Clip* c = nullptr;
    for (const an::Clip& x : clips) if (only.empty() || x.name == only) { c = &x; break; }
    if (c == nullptr) return CommandResult::fail("no clip " + only);
    const float time = std::clamp(static_cast<float>(a.num("time", 0)), 0.0f, c->duration);
    an::Pose local = rig.rest, model;
    an::sample(*c, an::bind_clip(*c, rig), time, local);
    rig.to_model(local, model);
    Array bones;
    for (std::size_t b = 0; b < rig.size(); ++b)
        bones.emplace_back(obj({{"name", Value(rig.names[b])}, {"parent", num(rig.parents[b])}, {"position", Value(Array{num(static_cast<double>(model[b].t.x)), num(static_cast<double>(model[b].t.y)), num(static_cast<double>(model[b].t.z))})}}));
    std::vector<const an::ClipEvent*> fired;
    Array events;
    for (const an::ClipEvent& e : c->events) if (std::fabs(e.time - time) < 0.5f / c->sample_rate) events.emplace_back(Value(e.name));
    return CommandResult::success(obj({{"clip", Value(c->name)}, {"time", num(static_cast<double>(time))}, {"duration", num(static_cast<double>(c->duration))}, {"bones", Value(std::move(bones))}, {"events_here", Value(std::move(events))}}));
}
// the timeline preview: a clip's pose at a time on a rig, through the runtime's sampler (bone positions in model space)
CommandResult cmd_pose(Session& s, const CommandArgs& a) {
    const std::string clip = a.str("clip");
    if (clip.empty() || clip.find("..") != std::string::npos) return CommandResult::fail("clip must name a model or a .clip.json below the assets folder");
    const std::string on = a.str("rig");
    if (on.find("..") != std::string::npos) return CommandResult::fail("rig must name a model below the assets folder");
    return clips_first(s, a, clip, [a, on](Session& to, const Motion& m) {
        if (on.empty()) return pose_of(a, m.clips, m.rig);
        return clips_first(to, a, on, [a, m](Session&, const Motion& r) { return pose_of(a, m.clips, r.rig.size() != 0 ? r.rig : m.rig); });
    });
}

// hand libraries: the catalog, and its takes retargeted onto the project's character with the notice the build ships
CommandResult hand_catalog(const std::string& folder, const std::string& take, const std::string& group) {
    std::string error;
    an::HandLibrary library;
    assets::Model bank;
    if (!an::load_hand_library(folder, library, bank, error)) return CommandResult::fail(error);
    if (!take.empty() && library.find(take) == nullptr) return CommandResult::fail("the library has no take " + take);
    Array takes, groups;
    for (const an::HandTake& t : library.takes)
        if ((take.empty() || t.id == take) && (group.empty() || t.group == group)) takes.emplace_back(an::hand_take_to_json(t, !take.empty()));
    for (const std::string& g : library.groups) groups.emplace_back(g);
    return CommandResult::success(obj({{"rate", num(static_cast<double>(library.rate))}, {"groups", Value(std::move(groups))}, {"takes", Value(std::move(takes))}}));
}
CommandResult cmd_hands_catalog(Session& s, const CommandArgs& a) {
    std::string folder, error;
    if (!project_file(s, a.str("library"), folder, error)) return CommandResult::fail(error);
    return answer_beside(s, a, "Read a hand library", [folder, take = a.str("take"), group = a.str("group")] { return hand_catalog(folder, take, group); });
}
// The files of a hand library staged in cache so the project tree changes only through EditStep.
struct HandsImport {
    void run(const std::string& avatar_file, const std::string& model, const std::string& project) {
        if (!avatar_file.empty()) {
            Value v;
            if (!an::load_json_file(avatar_file, v, error) || !an::avatar_from_json(v, avatar, error)) return;
        } else {
            assets::Model m;
            an::Skeleton rig;
            std::vector<int> joints;
            if (!an::project_model_of(project, model, m, error) || !an::skeleton_from_model(m, m.skins.empty() ? -1 : 0, rig, joints, error)) return;
            avatar = an::auto_map(rig, *an::builtin_profile("humanoid"));
        }
        request.avatar = &avatar;
        request.target = avatar.skeleton;
        if (!an::import_hand_library(request, result, error)) return;
        std::vector<platform::FileInfo> now;
        if (!platform::list_directory(stage.path(), now)) { error = stage.path() + " cannot be read to its end, so nothing was imported"; return; }
        for (const platform::FileInfo& f : now) {
            if (f.directory) continue;
            std::vector<std::uint8_t> raw;
            if (!platform::read_file(platform::join(stage.path(), f.name), raw)) { error = "cannot read staged " + f.name; return; }
            staged.emplace_back(f.name, std::string(reinterpret_cast<const char*>(raw.data()), raw.size()));
        }
        ok = true;
    }
    CacheStageFolder stage;
    an::HandImport request;
    an::HandImportResult result;
    an::Avatar avatar;
    std::vector<std::pair<std::string, std::string>> staged;
    std::string error;
    bool ok = false;
};
CommandResult hands_imported(Session& s, HandsImport& import, const std::string& out) {
    std::string error;
    if (!import.ok) return CommandResult::fail(import.error);
    EditStep step(s, "Import Hand Library");
    if (!step.ready(error)) return CommandResult::fail(error);
    for (const auto& [name, bytes] : import.staged) {
        const std::string rel = "assets/" + out + "/" + name;
        std::string prev;
        std::optional<core::ContentHash> read_as;
        if (!read_guarded_file(s, rel, prev, read_as, error)) return CommandResult::fail(error);
        if (!step.write(rel, bytes, read_as, error)) return CommandResult::fail(error);
    }
    // the notice ships beside the game's executable through project.json build.loose
    std::string assets_rel = "assets";
    if (const std::string root = assets_dir(s), project = s.project_folder(); root.size() > project.size() + 1 && root.starts_with(project)) assets_rel = root.substr(project.size() + 1);
    const std::string notice = assets_rel + "/" + out + "/" + import.result.notice;
    (void)an::list_loose_file(step.project(), notice);
    if (!step.done(error)) return CommandResult::fail(error);
    if (!take_in(s, {out}, error)) return CommandResult::fail(error);
    s.touch("animation");
    Value result = an::hand_import_to_json(import.result);
    result.set("out", Value(out));
    result.set("loose", Value(notice));
    return CommandResult::success(std::move(result));
}
CommandResult cmd_hands_import(Session& s, const CommandArgs& a) {
    std::string folder, error;
    if (!project_file(s, a.str("library"), folder, error)) return CommandResult::fail(error);
    std::string out = a.str("out");
    while (out.ends_with('/')) out.pop_back();
    const std::string avatar_path = a.str("avatar"), model = a.str("model"), side = a.str("side", "both");
    if (out.empty() || out.find("..") != std::string::npos || !stays_below(out)) return CommandResult::fail("out must name a folder below the assets folder");
    if (side != "l" && side != "r" && side != "both") return CommandResult::fail("side is l, r or both");
    if (avatar_path.empty() ? model.empty() || model.find("..") != std::string::npos : !below_assets(s, avatar_path, ".avatar.json"))
        return CommandResult::fail(avatar_path.empty() ? "name the target: avatar, or model below the assets folder" : "avatar must name a .avatar.json below the assets folder");
    if (std::string refused = s.outside_step_refusal(); !refused.empty()) return CommandResult::fail(refused);
    const auto import = std::make_shared<HandsImport>();
    if (!import->stage.open(s, "hand-import", error)) return CommandResult::fail(error);
    an::HandImport& req = import->request;
    req.library = folder;
    req.out_folder = import->stage.path();
    req.left = side != "r";
    req.right = side != "l";
    req.wrist = a.flag("wrist");
    req.prop = a.str("prop");
    if (const Value* t = a.get("takes"); t != nullptr && t->type() == Type::Array)
        for (const Value& x : t->as_array()) if (x.type() == Type::String) req.takes.push_back(x.as_string());
    const std::string avatar_file = avatar_path.empty() ? std::string() : file_of(s, avatar_path);
    return looked_first(s, "anim.hands.import", a, "Import a hand library", [import, avatar_file, model, project = s.project_folder()] { import->run(avatar_file, model, project); },
                        [import, out](Session& to) { return hands_imported(to, *import, out); });
}

CommandResult cmd_lipsync(Session& s, const CommandArgs& a) {
    const auto voice = a.str("voice"), path = a.str("path");
    if (platform::is_absolute(voice) || platform::is_absolute(path) || !below_assets(s, voice, "") || !below_assets(s, path, ".clip.json")) return CommandResult::fail("name a voice and a .clip.json under assets");
    std::vector<std::string> shapes;
    if (const auto* given = a.get("shapes")) {
        if (given->type() != Type::Array || given->as_array().size() != 4) return CommandResult::fail("expected four shape names");
        for (const auto& entry : given->as_array()) shapes.push_back(entry.as_string());
    }
    const auto track = std::make_shared<an::ClipSource>();
    return answer_beside(s, a, "Bake a viseme track", [track, voice, file = file_of(s, voice), shapes] {
        assets::AudioClip pcm;
        std::vector<std::uint8_t> bytes;
        std::string error;
        if (!platform::read_file(file, bytes)) return CommandResult::fail("cannot read " + voice);
        const std::vector<std::string_view> names(shapes.begin(), shapes.end());
        return assets::decode_audio(bytes, pcm, error) && an::bake_lipsync(pcm, names, *track, error) ? CommandResult::success() : CommandResult::fail(error);
    }, [track, path](Session& to, CommandResult made) {
        if (!made.ok) return made;
        std::string old, error;
        std::optional<core::ContentHash> read_as;
        if (!read_guarded_file(to, "assets/" + path, old, read_as, error)) return CommandResult::fail(error);
        return write_doc(to, path, an::clip_to_json(*track), old, read_as, obj({{"duration", num(static_cast<double>(track->duration))}}));
    });
}

constexpr CommandParam kLipSync[] = {{"voice", "string", "voice line under assets", true}, {"path", "string", "output .clip.json", true},
    {"shapes", "array", "four shape names from low to high band", false}};

// avatars: the mapper's proposal for a model's rig, a document's mapping, one slot fixed by hand (locked)
CommandResult map_avatar(Session& s, const std::string& model, const std::string& path, const an::Skeleton& rig, const an::Profile& profile, std::vector<an::SkinPlace> skin) {
    std::string error, before;
    std::optional<core::ContentHash> read_as;
    if (!read_guarded_file(s, "assets/" + path, before, read_as, error)) return CommandResult::fail(error);
    an::Avatar keep;
    Value old;
    bool has_old = false;
    if (read_as.has_value()) {
        if (!read_doc(s, path, old, error) || !an::avatar_from_json(old, keep, error))
            return CommandResult::fail(path + " already exists and is not a valid avatar: " + error);
        has_old = true;
    }
    an::Avatar av = an::auto_map(rig, profile, has_old ? &keep : nullptr);
    av.name = std::string(platform::file_name(model));
    av.skin = std::move(skin);
    std::size_t mapped = 0;
    for (const an::SlotBinding& sb : av.map) if (!sb.bone.empty()) ++mapped;
    return write_doc(s, path, an::avatar_to_json(av), before, read_as, obj({{"bones", num(static_cast<double>(rig.size()))}, {"mapped", num(static_cast<double>(mapped))}, {"slots", num(static_cast<double>(profile.slots.size()))}}));
}
CommandResult cmd_avatar_new(Session& s, const CommandArgs& a) {
    const std::string model = a.str("model"), path = a.str("path");
    if (model.empty() || model.find("..") != std::string::npos) return CommandResult::fail("model must name a model below the assets folder");
    if (!below_assets(s, path, ".avatar.json")) return CommandResult::fail("path must name a .avatar.json below the assets folder");
    const an::Profile* const profile = an::builtin_profile(a.str("profile", "humanoid"));
    const auto rig = std::make_shared<an::Skeleton>();
    const auto skin = std::make_shared<std::vector<an::SkinPlace>>();
    return answer_beside(s, a, "Read the rig of " + std::string(platform::file_name(model)), [rig, skin, model, profile, old = file_of(s, path), project = s.project_folder()] {
        assets::Model m;
        std::string error, unread;
        std::vector<int> joints;
        if (!an::project_model_of(project, model, m, error) || !an::skeleton_from_model(m, m.skins.empty() ? -1 : 0, *rig, joints, error)) return CommandResult::fail(error);
        if (profile == nullptr) return CommandResult::success();
        Value doc;
        an::Avatar keep;
        const bool has_old = platform::exists(old) && an::load_json_file(old, doc, unread) && an::avatar_from_json(doc, keep, unread);
        an::Avatar mapped = an::auto_map(*rig, *profile, has_old ? &keep : nullptr);
        an::measure_skin(an::skin_of_model(m, *rig), mapped);
        *skin = std::move(mapped.skin);
        return CommandResult::success();
    }, [rig, skin, model, path, profile, named = a.str("profile")](Session& to, CommandResult read) {
        if (!read.ok) return read;
        return profile != nullptr ? map_avatar(to, model, path, *rig, *profile, std::move(*skin)) : CommandResult::fail("no profile " + named);
    });
}
struct MotorProfile {
    an::PhysicalAnimation control;
    std::map<std::string, an::RagdollDrive> bones;
};

bool read_motors(const Value& v, MotorProfile& out, std::string& error) {
    auto fail = [&](const std::string& why) { error = why; return false; };
    const auto text = [](const Value& o, const char* key) {
        const auto* field = o.find(key);
        return field && field->type() == Type::String ? field->as_string() : std::string{};
    };
    const auto number = [&](const Value& o, const char* key, float& value, double lo, double hi) {
        const auto* field = o.find(key);
        if (!field) return true;
        if (!field->is_number() || !(field->as_double() >= lo && field->as_double() <= hi)) return fail(std::string("invalid motor ") + key);
        value = static_cast<float>(field->as_double());
        return true;
    };
    if (text(v, "format") != "jage-ragdoll") return fail("expected jage-ragdoll");
    if (std::string newer; core::newer_format(v, "jage-ragdoll", newer)) return fail(newer);
    const auto up = text(v, "face_up"), down = text(v, "face_down");
    if (up.empty() || down.empty()) return fail("name both get-up states");
    out.control.face_up = schema::intern(up);
    out.control.face_down = schema::intern(down);
    if (!number(v, "blend_seconds", out.control.blend_seconds, 0.1, 2) ||
        !number(v, "rest_linear", out.control.rest_linear, 0, 10) || !number(v, "rest_angular", out.control.rest_angular, 0, 10) ||
        !number(v, "rest_seconds", out.control.rest_seconds, 0.01, 30) || !number(v, "ground_distance", out.control.ground_distance, 0.1, 100) ||
        !number(v, "step_angle", out.control.step_angle, 0, 45) || !number(v, "brace", out.control.brace, 0, 1)) return false;
    const auto* groups = v.find("groups");
    if (!groups || groups->type() != Type::Array || groups->as_array().empty()) return fail("expected motor groups");
    std::set<std::string> seen;
    for (const auto& group : groups->as_array()) {
        const auto name = text(group, "name");
        const auto* bones = group.find("bones");
        if (name.empty() || !seen.insert(name).second) return fail("missing or duplicate motor group: " + name);
        if (!bones || bones->type() != Type::Array || bones->as_array().empty()) return fail("no bones in " + name);
        an::RagdollDrive drive;
        drive.group = schema::intern(name);
        if (!number(group, "strength", drive.strength, 0, 60) || !number(group, "damping", drive.damping, 0, 4) ||
            !number(group, "max_force", drive.max_force, 0, 1000000) || !number(group, "weight", drive.weight, 0, 1) ||
            !number(group, "recovery", drive.recovery, 0.01, 30)) return false;
        for (const auto& bone : bones->as_array()) {
            if (bone.type() != Type::String || bone.as_string().empty() || !out.bones.emplace(bone.as_string(), drive).second)
                return fail("missing or duplicate motor bone in " + name);
        }
    }
    return true;
}

constexpr CommandParam kMotorGet[] = {{"path", "string", ".ragdoll.json below assets", true}};
constexpr CommandParam kMotorSet[] = {
    {"path", "string", ".ragdoll.json below assets", true},
    {"face_up", "string", "state when lying on the back", true},
    {"face_down", "string", "state when lying on the stomach", true},
    {"blend_seconds", "number", "time to blend into the get-up clip", false},
    {"rest_linear", "number", "maximum linear speed at rest in m/s", false},
    {"rest_angular", "number", "maximum angular speed at rest in rad/s", false},
    {"rest_seconds", "number", "time at rest before a rise", false},
    {"ground_distance", "number", "get-up probe length in metres", false},
    {"step_angle", "number", "degrees a hit may tip a standing character to be caught with a step (0 to 45, default 0: none)", false},
    {"brace", "number", "how hard a falling body protects itself (0 to 1, default 0: not at all)", false},
    {"groups", "array", "groups with name, bones, strength, damping, max_force, weight and recovery", true},
};

bool names_motor_param(std::string_view key) {
    return std::ranges::any_of(kMotorSet, [&](const CommandParam& p) { return p.name == key; });
}

CommandResult motor_asset(Session& s, const CommandArgs& a, bool save) {
    const auto path = a.str("path");
    std::string full, error, before;
    if (!path.ends_with(".ragdoll.json") || !assets_path(s, "path", path, full, error))
        return CommandResult::fail("expected .ragdoll.json below assets");
    Value doc;
    std::optional<core::ContentHash> read_as;
    if (save) {
        if (!read_guarded_file(s, "assets/" + path, before, read_as, error)) return CommandResult::fail(error);
        doc = a.params;
        doc.erase("path");
        doc.set("format", Value("jage-ragdoll"));
        // what the file holds beside the command's own names stays
        if (read_as.has_value()) {
            Value kept;
            core::json::ParseError pe;
            if (!core::json::parse(before, kept, pe) || kept.type() != Type::Object)
                return CommandResult::fail(path + " already exists and is not valid JSON: not written over");
            for (const auto& [key, value] : kept.as_object())
                if (key != "format" && !names_motor_param(key)) doc.set(key, value);
        }
    } else if (!read_doc(s, path, doc, error)) return CommandResult::fail(error);
    MotorProfile profile;
    if (!read_motors(doc, profile, error)) return CommandResult::fail(error);
    if (save) return write_doc(s, path, doc, before, read_as, doc);
    return CommandResult::success(std::move(doc));
}

CommandResult cmd_motor_get(Session& s, const CommandArgs& a) { return motor_asset(s, a, false); }
CommandResult cmd_motor_set(Session& s, const CommandArgs& a) { return motor_asset(s, a, true); }

constexpr CommandParam kRagdoll[] = {
    {"path", "string", "avatar file below assets", true},
    {"character", "string", "local id of an existing character, otherwise create a root", false},
    {"motors", "string", "physical animation .ragdoll.json below assets, reapplied in place to matching bodies", false},
    {"mass", "number", "total body mass in kg (default 70)", false},
    {"profile", "string", "custom .profile.json below assets", false},
    {"fit", "bool", "shape the bodies after the character's skinned meshes (default true for new bodies; true reshapes existing ones)", false},
};

// The solvers an entity carries with the bones they name, as the pose stage resolves them.
struct SolverList {
    const DocumentWorld& bake;
    const an::Skeleton& rig;
    std::string entity;
    Array& rows;
    [[nodiscard]] Value bone(schema::StringId name, std::string& issue) const {
        const std::string text(schema::intern_text(name));
        if (rig.size() != 0 && rig.find(text) < 0) issue += (issue.empty() ? "" : "; ") + std::string("the rig has no bone '") + text + "'";
        return Value(text);
    }
    void add(std::string_view component, int index, std::string_view solver, bool enabled, double weight, const std::string& issue, std::initializer_list<std::pair<const char*, Value>> more) {
        Object o{{"id", Value(entity)}, {"component", Value(std::string(component))}, {"solver", Value(std::string(solver))}, {"enabled", Value(enabled)}, {"weight", num(weight)}};
        if (index >= 0) o.emplace_back("index", Value(static_cast<std::int64_t>(index)));
        for (const auto& [k, v] : more) o.emplace_back(k, v);
        if (!issue.empty()) o.emplace_back("issue", Value(issue));
        rows.emplace_back(std::move(o));
    }
    [[nodiscard]] Value target(schema::EntityRef ref, schema::StringId socket = {}) const {
        const std::string id = ref.id == 0 ? std::string() : bake.local(ecs::Entity::from_id(ref.id));
        return Value(id + (socket.empty() ? std::string() : ":" + std::string(schema::intern_text(socket))));
    }
};

void list_solvers(const DocumentWorld& bake, ecs::Entity e, const an::Skeleton& rig, Array& rows) {
    const ecs::World& w = bake.world;
    SolverList out{bake, rig, bake.local(e), rows};
    const auto weight = [](float v) { return static_cast<double>(v); };
    if (const auto* c = w.get_read<an::BoneSpaceAdjuster>(e)) for (std::size_t i = 0; i < c->bones.size(); ++i) {
        std::string issue;
        const Value bone = out.bone(c->bones[i].bone, issue);
        out.add("BoneSpaceAdjuster", static_cast<int>(i), "Adjust", c->enabled, weight(c->weight), issue, {{"tip", bone}});
    }
    if (const auto* c = w.get_read<an::RotationLimits>(e)) for (std::size_t i = 0; i < c->joints.size(); ++i) {
        const an::RotationLimit& l = c->joints[i];
        std::string issue;
        const Value bone = out.bone(l.bone, issue);
        out.add("RotationLimits", static_cast<int>(i), l.swing <= 0 ? "Hinge" : "Cone", c->enabled, 1, issue, {{"tip", bone}, {"swing", num(weight(l.swing))}, {"twist", Value(Array{num(weight(l.twist_min)), num(weight(l.twist_max))})}});
    }
    if (const auto* c = w.get_read<an::IkGoals>(e)) for (std::size_t i = 0; i < c->goals.size(); ++i) {
        const auto& g = c->goals[i];
        std::string issue;
        const Value tip = out.bone(g.tip, issue);
        out.add("IkGoals", static_cast<int>(i), "Limb", true, weight(g.weight), issue, {{"tip", tip}, {"target", out.target(g.target)}});
    }
    if (const auto* c = w.get_read<an::LookAt>(e)) out.add("LookAt", -1, "LookAt", true, weight(c->weight), {}, {{"target", out.target(c->target)}});
    if (const auto* c = w.get_read<an::FootPlacement>(e)) {
        if (c->legs.empty()) out.add("FootPlacement", -1, "Ground", c->enabled, 1, {}, {{"tip", Value("the avatar's feet")}});
        for (std::size_t i = 0; i < c->legs.size(); ++i) {
            std::string issue;
            const Value foot = out.bone(c->legs[i].foot, issue), root = c->legs[i].root.empty() ? Value("") : out.bone(c->legs[i].root, issue);
            out.add("FootPlacement", static_cast<int>(i), "Ground", c->enabled, 1, issue, {{"root", root}, {"tip", foot}});
        }
    }
    if (const auto* c = w.get_read<an::IkChains>(e)) for (std::size_t i = 0; i < c->chains.size(); ++i) {
        const an::IkChain& k = c->chains[i];
        std::string issue;
        const Value root = out.bone(k.root, issue), tip = out.bone(k.tip, issue);
        std::vector<int> bones;
        an::chain_bones(rig, rig.find(schema::intern_text(k.root)), rig.find(schema::intern_text(k.tip)), bones);
        if (issue.empty() && rig.size() != 0 && bones.empty()) issue = "the tip is not below the root";
        out.add("IkChains", static_cast<int>(i), k.solver == an::ChainSolver::Aim ? "Aim" : k.solver == an::ChainSolver::Ccd ? "Ccd" : "Fabrik", c->enabled, weight(k.weight), issue,
                {{"root", root}, {"tip", tip}, {"bones", Value(static_cast<std::int64_t>(bones.size()))}, {"target", out.target(k.target, k.socket)}});
    }
    if (const auto* c = w.get_read<an::FullBodyIk>(e)) for (std::size_t i = 0; i < c->effectors.size(); ++i) {
        const an::IkEffector& k = c->effectors[i];
        const auto* slots = schema::find_type("IkEffector");
        std::string slot;
        if (slots != nullptr) if (const Value v = schema::to_json(*slots, &k, scene::scene_ref_codec()); v.find("slot") != nullptr) slot = v.find("slot")->as_string();
        out.add("FullBodyIk", static_cast<int>(i), k.slot >= an::IkSlot::LeftElbow ? "Bend" : "FullBody", c->enabled && k.active, weight(k.position_weight), {}, {{"tip", Value(slot)}, {"target", out.target(k.target, k.socket)}});
    }
    if (const auto* c = w.get_read<an::TwistBones>(e)) out.add("TwistBones", -1, "Twist", c->enabled, 1, {}, {});
}

CommandResult cmd_ik_list(Session& s, const CommandArgs& a) {
    DocumentWorld bake;
    std::string error;
    if (!bake.build(s, error)) return CommandResult::fail(error);
    an::bind_project(s.project_folder());
    const std::string only = a.str("id");
    Array rows, characters;
    bool found = only.empty();
    for (const auto& [id, e] : bake.inst.entities) {
        if (!only.empty() && id != scene::LocalId::parse(only)) continue;
        found = true;
        an::Skeleton rig;
        std::vector<std::string> issues;
        if (bake.world.has<an::Animator>(e)) if (const auto def = an::definition_of(bake.world, e, &issues)) rig = def->skeleton;
        const std::size_t before = rows.size();
        list_solvers(bake, e, rig, rows);
        if (rows.size() == before) continue;
        Array told;
        for (const std::string& i : issues) told.emplace_back(Value(i));
        if (!bake.world.has<an::Animator>(e)) told.emplace_back(Value("the entity has no Animator, so nothing solves"));
        characters.emplace_back(obj({{"id", Value(id.str())}, {"bones", Value(static_cast<std::int64_t>(rig.size()))}, {"issues", Value(std::move(told))}}));
    }
    if (!found) return CommandResult::fail("no entity " + only);
    return CommandResult::success(obj({{"solvers", Value(std::move(rows))}, {"characters", Value(std::move(characters))}}));
}

// The events or markers of a take at their times in a recording of `seconds`, once per pass of a loop.
template <class Mark>
void place_in_passes(const an::Clip& take, double pass, double seconds, const std::vector<Mark>& marks, std::vector<Mark>& out) {
    constexpr double kSame = 1e-5;
    for (const Mark& m : marks) {
        double at = static_cast<double>(m.time) / std::max(1e-6, static_cast<double>(take.duration)) - static_cast<double>(take.settings.cycle_offset);
        if (take.settings.loop && take.settings.cycle_offset != 0) at -= std::floor(at);
        for (bool first = true; first ? at * pass <= seconds + kSame : take.settings.loop && at * pass < seconds - kSame; first = false, at += 1) {
            if (at < 0) continue;
            out.push_back(m);
            out.back().time = static_cast<float>(std::min(at * pass, seconds));
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const Mark& x, const Mark& y) { return x.time < y.time; });
}

CommandResult ik_bake(Session& s, const CommandArgs& a, const std::vector<an::Clip>& clips) {
    if (s.playing()) return CommandResult::fail("stop play mode before baking");
    const std::string path = a.str("path"), clip = a.str("clip");
    DocumentWorld bake;
    std::string error, before;
    if (!bake.build(s, error)) return CommandResult::fail(error);
    const std::string arg = a.str("id");
    const scene::LocalId id = arg.empty() || arg == "primary" ? s.primary() : scene::LocalId::parse(arg);
    const auto it = bake.inst.entities.find(id);
    if (it == bake.inst.entities.end()) return CommandResult::fail("no entity " + arg);
    const ecs::Entity e = it->second;
    auto* animator = bake.world.get<an::Animator>(e);
    if (animator == nullptr) return CommandResult::fail("the entity has no Animator");
    an::bind_project(s.project_folder());
    name_play_entities(bake.world, bake.inst);
    an::ClipSource out;
    out.name = a.str("name", std::string(platform::file_name(path).substr(0, platform::file_name(path).size() - 10)));
    double seconds = a.num("seconds", 0);
    if (!clip.empty()) {
        std::string cid;
        if (!clip_id_of(s, clip, a.str("clip_name"), cid, error)) return CommandResult::fail(error);
        const std::string take = a.str("clip_name");
        const auto source = std::find_if(clips.begin(), clips.end(), [&](const an::Clip& c) { return take.empty() || c.name == take; });
        if (source == clips.end()) return CommandResult::fail(clip + " has no clip " + take);
        out.settings.loop = source->settings.loop;
        // one pass of the take lasts its duration at its own speed
        const double pass = static_cast<double>(source->duration) / std::max(1e-4, std::abs(static_cast<double>(source->settings.speed)));
        if (seconds <= 0) seconds = pass;
        place_in_passes(*source, pass, seconds, source->events, out.events);
        place_in_passes(*source, pass, seconds, source->markers, out.markers);
        animator->speed = 1;
        if (auto* matcher = bake.world.get<an::MotionMatcher>(e)) matcher->enabled = false;
        // a graph of the one clip, under an id no asset has
        constexpr std::uint64_t kBakeGraph = 0x6a6167652d62616bull;
        an::Graph g;
        an::Motion m;
        m.name = "Bake";
        m.clip = cid;
        g.motions.push_back(m);
        an::State state;
        state.name = "Bake";
        state.path = "Base.Bake";
        state.motion = 0;
        an::Machine machine;
        machine.path = machine.name = "Base";
        machine.default_state = 0;
        machine.states.push_back(0);
        an::Layer layer;
        layer.name = "Base";
        layer.states.push_back(state);
        layer.machines.push_back(machine);
        g.layers.push_back(layer);
        an::register_graph(kBakeGraph, g);
        animator->graph.id = kBakeGraph;
    }
    if (seconds <= 0) return CommandResult::fail("seconds: how long the animator's own graph is recorded");
    out.settings.loop = a.flag("loop", out.settings.loop);
    // the root's travel leaves the pose and moves nothing
    animator->apply_root_motion = true;
    animator->root_motion_mode = an::RootMotionMode::Expose;
    animator->enabled = true;
    physics::sync(bake.world);
    if (!an::record_clip(bake.world, e, static_cast<float>(seconds), static_cast<float>(a.num("rate", 30)), out, error)) return CommandResult::fail(error);
    std::optional<core::ContentHash> read_as;
    if (!read_guarded_file(s, "assets/" + path, before, read_as, error)) return CommandResult::fail(error);
    return write_doc(s, path, an::clip_to_json(out), before, read_as, obj({{"duration", num(static_cast<double>(out.duration))}, {"rate", num(static_cast<double>(out.sample_rate))}, {"bones", Value(static_cast<std::int64_t>(out.bones.size()))}, {"events", Value(static_cast<std::int64_t>(out.events.size()))}}));
}

CommandResult cmd_ik_bake(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("stop play mode before baking");
    if (!below_assets(s, a.str("path"), ".clip.json")) return CommandResult::fail("path must name a .clip.json below the assets folder");
    const std::string clip = a.str("clip");
    if (clip.empty()) return ik_bake(s, a, {});
    std::string id, error;
    if (is_asset_id(clip)) return CommandResult::fail("clip must name a model or a .clip.json below the assets folder");
    if (!clip_id_of(s, clip, a.str("clip_name"), id, error)) return CommandResult::fail(error);
    return clips_first(s, a, clip, [a](Session& to, const Motion& m) { return ik_bake(to, a, m.clips); });
}

CommandResult cmd_ragdoll(Session& s, const CommandArgs& a) {
    const auto path = a.str("path");
    Value doc;
    std::string error;
    const auto read = [&](const std::string& file, std::string_view suffix) {
        if (!file.ends_with(suffix)) {
            error = "expected a " + std::string(suffix) + " below assets";
            return false;
        }
        std::string full;
        return assets_path(s, "path", file, full, error) && read_doc(s, file, doc, error);
    };
    an::Avatar avatar;
    if (!read(path, ".avatar.json") || !an::avatar_from_json(doc, avatar, error)) return CommandResult::fail(error);
    const auto profile_path = a.str("profile");
    an::Profile profile;
    if (!profile_path.empty() && (!read(profile_path, ".profile.json") || !an::profile_from_json(doc, profile, error)))
        return CommandResult::fail(error);
    const auto mass = a.num("mass", 70);
    if (!(mass > 0 && mass <= 1000000)) return CommandResult::fail("mass must be positive and at most 1000000 kg");
    std::vector<physics::RagdollPart> parts;
    if (!physics::build_ragdoll(avatar, static_cast<float>(mass), parts, error, profile_path.empty() ? nullptr : &profile))
        return CommandResult::fail(error);
    const auto motors = a.str("motors");
    MotorProfile drives;
    if (!motors.empty()) {
        if (!read(motors, ".ragdoll.json") || !read_motors(doc, drives, error)) return CommandResult::fail(error);
        for (const auto& part : parts)
            if (!drives.bones.contains(part.bone)) return CommandResult::fail("no motor group for " + part.bone);
        if (drives.bones.size() != parts.size()) return CommandResult::fail("motor group includes an unknown bone");
        const int hips = avatar.bone_of("Hips");
        if (hips < 0 || parts.front().bone != avatar.skeleton.names[static_cast<std::size_t>(hips)])
            return CommandResult::fail("motors require Hips at the root of the physical assembly");
        drives.control.pelvis = schema::intern(parts.front().bone);
        const auto inverse = an::qconj(parts.front().transform.rotation);
        drives.control.pelvis_forward = an::qrotate(inverse, an::facing(avatar));
        drives.control.pelvis_up = an::qrotate(inverse, {0, 1, 0});
    }
    auto& scene_doc = *s.active()->doc;
    auto next = scene_doc.next_id();
    std::vector<scene::Command> edits;
    std::map<std::string, scene::LocalId> previous;
    scene::LocalId root{};
    if (const auto character = a.str("character"); !character.empty()) {
        root = scene::LocalId::parse(character);
        const auto* actor = scene_doc.find(root);
        if (!actor || !actor->components.contains("Transform")) return CommandResult::fail("character needs a Transform");
        for (const auto child : actor->children) {
            const auto* existing = scene_doc.find(child);
            if (!existing || !existing->components.contains("RagdollBone")) continue;
            if (motors.empty()) return CommandResult::fail("character already has a ragdoll");
            const auto& binding = existing->components.at("RagdollBone");
            const auto* bone = binding.find("bone");
            const auto* owner = binding.find("character");
            if (!owner || owner->as_string() != root.str() || !existing->components.contains("RigidBody") ||
                !bone || !drives.bones.contains(bone->as_string()) || !previous.emplace(bone->as_string(), child).second)
                return CommandResult::fail("existing ragdoll does not match the character and motor profile");
        }
        if (!previous.empty() && previous.size() != parts.size()) return CommandResult::fail("incomplete ragdoll");
    } else {
        root = std::exchange(next, scene_doc.free_id(next));
        edits.push_back(scene::cmd_create(avatar.name + " Ragdoll", {}, 0xffffffffu, root));
        edits.push_back(scene::cmd_set_component(root, "Transform", Value(Object{})));
    }
    if (!motors.empty()) {
        const auto* actor = scene_doc.find(root);
        if (!actor || !actor->components.contains("Animator")) return CommandResult::fail("motors need a character with an Animator");
        edits.push_back(scene::cmd_set_component(root, "PhysicalAnimation", schema::to_json(*schema::find_type("PhysicalAnimation"), &drives.control, scene::scene_ref_codec())));
    }
    const bool fit = a.flag("fit", previous.empty());
    if (const auto* actor = scene_doc.find(root); fit && actor && s.assets()) {
        std::vector<std::string> bones;
        for (const auto& part : parts) bones.push_back(part.bone);
        std::vector<std::vector<assets::SkinSpot>> skin(parts.size());
        const auto lock = s.asset_lock();
        for (const auto& body : body_skins(scene_doc, *actor)) {
            std::vector<std::vector<assets::SkinSpot>> spots;
            if (!assets::skin_spots(*s.assets(), assets::AssetId{body.mesh}, bones, spots, error)) {
                core::emit(core::Severity::Warning, "editor", "ragdoll: a skinned mesh of the character gives no shape, " + error);
                error.clear();
                continue;
            }
            for (std::size_t i = 0; i < spots.size(); ++i) for (const auto& spot : spots[i]) {
                const auto at = an::qrotate(body.bone_frame, {spot.at.x, spot.at.y, spot.at.z});
                skin[i].push_back({{at.x, at.y, at.z}, spot.area});
            }
        }
        physics::fit_ragdoll(parts, skin);
    }
    std::vector<scene::LocalId> ids;
    for (auto& part : parts) {
        const auto id = previous.empty() ? std::exchange(next, scene_doc.free_id(next)) : previous.at(part.bone);
        const auto attach = [&](const char* type, const auto& value) {
            edits.push_back(scene::cmd_set_component(id, type, schema::to_json(*schema::find_type(type), &value, scene::scene_ref_codec())));
        };
        if (previous.empty()) {
            edits.push_back(scene::cmd_create("Body " + part.bone, root, 0xffffffffu, id));
            attach("Transform", part.transform);
        }
        if (!motors.empty()) {
            const auto& drive = drives.bones.at(part.bone);
            if (drive.weight == 0) part.body.motion = physics::MotionType::Kinematic;
            attach("RagdollDrive", drive);
        }
        if (previous.empty()) {
            attach("RigidBody", part.body);
            attach("Collider", part.collider);
            attach("RagdollBone", an::RagdollBone{schema::EntityRef{root.value}, schema::intern(part.bone)});
            if (part.parent >= 0) {
                part.joint.body_b.id = ids[static_cast<std::size_t>(part.parent)].value;
                attach("Joint", part.joint);
            }
        } else {
            const auto& components = scene_doc.find(id)->components;
            const auto* joint = components.contains("Joint") ? components.at("Joint").find("body_b") : nullptr;
            if (part.parent < 0 ? components.contains("Joint") : !joint || joint->as_string() != ids[static_cast<std::size_t>(part.parent)].str())
                return CommandResult::fail("existing joint tree differs from the avatar");
            if (fit) {
                attach("Collider", part.collider);
                edits.push_back(scene::cmd_set_property(id, "RigidBody", "mass", Value(static_cast<double>(part.body.mass))));
                if (part.parent >= 0) edits.push_back(scene::cmd_set_property(id, "Joint", "friction", Value(static_cast<double>(part.joint.friction))));
            }
            edits.push_back(scene::cmd_set_property(id, "RigidBody", "motion", Value(part.body.motion == physics::MotionType::Kinematic ? "Kinematic" : "Dynamic")));
        }
        ids.push_back(id);
    }
    const auto applied = s.apply(scene::cmd_batch(std::move(edits)));
    if (!applied.ok) return CommandResult::fail(applied.reason);
    Array bodies;
    for (const scene::LocalId id : s.select_created(ids)) bodies.emplace_back(id.str());
    return CommandResult::success(obj({{"character", Value(s.landed(root).id.str())}, {"bodies", Value(std::move(bodies))}}));
}

CommandResult cmd_avatar_get(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, ".avatar.json")) return CommandResult::fail("path must name a .avatar.json below the assets folder");
    Value v;
    std::string error;
    an::Avatar av;
    if (!read_doc(s, path, v, error) || !an::avatar_from_json(v, av, error)) return CommandResult::fail(error);
    Array slots, bones, issues;
    for (const auto& issue : av.issues) issues.emplace_back(issue);
    for (const an::SlotBinding& sb : av.map) slots.emplace_back(obj({{"slot", Value(sb.slot)}, {"bone", Value(sb.bone)}, {"locked", Value(sb.locked)}}));
    Array twists;
    for (const an::TwistBinding& t : av.twists) twists.emplace_back(obj({{"bone", Value(t.bone)}, {"slot", Value(t.slot)}, {"child", num(static_cast<double>(t.child))}, {"undo", num(static_cast<double>(t.undo))}, {"locked", Value(t.locked)}}));
    an::Pose model;
    av.skeleton.to_model(av.skeleton.rest, model);
    for (std::size_t b = 0; b < av.skeleton.size(); ++b)
        bones.emplace_back(obj({{"name", Value(av.skeleton.names[b])}, {"parent", num(av.skeleton.parents[b])}, {"position", Value(Array{num(static_cast<double>(model[b].t.x)), num(static_cast<double>(model[b].t.y)), num(static_cast<double>(model[b].t.z))})}}));
    return CommandResult::success(obj({{"path", Value(path)}, {"name", Value(av.name)}, {"profile", Value(av.profile)}, {"slots", Value(std::move(slots))}, {"issues", Value(std::move(issues))}, {"twist", Value(std::move(twists))}, {"bones", Value(std::move(bones))}}));
}
CommandResult cmd_avatar_set_slot(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, ".avatar.json")) return CommandResult::fail("path must name a .avatar.json below the assets folder");
    Value v;
    std::string error, before;
    std::optional<core::ContentHash> read_as;
    an::Avatar av;
    if (!read_doc(s, path, v, error, &before, &read_as) || !an::avatar_from_json(v, av, error)) return CommandResult::fail(error);
    const std::string slot = a.str("slot"), bone = a.str("bone");
    if (!bone.empty() && av.skeleton.find(bone) < 0) return CommandResult::fail("the rig has no bone " + bone);
    auto it = std::find_if(av.map.begin(), av.map.end(), [&](const an::SlotBinding& sb) { return sb.slot == slot; });
    if (it == av.map.end()) {
        const an::Profile* p = an::builtin_profile(av.profile);
        if (p != nullptr && std::none_of(p->slots.begin(), p->slots.end(), [&](const an::ProfileSlot& ps) { return ps.name == slot; })) return CommandResult::fail("profile " + av.profile + " has no slot " + slot);
        av.map.push_back(an::SlotBinding{slot, bone, a.flag("locked", true)});
    } else { it->bone = bone; it->locked = a.flag("locked", true); }
    if (a.flag("locked", true)) std::erase_if(av.issues, [&](const std::string& issue) { return issue.starts_with("slot " + slot + ": doubtful,"); });
    return write_doc(s, path, an::avatar_to_json(av), before, read_as, obj({{"slot", Value(slot)}, {"bone", Value(bone)}}));
}

// play mode: every animator's states (the graph view's live highlight), Play and parameters from the editor
CommandResult cmd_live(Session& s, const CommandArgs& a) {
    ecs::World* w = s.world();
    if (w == nullptr) return CommandResult::fail("not playing: the live view reads the play world");
    std::vector<ecs::Entity> ents;
    if (a.get("entity") != nullptr) ents.push_back(ecs::Entity::from_id(static_cast<std::uint64_t>(a.num("entity"))));
    else {
        ecs::Query q(*w, ecs::QueryDesc{{ecs::type_id<an::Animator>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) ents.push_back(v.entities()[r]);
    }
    Array rows;
    for (const ecs::Entity e : ents) {
        if (!w->alive(e) || !w->has<an::Animator>(e)) continue;
        std::vector<std::string> issues;
        const auto def = an::definition_of(*w, e, &issues);
        const auto* st = w->get_read<an::AnimatorState>(e);
        Array layers, params, iss;
        if (def && st != nullptr && st->layers.size() == def->graph.layers.size()) {
            const std::span<const float> p(st->parameters.data(), st->parameters.size());
            for (std::size_t li = 0; li < def->graph.layers.size(); ++li) {
                const an::AnimatorLayerState& ls = st->layers[li];
                const an::Layer& l = def->graph.layers[li];
                const auto state_name = [&](int i) { return i >= 0 && static_cast<std::size_t>(i) < l.states.size() ? Value(l.states[static_cast<std::size_t>(i)].name) : Value(); };
                layers.emplace_back(obj({{"name", Value(l.name)}, {"state", state_name(ls.state)}, {"time", num(an::normalized(ls.time))}, {"next", state_name(ls.next)}, {"progress", num(static_cast<double>(ls.progress))}, {"weight", num(static_cast<double>(ls.weight))}}));
            }
            for (std::size_t i = 0; i < def->graph.parameters.size() && i < st->parameters.size(); ++i) params.emplace_back(obj({{"name", Value(def->graph.parameters[i].name)}, {"value", num(static_cast<double>(st->parameters[i]))}}));
        }
        for (const std::string& i : issues) iss.emplace_back(i);
        Object row{{"entity", num(static_cast<double>(e.id()))}, {"enabled", Value(w->get_read<an::Animator>(e)->enabled)}, {"layers", Value(std::move(layers))}, {"parameters", Value(std::move(params))}, {"issues", Value(std::move(iss))}};
        if (const auto* mm = w->get_read<an::MotionMatchState>(e); mm != nullptr) {
            row.emplace_back("motion_matching", obj({{"active", Value(mm->active)}, {"clip_index", num(mm->clip_index)}, {"time", num(an::normalized(mm->clip_time))},
                                                     {"jump_serial", num(static_cast<double>(mm->jump_serial))}, {"last_cost", num(static_cast<double>(mm->last_cost))},
                                                     {"foot_contacts", num(mm->foot_contacts)}}));
        }
        if (const auto* on = w->get_read<an::MoveModifiers>(e); on != nullptr && !on->active.empty()) {
            Array modifiers;
            for (const an::ActiveModifier& m : on->active) {
                const auto asset = an::modifier_asset(m.modifier.id);
                modifiers.emplace_back(obj({{"name", Value(asset != nullptr ? asset->name : assets::AssetId{m.modifier.id}.str())}, {"strength", num(static_cast<double>(m.now))},
                                            {"share", num(static_cast<double>(an::modifier_share(*on, m)))}, {"leaving", Value(m.leaving)}, {"parts", modifier_parts(*w, e, m.modifier.id)}}));
            }
            row.emplace_back("modifiers", Value(std::move(modifiers)));
            if (Value states = modifier_parts(*w, e, 0); !states.as_array().empty()) row.emplace_back("state_parts", std::move(states));
            row.emplace_back("pace", obj({{"walk", num(static_cast<double>(on->pace.walk))}, {"run", num(static_cast<double>(on->pace.run))}, {"sprint", num(static_cast<double>(on->pace.sprint))}, {"crouch", num(static_cast<double>(on->pace.crouch))}}));
        }
        rows.emplace_back(Value(std::move(row)));
    }
    const an::Stats st = an::stats();
    return CommandResult::success(obj({{"animators", Value(std::move(rows))}, {"stats", obj({{"ticked", num(st.ticked)}, {"posed", num(st.evaluated)}, {"reduced", num(st.reduced)}, {"crowd", num(st.crowd)},
                                        {"budget_us", num(static_cast<double>(st.budget_us))}, {"reserved_us", num(static_cast<double>(st.reserved_us))},
                                        {"hidden", num(st.hidden)}, {"interpolated", num(st.interpolated)}, {"postponed", num(st.postponed)}, {"protected", num(st.protected_poses)},
                                        {"mm_active", num(st.mm_active)}, {"mm_searches", num(st.mm_searches)}, {"mm_jumps", num(st.mm_jumps)}, {"mm_blocks_pruned", num(st.mm_blocks_pruned)},
                                        {"tick_ns", num(static_cast<double>(st.tick_ns))}, {"pose_ns", num(static_cast<double>(st.pose_ns))}, {"mm_search_ns", num(static_cast<double>(st.mm_search_ns))}})}}));
}

CommandResult cmd_posedb_new(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, ".posedb.json")) return CommandResult::fail("path must name a .posedb.json below the assets folder");
    if (platform::exists(file_of(s, path))) return CommandResult::fail(path + " exists");
    an::PoseDbDocument doc;
    const std::string_view fname = platform::file_name(path);
    doc.name = a.str("name", std::string(fname.substr(0, fname.size() - 12)));
    doc.sample_rate = static_cast<float>(std::max(1.0, a.num("sample_rate", 30.0)));
    const std::string av = a.str("avatar");
    if (!av.empty()) {
        if (is_asset_id(av)) doc.avatar = assets::AssetId::parse(av).str();
        else {
            std::string error;
            const auto r = record_at(s, "avatar", av, error);
            if (r == nullptr) return CommandResult::fail(error);
            if (!av.ends_with(".avatar.json")) return CommandResult::fail(av + " is no avatar (.avatar.json)");
            doc.avatar = r->id.str();
        }
    }
    return write_doc(s, path, an::pose_database_to_json(doc), "", std::nullopt, obj({{"name", Value(doc.name)}, {"avatar", Value(doc.avatar)}}));
}

CommandResult cmd_posedb_get(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, ".posedb.json")) return CommandResult::fail("path must name a .posedb.json below the assets folder");
    Value v;
    std::string error;
    an::PoseDbDocument doc;
    if (!read_doc(s, path, v, error) || !an::pose_database_from_json(v, doc, error)) return CommandResult::fail(error);
    Array clips, tags;
    for (const std::string& tag : doc.tags) tags.emplace_back(tag);
    for (const an::PoseDbClipEntry& c : doc.clips) {
        Value row = obj({{"clip", Value(c.clip)}, {"tag_mask", num(static_cast<double>(c.tag_mask))}, {"loop", Value(c.loop)},
                                {"cost_bias", num(static_cast<double>(c.cost_bias))}, {"exclude_start", num(static_cast<double>(c.exclude_start))},
                                {"exclude_end", num(static_cast<double>(c.exclude_end))}, {"no_reselection", Value(c.no_reselection)}});
        if (c.continuing_bias >= 0) row.set("continuing_bias", num(static_cast<double>(c.continuing_bias)));
        clips.emplace_back(std::move(row));
    }
    return CommandResult::success(obj({{"path", Value(path)}, {"name", Value(doc.name)}, {"avatar", Value(doc.avatar)},
                                       {"sample_rate", num(static_cast<double>(doc.sample_rate))}, {"tags", Value(std::move(tags))}, {"clips", Value(std::move(clips))}}));
}

CommandResult cmd_posedb_set_tags(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, ".posedb.json")) return CommandResult::fail("path must name a .posedb.json below the assets folder");
    Value v;
    std::string error, before;
    std::optional<core::ContentHash> read_as;
    an::PoseDbDocument doc;
    if (!read_doc(s, path, v, error, &before, &read_as)) return CommandResult::fail(error);
    const Value* tags = a.get("tags");
    if (tags == nullptr || tags->type() != core::json::Type::Array) return CommandResult::fail("tags: a list of names");
    v.set("tags", *tags);
    if (!an::pose_database_from_json(v, doc, error)) return CommandResult::fail(error);
    return write_doc(s, path, an::pose_database_to_json(doc), before, read_as, obj({{"tags", *tags}}));
}

CommandResult cmd_posedb_add_clip(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, ".posedb.json")) return CommandResult::fail("path must name a .posedb.json below the assets folder");
    Value v;
    std::string error, before;
    std::optional<core::ContentHash> read_as;
    an::PoseDbDocument doc;
    if (!read_doc(s, path, v, error, &before, &read_as) || !an::pose_database_from_json(v, doc, error)) return CommandResult::fail(error);
    std::string cid;
    if (!clip_id_of(s, a.str("clip"), a.str("clip_name"), cid, error)) return CommandResult::fail(error);
    an::PoseDbClipEntry entry;
    entry.clip = cid;
    entry.tag_mask = static_cast<std::uint32_t>(a.num("tag_mask", 1));
    entry.loop = a.flag("loop", true);
    entry.cost_bias = static_cast<float>(a.num("cost_bias", 0));
    entry.exclude_start = static_cast<float>(std::max(0.0, a.num("exclude_start", 0)));
    entry.exclude_end = static_cast<float>(std::max(0.0, a.num("exclude_end", 0)));
    entry.no_reselection = a.flag("no_reselection", false);
    entry.continuing_bias = static_cast<float>(a.num("continuing_bias", -1));
    doc.clips.push_back(entry);
    return write_doc(s, path, an::pose_database_to_json(doc), before, read_as,
                     obj({{"clip", Value(cid)}, {"index", num(static_cast<double>(doc.clips.size() - 1))}, {"clips", num(static_cast<double>(doc.clips.size()))}}));
}

CommandResult cmd_posedb_remove_clip(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, ".posedb.json")) return CommandResult::fail("path must name a .posedb.json below the assets folder");
    Value v;
    std::string error, before;
    std::optional<core::ContentHash> read_as;
    an::PoseDbDocument doc;
    if (!read_doc(s, path, v, error, &before, &read_as) || !an::pose_database_from_json(v, doc, error)) return CommandResult::fail(error);
    std::size_t idx = 0;
    if (!index_of(a, doc.clips.size(), "clip entry", idx, error)) return CommandResult::fail(error);
    doc.clips.erase(doc.clips.begin() + static_cast<std::ptrdiff_t>(idx));
    return write_doc(s, path, an::pose_database_to_json(doc), before, read_as, obj({{"clips", num(static_cast<double>(doc.clips.size()))}}));
}

CommandResult cmd_posedb_build(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (!below_assets(s, path, ".posedb.json")) return CommandResult::fail("path must name a .posedb.json below the assets folder");
    Value v;
    std::string error;
    an::PoseDbDocument doc;
    if (!read_doc(s, path, v, error) || !an::pose_database_from_json(v, doc, error)) return CommandResult::fail(error);
    if (s.assets() == nullptr) return CommandResult::fail("project assets not open");
    an::Avatar av;
    bool has_av = false;
    an::Skeleton sk;
    if (!doc.avatar.empty()) {
        std::shared_ptr<const assets::AssetRecord> rec;
        { const auto hold = s.asset_lock(); rec = s.assets()->find(assets::AssetId::parse(doc.avatar)); }
        Value av_v;
        if (rec == nullptr || !read_doc(s, rec->path, av_v, error) || !an::avatar_from_json(av_v, av, error)) {
            return CommandResult::fail(error.empty() ? "avatar " + doc.avatar + " not found" : error);
        }
        has_av = true;
        sk = av.skeleton;
    }
    struct Take { std::string path, name, id; };
    std::vector<Take> takes;
    for (const an::PoseDbClipEntry& c : doc.clips) {
        const assets::AssetId aid = assets::AssetId::parse(c.clip);
        std::string cpath, take;
        {
            const auto hold = s.asset_lock();
            if (const auto rec = s.assets()->find(aid)) cpath = rec->path;
            else if (const auto owner = s.assets()->find_subasset_owner(aid)) {
                cpath = owner->path;
                for (const assets::SubAsset& sub : owner->subassets) if (sub.id == aid && sub.name.starts_with("clip:")) { take = sub.name.substr(5); break; }
            }
        }
        if (cpath.empty()) return CommandResult::fail("clip " + c.clip + " not in manifest");
        takes.push_back({std::move(cpath), std::move(take), c.clip});
    }
    return answer_beside(s, a, "Build a pose database", [doc, sk, av, has_av, takes, path, project = s.project_folder()]() mutable {
        std::string error;
        std::vector<an::Clip> loaded;
        loaded.reserve(takes.size());
        for (const Take& take : takes) {
            std::vector<an::Clip> cs;
            an::Skeleton crig;
            if (!an::project_clips_of(project, take.path, cs, &crig, error)) return CommandResult::fail(error);
            if (sk.size() == 0 && crig.size() > 0) sk = crig;
            const auto chosen = std::ranges::find_if(cs, [&](const an::Clip& x) { return take.name.empty() || x.name == take.name; });
            if (chosen == cs.end()) return CommandResult::fail("clip " + take.id + " not found in " + take.path);
            loaded.push_back(*chosen);
        }
        std::vector<const an::Clip*> ptrs;
        ptrs.reserve(loaded.size());
        for (const an::Clip& c : loaded) ptrs.push_back(&c);
        an::PoseDatabase built;
        std::vector<std::string> warnings;
        const core::Nanoseconds t0 = core::now();
        if (!an::build_pose_database(doc, sk, has_av ? &av : nullptr, ptrs, built, warnings, error)) return CommandResult::fail(error);
        const std::vector<std::uint8_t> blob = an::serialize_pose_database(built);
        const core::Nanoseconds build_ns = core::now() - t0;
        Array ws;
        for (const std::string& w : warnings) ws.emplace_back(w);
        return CommandResult::success(obj({{"path", Value(path)}, {"clips", num(static_cast<double>(built.clip_infos.size()))},
                                           {"frames", num(static_cast<double>(built.frames.size()))}, {"blocks", num(static_cast<double>(built.blocks.size()))},
                                           {"bytes", num(static_cast<double>(blob.size()))}, {"build_ns", num(static_cast<double>(build_ns))},
                                           {"warnings", Value(std::move(ws))}}));
    });
}
CommandResult cmd_play(Session& s, const CommandArgs& a) {
    ecs::World* w = s.world();
    if (w == nullptr) return CommandResult::fail("not playing");
    const ecs::Entity e = ecs::Entity::from_id(static_cast<std::uint64_t>(a.num("entity")));
    const auto def = w->alive(e) ? an::definition_of(*w, e) : nullptr;
    auto* st = def ? w->get<an::AnimatorState>(e) : nullptr;
    if (st == nullptr) return CommandResult::fail("no animator with a graph at that entity");
    if (st->layers.size() != def->graph.layers.size()) an::reset(*def, *st);
    const int layer = static_cast<int>(a.num("layer", 0));
    const bool ok = a.get("fade") != nullptr ? an::cross_fade(*def, *st, layer, a.str("state"), static_cast<float>(a.num("fade")), true, static_cast<float>(a.num("time", 0)))
                                             : an::play(*def, *st, layer, a.str("state"), static_cast<float>(a.num("time", -1)));
    if (!ok) return CommandResult::fail("no state " + a.str("state") + " in layer " + std::to_string(layer));
    return CommandResult::success(obj({{"state", Value(a.str("state"))}}));
}
CommandResult cmd_set(Session& s, const CommandArgs& a) {
    ecs::World* w = s.world();
    if (w == nullptr) return CommandResult::fail("not playing");
    const ecs::Entity e = ecs::Entity::from_id(static_cast<std::uint64_t>(a.num("entity")));
    const auto def = w->alive(e) ? an::definition_of(*w, e) : nullptr;
    auto* st = def ? w->get<an::AnimatorState>(e) : nullptr;
    if (st == nullptr) return CommandResult::fail("no animator with a graph at that entity");
    if (!an::set_parameter(*def, *st, an::parameter_index(*def, a.str("parameter")), static_cast<float>(a.num("value")))) return CommandResult::fail("no parameter " + a.str("parameter"));
    return CommandResult::success(obj({{"parameter", Value(a.str("parameter"))}, {"value", num(a.num("value"))}}));
}

// --- panels ---------------------------------------------------------------------------------------------------------

std::string status_of(const CommandResult& r) { return r.ok ? std::string() : r.error; }

// The timeline: a clip's summary (the clip inspector), a scrub bar whose pose the runtime's sampler computes (drawn as a side
// and a front view of the skeleton), its events and markers on the time axis, events added at the scrub time.
class TimelinePanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "animtimeline"; }
    void tick(Session&, ui::Element&, float dt) override {
        if (!playing_ || duration_ <= 0) return;
        time_ = std::fmod(time_ + dt, duration_);
        dirty = true;
    }
    void build(Session& s, ui::Element& root) override {
        ui::Element& bar = add_child(root, "VisualElement", "animtimeline-bar", "jage-toolbar");
        std::vector<std::string> files = assets_ending(s, ".clip.json");
        for (const char* ext : {".glb", ".gltf", ".fbx", ".FBX"}) { const std::vector<std::string> more = assets_ending(s, ext); files.insert(files.end(), more.begin(), more.end()); }
        if (clip_.empty() && !files.empty()) clip_ = files.front();
        ui::Element& pick = add_child(bar, "Dropdown", "animtimeline-file", "jage-grow");
        std::string choices;
        for (const std::string& f : files) ui::append_choice(choices, f);
        pick.set_attribute("choices", choices);
        pick.set_selected_index(static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, std::find(files.begin(), files.end(), clip_) - files.begin())));
        pick.on_change = [this, files](ui::Element& e) { if (e.selected_index() < files.size()) { clip_ = files[e.selected_index()]; name_.clear(); time_ = 0; dirty = true; } };
        if (clip_.empty()) { add_child(root, "Label", "", "jage-hint", "No clips: import a model with animations or convert Unity .anim files"); return; }
        const CommandResult got = s.run("anim.clip.get", obj({{"clip", Value(clip_)}}));
        // read once and held: the next build of the panel has it at once
        if (got.later) {
            when_answered(s, got, [this](Session&, const CommandResult&) { dirty = true; });
            add_child(root, "Label", "", "jage-hint", "Reading " + clip_);
            return;
        }
        if (!got.ok) { add_child(root, "Label", "", "jage-console--warning", got.error); return; }
        const Array& clips = got.value.find("clips")->as_array();
        std::vector<std::string> names;
        for (const Value& c : clips) names.push_back(c.find("name")->as_string());
        if (std::find(names.begin(), names.end(), name_) == names.end()) name_ = names.empty() ? std::string() : names.front();
        ui::Element& npick = add_child(bar, "Dropdown", "animtimeline-clip", "");
        std::string nchoices;
        for (const std::string& n : names) ui::append_choice(nchoices, n);
        npick.set_attribute("choices", nchoices);
        npick.set_selected_index(static_cast<std::size_t>(std::find(names.begin(), names.end(), name_) - names.begin()));
        npick.on_change = [this, names](ui::Element& e) { if (e.selected_index() < names.size()) { name_ = names[e.selected_index()]; time_ = 0; dirty = true; } };
        ui::Element& play = add_child(bar, "Button", "animtimeline-play", "", playing_ ? "Pause" : "Play");
        play.on_click = [this](ui::Element&) { playing_ = !playing_; dirty = true; };
        const Value* info = nullptr;
        for (const Value& c : clips) if (c.find("name")->as_string() == name_) info = &c;
        if (info == nullptr) return;
        duration_ = static_cast<float>(info->find("duration")->as_double());
        char summary[256];
        std::snprintf(summary, sizeof summary, "%.3f s at %g fps, %lld bones, %lld of %lld keys kept, %lld bytes (raw %lld)%s", info->find("duration")->as_double(), info->find("sample_rate")->as_double(),
                      static_cast<long long>(info->find("bones")->as_int()), static_cast<long long>(info->find("kept_keys")->as_int()), static_cast<long long>(info->find("source_keys")->as_int()),
                      static_cast<long long>(info->find("bytes")->as_int()), static_cast<long long>(info->find("raw_bytes")->as_int()), info->find("loop")->as_bool() ? ", looping" : "");
        add_child(root, "Label", "animtimeline-summary", "jage-dim", summary);
        for (const auto& curve : info->find("distance_curves")->as_array()) {
            const auto& samples = curve.find("samples")->as_array();
            if (samples.empty()) continue;
            char range[128];
            std::snprintf(range, sizeof range, "%s at %.3f s   %+.3f to %+.3f m", curve.find("mode")->as_string().c_str(),
                          curve.find("marker_seconds")->as_double(), samples.front().as_array()[1].as_double(), samples.back().as_array()[1].as_double());
            add_child(root, "Label", "", "jage-dim", range);
        }
        ui::Element& scrub = add_child(root, "Slider", "animtimeline-time", "");
        scrub.set_attribute("low", "0");
        char high[32];
        std::snprintf(high, sizeof high, "%.4f", static_cast<double>(duration_));
        scrub.set_attribute("high", high);
        scrub.set_value(static_cast<double>(time_));
        scrub.on_change = [this](ui::Element& e) { time_ = static_cast<float>(e.value()); playing_ = false; dirty = true; };
        // the pose at the scrub time: the same sampler the evaluator runs
        const CommandResult pose = s.run("anim.pose", obj({{"clip", Value(clip_)}, {"name", Value(name_)}, {"time", num(static_cast<double>(time_))}}));
        bones_.clear();
        if (pose.ok) for (const Value& b : pose.value.find("bones")->as_array()) {
            const Array& p = b.find("position")->as_array();
            bones_.push_back({static_cast<int>(b.find("parent")->as_int()), static_cast<float>(p[0].as_double()), static_cast<float>(p[1].as_double()), static_cast<float>(p[2].as_double())});
        }
        const std::string take = clip_ + "@" + name_;
        reach_ = pose_view_reach(bones_, take == reach_of_ ? reach_ : pose_view_reach({}));
        reach_of_ = take;
        char now[64];
        std::snprintf(now, sizeof now, "%.3f s", static_cast<double>(time_));
        add_child(root, "Label", "animtimeline-now", "jage-dim", pose.ok ? std::string(now) : pose.error);
        events_.clear();
        for (const Value& e : info->find("event_list")->as_array()) events_.push_back({static_cast<float>(e.find("time")->as_double()), e.find("name")->as_string(), false});
        for (const Value& m : info->find("markers")->as_array()) events_.push_back({static_cast<float>(m.find("time")->as_double()), m.find("name")->as_string(), true});
        warps_.clear();
        const Array& warp = info->find("warp")->as_array();
        for (const Value& w : warp) warps_.push_back({static_cast<float>(w.find("start")->as_double()), static_cast<float>(w.find("end")->as_double())});
        contacts_.clear();
        const Array& contacts = info->find("contacts")->as_array();
        for (const Value& c : contacts) {
            const std::string lane = c.find("limb")->as_string() + (c.find("part") != nullptr ? " " + c.find("part")->as_string() : std::string());
            contacts_.push_back({lane, static_cast<float>(c.find("from")->as_double()), static_cast<float>(c.find("to")->as_double())});
        }
        ui::Element& view = add_child(root, "VisualElement", "animtimeline-view", "jage-grow jage-graph-canvas");
        view.on_paint = [this](ui::Element& e, ui::DrawList& out, const ui::Rect&) { paint(e, out); };
        // warp windows (a .clip.json's or a take's): range, scale limits per axis, pin; each edit is anim.clip.set_warp
        auto warp_args = [this](std::initializer_list<std::pair<const char*, Value>> extra) { Value v = obj({{"path", Value(clip_)}, {"name", Value(name_)}}); for (const auto& [k, x] : extra) v.set(k, x); return v; };
        for (std::size_t i = 0; i < warp.size(); ++i) {
            const Value& w = warp[i];
            const double index = static_cast<double>(i);
            ui::Element& row = add_child(root, "VisualElement", "animtimeline-warp-" + std::to_string(i), "jage-toolbar");
            char text[200];
            std::snprintf(text, sizeof text, "warp %s %.3f-%.3f s, turn %g deg, offset %g m%s%s", w.find("target")->as_string().c_str(), w.find("start")->as_double(), w.find("end")->as_double(),
                          w.find("max_turn")->as_double(), w.find("max_offset")->as_double(), w.find("pin") != nullptr ? ", pin " : "", w.find("pin") != nullptr ? w.find("pin")->as_string().c_str() : "");
            add_child(row, "Label", "", "jage-grow", text);
            ui::Element& from = add_child(row, "Button", "animtimeline-warp-start-" + std::to_string(i), "", "Start Here");
            from.on_click = [this, &s, warp_args, index](ui::Element&) { status_ = status_of(s.run("anim.clip.set_warp", warp_args({{"index", num(index)}, {"start", num(static_cast<double>(time_))}}))); dirty = true; };
            ui::Element& to = add_child(row, "Button", "animtimeline-warp-end-" + std::to_string(i), "", "End Here");
            to.on_click = [this, &s, warp_args, index](ui::Element&) { status_ = status_of(s.run("anim.clip.set_warp", warp_args({{"index", num(index)}, {"end", num(static_cast<double>(time_))}}))); dirty = true; };
            for (const char* key : {"min_scale", "max_scale"}) {
                const Array& range = w.find(key)->as_array();
                char shown[64];
                std::snprintf(shown, sizeof shown, "%g %g %g", range[0].as_double(), range[1].as_double(), range[2].as_double());
                ui::Element& f = add_child(row, "TextField", std::string("animtimeline-warp-") + key + "-" + std::to_string(i), "", shown);
                f.set_attribute("placeholder", key);
                f.set_attribute("is-delayed", "true");
                f.on_change = [this, &s, warp_args, index, key](ui::Element& e) {
                    float x = 0, y = 0, z = 0;
                    if (std::sscanf(e.text().c_str(), "%f %f %f", &x, &y, &z) != 3) { status_ = std::string(key) + ": three numbers, x y z"; dirty = true; return; }
                    status_ = status_of(s.run("anim.clip.set_warp", warp_args({{"index", num(index)}, {key, Value(Array{num(static_cast<double>(x)), num(static_cast<double>(y)), num(static_cast<double>(z))})}})));
                    dirty = true;
                };
            }
            ui::Element& remove = add_child(row, "Button", "animtimeline-warp-remove-" + std::to_string(i), "", "Remove");
            remove.on_click = [this, &s, warp_args, index](ui::Element&) { status_ = status_of(s.run("anim.clip.remove_warp", warp_args({{"index", num(index)}}))); dirty = true; };
        }
        {
            ui::Element& row = add_child(root, "VisualElement", "", "jage-toolbar");
            ui::Element& target = add_child(row, "TextField", "animtimeline-warp-target", "jage-grow", "");
            target.set_attribute("placeholder", "warp target");
            ui::Element& add = add_child(row, "Button", "animtimeline-add-warp", "", "Add Warp Window Here");
            add.on_click = [this, &s, warp_args, &target](ui::Element&) { status_ = status_of(s.run("anim.clip.set_warp", warp_args({{"target", Value(target.text())}, {"start", num(static_cast<double>(time_))}}))); dirty = true; };
        }
        // contacts: a planted foot or a held grip per row, each edit is anim.clip.set_contact
        if (!contacts.empty()) {
            ui::Element& list = add_child(root, "ScrollView", "animtimeline-contacts", "");
            list.set_inline_style("max-height: 140px;");
            for (std::size_t i = 0; i < contacts.size(); ++i) {
                const Value& c = contacts[i];
                const double index = static_cast<double>(i);
                ui::Element& row = add_child(list, "VisualElement", "", "jage-toolbar");
                char text[200];
                std::snprintf(text, sizeof text, "%s %s %.3f-%.3f s", c.find("limb")->as_string().c_str(), c.find("part") != nullptr ? c.find("part")->as_string().c_str() : "holds", c.find("from")->as_double(), c.find("to")->as_double());
                add_child(row, "Label", "animtimeline-contact-" + std::to_string(i), "jage-grow", text);
                if (c.find("part") == nullptr) {
                    ui::Element& on = add_child(row, "TextField", "animtimeline-contact-on-" + std::to_string(i), "", c.find("on") != nullptr ? c.find("on")->as_string() : std::string());
                    on.set_attribute("placeholder", "slot, bone or socket");
                    on.set_attribute("is-delayed", "true");
                    on.on_change = [this, &s, warp_args, index](ui::Element& e) { status_ = status_of(s.run("anim.clip.set_contact", warp_args({{"index", num(index)}, {"on", Value(e.text())}}))); dirty = true; };
                }
                for (const auto& [key, title] : {std::pair<const char*, const char*>{"from", "Start Here"}, {"to", "End Here"}}) {
                    ui::Element& set = add_child(row, "Button", std::string("animtimeline-contact-") + key + "-" + std::to_string(i), "", title);
                    set.on_click = [this, &s, warp_args, index, key](ui::Element&) { status_ = status_of(s.run("anim.clip.set_contact", warp_args({{"index", num(index)}, {key, num(static_cast<double>(time_))}}))); dirty = true; };
                }
                ui::Element& remove = add_child(row, "Button", "animtimeline-contact-remove-" + std::to_string(i), "", "Remove");
                remove.on_click = [this, &s, warp_args, index](ui::Element&) { status_ = status_of(s.run("anim.clip.remove_contact", warp_args({{"index", num(index)}}))); dirty = true; };
            }
        }
        {
            ui::Element& row = add_child(root, "VisualElement", "", "jage-toolbar");
            ui::Element& limb = add_child(row, "Dropdown", "animtimeline-contact-limb", "");
            static constexpr const char* kLimbs[] = {"foot.L", "foot.R", "hand.L", "hand.R"};
            std::string choices_of;
            for (const char* l : kLimbs) ui::append_choice(choices_of, l);
            limb.set_attribute("choices", choices_of);
            limb.set_selected_index(limb_);
            limb.on_change = [this](ui::Element& e) { if (e.selected_index() < 4) limb_ = e.selected_index(); };
            ui::Element& add = add_child(row, "Button", "animtimeline-add-contact", "", "Add Contact Here");
            add.on_click = [this, &s, warp_args](ui::Element&) { status_ = status_of(s.run("anim.clip.set_contact", warp_args({{"limb", Value(kLimbs[limb_])}, {"from", num(static_cast<double>(time_))}}))); dirty = true; };
            ui::Element& rig = add_child(row, "TextField", "animtimeline-contact-rig", "jage-grow", rig_);
            rig.set_attribute("placeholder", clip_.ends_with(".clip.json") ? "the clip's rig: .avatar.json or model" : "rig (default: the model's own)");
            rig.on_change = [this](ui::Element& e) { rig_ = e.text(); };
            ui::Element& find = add_child(row, "Button", "animtimeline-find-contacts", "", "Find Contacts");
            find.on_click = [this, &s, warp_args](ui::Element&) {
                const CommandResult r = s.run("anim.clip.find_contacts", warp_args({{"avatar", Value(rig_)}}));
                when_answered(s, r, [this](Session&, const CommandResult& done) { status_ = status_of(done); dirty = true; });
            };
        }
        if (clip_.ends_with(".clip.json")) {
            ui::Element& row = add_child(root, "VisualElement", "", "jage-toolbar");
            ui::Element& ev = add_child(row, "TextField", "animtimeline-event-name", "jage-grow", "");
            ev.set_attribute("placeholder", "event name");
            ui::Element& adde = add_child(row, "Button", "animtimeline-add-event", "", "Add Event Here");
            adde.on_click = [this, &s, &ev](ui::Element&) { status_ = status_of(s.run("anim.clip.add_event", obj({{"path", Value(clip_)}, {"time", num(static_cast<double>(time_))}, {"name", Value(ev.text())}}))); dirty = true; };
            ui::Element& addm = add_child(row, "Button", "animtimeline-add-marker", "", "Add Marker Here");
            addm.on_click = [this, &s, &ev](ui::Element&) { status_ = status_of(s.run("anim.clip.add_marker", obj({{"path", Value(clip_)}, {"time", num(static_cast<double>(time_))}, {"name", Value(ev.text())}}))); dirty = true; };
        }
        if (!status_.empty()) add_child(root, "Label", "", "jage-console--warning", status_);
    }

private:
    struct Mark { float time; std::string name; bool marker; };
    struct Warp { float start, end; };
    struct Stand { std::string lane; float from, to; };
    void paint(ui::Element& view, ui::DrawList& out) {
        const ui::Rect r = view.box().world;
        out.push_clip(r);
        // the time axis along the bottom: events in orange, markers in green, the scrub time in white
        const float axis = r.y + r.height - 14;
        out.line(r.x + 8, axis, r.x + r.width - 8, axis, 1, ui::Color::rgba(1, 1, 1, 0.3f));
        auto at = [&](float t) { return r.x + 8 + (duration_ > 0 ? t / duration_ : 0) * (r.width - 16); };
        for (const Warp& w : warps_) out.rect(ui::Rect{at(w.start), axis - 5, std::max(1.0f, at(w.end) - at(w.start)), 4}, ui::Color::rgba(0.35f, 0.6f, 1, 0.7f));
        // a lane per planted part and holding hand above the axis; one over a loop's end is two bars
        std::vector<std::string> lanes;
        for (const Stand& c : contacts_) if (std::find(lanes.begin(), lanes.end(), c.lane) == lanes.end()) lanes.push_back(c.lane);
        for (const Stand& c : contacts_) {
            const float y = axis - 14 - 6 * static_cast<float>(std::find(lanes.begin(), lanes.end(), c.lane) - lanes.begin());
            const ui::Color color = c.lane.starts_with("hand") ? ui::Color::rgba(1, 0.8f, 0.3f, 0.8f) : ui::Color::rgba(0.4f, 0.9f, 0.5f, 0.8f);
            const auto bar = [&](float a, float b) { out.rect(ui::Rect{at(a), y, std::max(1.0f, at(b) - at(a)), 4}, color); };
            if (c.from <= c.to) bar(c.from, c.to); else { bar(c.from, duration_); bar(0, c.to); }
        }
        for (const Mark& m : events_) out.line(at(m.time), axis - 8, at(m.time), axis + 6, 2, m.marker ? ui::Color::rgba(0.4f, 0.9f, 0.5f, 1) : ui::Color::rgba(1, 0.6f, 0.2f, 1));
        out.line(at(time_), r.y + 4, at(time_), axis + 6, 1, ui::Color::rgba(1, 1, 1, 0.8f));
        paint_pose_views(out, ui::Rect{r.x, r.y, r.width, axis - 12 - 6 * static_cast<float>(lanes.size()) - r.y}, bones_, reach_);
        out.pop_clip();
    }
    std::string clip_, name_, status_;
    float time_ = 0, duration_ = 0;
    bool playing_ = false;
    std::vector<PoseViewBone> bones_;
    PoseViewReach reach_;
    std::string reach_of_;
    std::vector<Mark> events_;
    std::vector<Warp> warps_;
    std::vector<Stand> contacts_;
    std::string rig_;
    std::size_t limb_ = 0;
};

// The avatar editor: the mapper's proposal per slot, the rig's T-pose (rest) drawn with the mapped bones highlighted, a slot
// fixed by hand and locked.
class AvatarPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "avatar"; }
    void build(Session& s, ui::Element& root) override {
        ui::Element& bar = add_child(root, "VisualElement", "avatar-bar", "jage-toolbar");
        const std::vector<std::string> files = assets_ending(s, ".avatar.json");
        if (avatar_.empty() && !files.empty()) avatar_ = files.front();
        ui::Element& pick = add_child(bar, "Dropdown", "avatar-file", "jage-grow");
        std::string choices;
        for (const std::string& f : files) ui::append_choice(choices, f);
        pick.set_attribute("choices", choices);
        pick.set_selected_index(static_cast<std::size_t>(std::max<std::ptrdiff_t>(0, std::find(files.begin(), files.end(), avatar_) - files.begin())));
        pick.on_change = [this, files](ui::Element& e) { if (e.selected_index() < files.size()) { avatar_ = files[e.selected_index()]; dirty = true; } };
        ui::Element& model = add_child(bar, "TextField", "avatar-model", "jage-grow", "");
        model.set_attribute("placeholder", "model below assets");
        ui::Element& map = add_child(bar, "Button", "avatar-map", "", "Map Model");
        map.on_click = [this, &s, &model](ui::Element&) {
            std::string path = model.text();
            const std::size_t dot = path.rfind('.');
            path = (dot == std::string::npos ? path : path.substr(0, dot)) + ".avatar.json";
            const CommandResult r = s.run("anim.avatar.new", obj({{"model", Value(model.text())}, {"path", Value(path)}}));
            when_answered(s, r, [this, path](Session&, const CommandResult& made) {
                status_ = status_of(made);
                if (made.ok) avatar_ = path;
                dirty = true;
            });
        };
        motor_inspector(s, root);
        auto& ragdoll = add_child(bar, "Button", "avatar-ragdoll", "", "Build Ragdoll");
        ragdoll.on_click = [this, &s](ui::Element&) {
            Value args = obj({{"path", Value(avatar_)}});
            if (!motors_.empty()) args.set("motors", Value(motors_));
            if (s.active() && s.active()->doc) {
                const auto* selected = s.active()->doc->find(s.primary());
                if (selected && selected->components.contains("Animator")) args.set("character", Value(s.primary().str()));
            }
            status_ = status_of(s.run("anim.avatar.ragdoll", args));
            dirty = true;
        };
        if (!status_.empty()) add_child(root, "Label", "", "jage-console--warning", status_);
        if (avatar_.empty()) { add_child(root, "Label", "", "jage-hint", "No avatar: Map Model proposes one from a rig's topology"); return; }
        const CommandResult got = s.run("anim.avatar.get", obj({{"path", Value(avatar_)}}));
        if (!got.ok) { add_child(root, "Label", "", "jage-console--warning", got.error); return; }
        bones_.clear();
        mapped_.clear();
        for (const Value& b : got.value.find("bones")->as_array()) {
            const Array& p = b.find("position")->as_array();
            bones_.push_back({b.find("name")->as_string(), static_cast<int>(b.find("parent")->as_int()), static_cast<float>(p[0].as_double()), static_cast<float>(p[1].as_double())});
        }
        ui::Element& view = add_child(root, "VisualElement", "avatar-view", "jage-graph-canvas");
        view.set_inline_style("height: 260px;");
        view.on_paint = [this](ui::Element& e, ui::DrawList& out, const ui::Rect&) { paint(e, out); };
        contact_check(s, root);
        ui::Element& list = add_child(root, "ScrollView", "avatar-slots", "jage-grow");
        for (const Value& issue : got.value.find("issues")->as_array()) add_child(list, "Label", "", "jage-console--warning", issue.as_string());
        std::string bone_choices = "(none)";
        for (const BoneView& b : bones_) ui::append_choice(bone_choices, b.name);
        for (const Value& sl : got.value.find("slots")->as_array()) {
            const std::string slot = sl.find("slot")->as_string(), bone = sl.find("bone")->as_string();
            if (!bone.empty()) mapped_.push_back(bone);
            ui::Element& row = add_child(list, "VisualElement", "", "jage-toolbar");
            add_child(row, "Label", "", "jage-grow", slot + (sl.find("locked")->as_bool() ? "  (locked)" : ""));
            ui::Element& dd = add_child(row, "Dropdown", "avatar-slot-" + slot, "jage-grow");
            dd.set_attribute("choices", bone_choices);
            std::size_t sel = 0;
            for (std::size_t i = 0; i < bones_.size(); ++i) if (bones_[i].name == bone) sel = i + 1;
            dd.set_selected_index(sel);
            dd.on_change = [this, &s, slot](ui::Element& e) {
                const std::string b = e.selected_index() == 0 || e.selected_index() > bones_.size() ? std::string() : bones_[e.selected_index() - 1].name;
                status_ = status_of(s.run("anim.avatar.set_slot", obj({{"path", Value(avatar_)}, {"slot", Value(slot)}, {"bone", Value(b)}, {"locked", Value(true)}})));
                dirty = true;
            };
        }
    }

private:
    struct BoneView { std::string name; int parent; float x, y; };
    void paint(ui::Element& view, ui::DrawList& out) {
        const ui::Rect r = view.box().world;
        if (bones_.empty()) return;
        float lo = 1e30f, hi = -1e30f;
        for (const BoneView& b : bones_) { lo = std::min(lo, b.y); hi = std::max(hi, b.y); }
        const float scale = (r.height - 20) / std::max(0.1f, hi - lo);
        const float cx = r.x + r.width / 2, base = r.y + r.height - 10;
        out.push_clip(r);
        for (const BoneView& b : bones_) {
            if (b.parent < 0 || static_cast<std::size_t>(b.parent) >= bones_.size()) continue;
            const BoneView& p = bones_[static_cast<std::size_t>(b.parent)];
            const bool mapped = std::find(mapped_.begin(), mapped_.end(), b.name) != mapped_.end();
            out.line(cx + b.x * scale, base - (b.y - lo) * scale, cx + p.x * scale, base - (p.y - lo) * scale, mapped ? 3.0f : 1.0f, mapped ? ui::Color::rgba(0.4f, 0.9f, 0.5f, 1) : ui::Color::rgba(1, 1, 1, 0.35f));
        }
        out.pop_clip();
    }
    // a clip on this body: its feet, grips and turns checked, or carried over from another body with before and after
    void contact_check(Session& s, ui::Element& root) {
        ui::Element& bar = add_child(root, "VisualElement", "avatar-clip-bar", "jage-toolbar");
        const auto field = [&](const char* id, const char* hint, std::string& value) {
            ui::Element& f = add_child(bar, "TextField", id, "jage-grow", value);
            f.set_attribute("placeholder", hint);
            f.on_change = [&value](ui::Element& e) { value = e.text(); };
        };
        field("avatar-clip", "clip: .clip.json or model", clip_);
        field("avatar-clip-name", "take", take_);
        field("avatar-clip-source", "its rig (default: the model's own)", source_);
        field("avatar-clip-out", "written .clip.json", out_);
        const auto show = [this, &s](const CommandResult& r, bool pair) {
            when_answered(s, r, [this, pair](Session&, const CommandResult& done) {
                status_ = status_of(done);
                before_ = done.ok && pair ? *done.value.find("before") : Value{};
                after_ = done.ok ? pair ? *done.value.find("after") : done.value : Value{};
                left_ = Value{};
                if (const Value* m = done.ok && pair ? done.value.find("remarks") : nullptr; m != nullptr) left_ = *m;
                dirty = true;
            });
        };
        ui::Element& check = add_child(bar, "Button", "avatar-check", "", "Check Clip");
        check.on_click = [this, &s, show](ui::Element&) { show(s.run("anim.clip.check", obj({{"clip", Value(clip_)}, {"name", Value(take_)}, {"avatar", Value(avatar_)}})), false); };
        ui::Element& carry = add_child(bar, "Button", "avatar-retarget", "", "Retarget Clip");
        carry.on_click = [this, &s, show](ui::Element&) { show(s.run("anim.clip.retarget", obj({{"clip", Value(clip_)}, {"name", Value(take_)}, {"source_avatar", Value(source_)}, {"avatar", Value(avatar_)}, {"path", Value(out_)}})), true); };
        const auto line = [&](const char* id, const char* what, const Value& v) {
            if (v.find("slip_mm") == nullptr) return;
            char text[256];
            std::snprintf(text, sizeof text, "%s: feet slip %.2f mm, %.2f mm into and %.2f mm above the floor, hands %.2f mm off", what, v.find("slip_mm")->as_double(), v.find("below_floor_mm")->as_double(), v.find("above_floor_mm")->as_double(), v.find("grip_off_mm")->as_double());
            std::string all = text;
            if (const Value* turn = v.find("fastest_against_source"); turn != nullptr) { std::snprintf(text, sizeof text, ", %s turns %.2f times as fast as in the source", v.find("fastest_joint")->as_string().c_str(), turn->as_double()); all += text; }
            else if (const Value* joints = v.find("joints"); joints != nullptr) {
                const Value* fastest = nullptr;
                for (const Value& j : joints->as_array()) if (fastest == nullptr || j.find("degrees_per_second")->as_double() > fastest->find("degrees_per_second")->as_double()) fastest = &j;
                if (fastest != nullptr) { std::snprintf(text, sizeof text, ", fastest %s at %.0f degrees a second", fastest->find("joint")->as_string().c_str(), fastest->find("degrees_per_second")->as_double()); all += text; }
            }
            add_child(root, "Label", id, "jage-dim", all);
            if (const Value* feet = v.find("feet")) for (const Value& f : feet->as_array()) {
                std::snprintf(text, sizeof text, "Foot %s lowest ankle %.2f mm, %sball %.2f mm above floor", f.find("limb")->as_string().c_str(),
                    f.find("ankle_low_mm")->as_double(), f.find("mapped_ball")->as_bool() ? "" : "estimated ", f.find("ball_low_mm")->as_double());
                add_child(root, "Label", "", "jage-dim", text);
            }
        };
        line("avatar-check-before", "before", before_);
        line("avatar-check-after", before_.find("slip_mm") != nullptr ? "after" : "clip", after_);
        if (left_.type() == Type::Array) for (const Value& m : left_.as_array()) add_child(root, "Label", "", "jage-console--warning", "not kept: " + m.find("text")->as_string());
    }
    std::string clip_, take_, source_, out_;
    Value before_, after_, left_;
    void motor_inspector(Session& s, ui::Element& root) {
        auto& bar = add_child(root, "VisualElement", "motor-bar", "jage-toolbar");
        auto& path = add_child(bar, "TextField", "motor-path", "jage-grow", motors_);
        path.set_attribute("placeholder", "Optional .ragdoll.json");
        path.on_change = [this](ui::Element& e) { motors_ = e.text(); };
        add_child(bar, "Button", "motor-open", "", "Inspect").on_click = [this, &s](ui::Element&) {
            const auto r = s.run("anim.ragdoll.get", obj({{"path", motors_}}));
            status_ = status_of(r);
            if (r.ok) profile_ = r.value;
            dirty = true;
        };
        add_child(bar, "Button", "motor-new", "", "New Group").on_click = [this](ui::Element&) {
            if (!profile_.find("groups")) profile_ = obj({{"face_up", "Back"}, {"face_down", "Front"}, {"groups", Array{}}});
            profile_.find("groups")->as_array().push_back(obj({{"name", ""}, {"bones", Array{}}}));
            dirty = true;
        };
        if (!profile_.find("groups")) return;
        add_child(bar, "Button", "motor-save", "", "Save").on_click = [this, &s](ui::Element&) {
            Value args = profile_;
            std::erase_if(args.as_object(), [](const auto& kv) { return !names_motor_param(kv.first); });
            args.set("path", motors_);
            status_ = status_of(s.run("anim.ragdoll.set", args));
            dirty = true;
        };
        add_child(bar, "Button", "motor-close", "", "Close").on_click = [this](ui::Element&) { profile_ = Value{}; dirty = true; };
        auto& list = add_child(root, "ScrollView", "motor-inspector", "jage-grow");
        const auto field = [&](int index, std::string key, Value fallback) {
            auto& data = index < 0 ? profile_ : profile_.find("groups")->as_array()[static_cast<std::size_t>(index)];
            const auto* entry = data.find(key);
            const auto& value = entry ? *entry : fallback;
            auto& row = add_child(list, "VisualElement", "", "jage-toolbar");
            add_child(row, "Label", "", "", key);
            auto& edit = add_child(row, "TextField", "motor-" + std::to_string(index) + "-" + key, "jage-grow",
                                   value.type() == Type::String ? value.as_string() : core::json::write(value));
            edit.on_change = [this, index, key, kind = fallback.type()](ui::Element& e) {
                auto& item = index < 0 ? profile_ : profile_.find("groups")->as_array()[static_cast<std::size_t>(index)];
                Value input;
                core::json::ParseError error;
                if (kind == Type::String || !core::json::parse(e.text(), input, error)) input = Value(e.text());
                item.set(key, std::move(input));
            };
        };
        field(-1, "face_up", "");
        field(-1, "face_down", "");
        field(-1, "blend_seconds", 1);
        field(-1, "rest_linear", 0.06);
        field(-1, "rest_angular", 0.2);
        field(-1, "rest_seconds", 0.2);
        field(-1, "ground_distance", 3);
        field(-1, "step_angle", 0);
        field(-1, "brace", 0);
        const auto size = profile_.find("groups")->as_array().size();
        for (std::size_t i = 0; i < size; ++i) {
            const int index = static_cast<int>(i);
            field(index, "name", "");
            field(index, "bones", Array{});
            field(index, "strength", 12);
            field(index, "damping", 1);
            field(index, "max_force", 5000);
            field(index, "weight", 0);
            field(index, "recovery", 0.4);
            add_child(list, "Button", "motor-remove-" + std::to_string(i), "", "Remove Group").on_click = [this, index](ui::Element&) {
                auto& groups = profile_.find("groups")->as_array();
                groups.erase(groups.begin() + index);
                dirty = true;
            };
        }
    }
    std::string motors_;
    Value profile_;
    std::string avatar_, status_;
    std::vector<BoneView> bones_;
    std::vector<std::string> mapped_;
};

}  // namespace

std::unique_ptr<Panel> make_animation_panel(std::string_view id) {
    if (id == "animgraph") return make_animation_graph_panel();
    if (id == "animtimeline") return std::make_unique<TimelinePanel>();
    if (id == "avatar") return std::make_unique<AvatarPanel>();
    return nullptr;
}

void link_animation_editor_commands() noexcept { link_animation_graph_commands(); }

}  // namespace jage::editor

namespace jage::editor {
namespace {

scene::LocalId local_of(std::uint64_t ref) { return ref <= 0xFFFFFFFFu ? scene::LocalId{static_cast<std::uint32_t>(ref)} : scene::LocalId{}; }
constexpr CommandParam kConstraint[] = {{"id", "string", "local id of the entity with the TransformConstraint (default: the primary selection)", false}};

// The entity's TransformConstraint with its sources' document placements: what activate and zero rewrite as one undo step.
CommandResult constraint_edit(Session& s, const CommandArgs& a, bool activate) {
    if (s.active() == nullptr) return CommandResult::fail("no active scene");
    const scene::Document& doc = *s.active()->doc;
    const std::string arg = a.str("id");
    const scene::LocalId id = arg.empty() || arg == "primary" ? s.primary() : scene::LocalId::parse(arg);
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + arg);
    const auto it = e->components.find("TransformConstraint");
    if (it == e->components.end()) return CommandResult::fail("the entity has no TransformConstraint");
    const schema::Type* type = schema::find_type("TransformConstraint");
    if (type == nullptr) return CommandResult::fail("TransformConstraint is not registered");
    an::TransformConstraint c;
    std::vector<schema::Issue> issues;
    if (!schema::from_json(*type, it->second, &c, issues, scene::scene_ref_codec())) return CommandResult::fail("the TransformConstraint does not read: " + (issues.empty() ? std::string() : issues.front().message));
    an::Bone sources[4];
    const an::Bone* present[4] = {nullptr, nullptr, nullptr, nullptr};
    std::uint32_t found = 0;
    const std::size_t n = std::min<std::size_t>(c.sources.size(), 4);
    for (std::size_t i = 0; i < n; ++i) {
        const scene::LocalId sid = local_of(c.sources[i].entity.id);
        if (!sid.valid() || doc.find(sid) == nullptr) continue;
        sources[i] = an::bone_of(prefab_world_matrix(s, doc, sid));
        present[i] = &sources[i];
        ++found;
    }
    an::Bone up;
    const scene::LocalId uid = local_of(c.up_object.id);
    const bool has_up = uid.valid() && doc.find(uid) != nullptr;
    if (has_up) up = an::bone_of(prefab_world_matrix(s, doc, uid));
    if (activate && found == 0) return CommandResult::fail("the constraint has no source in the scene");
    const an::ConstraintInputs in{an::bone_of(prefab_world_matrix(s, doc, id)), std::span<const an::Bone* const>(present, n), has_up ? &up : nullptr};
    const an::TransformConstraint out = activate ? an::constraint_activated(c, in) : an::constraint_zeroed(c);
    Value v = schema::to_json(*type, &out, scene::scene_ref_codec());
    const scene::Result r = s.apply(scene::cmd_set_component(id, "TransformConstraint", v));
    if (!r.ok) return CommandResult::fail(r.reason);
    Object o;
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("sources", Value(static_cast<std::int64_t>(found)));
    o.emplace_back("constraint", std::move(v));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult cmd_constraint_activate(Session& s, const CommandArgs& a) { return constraint_edit(s, a, true); }
CommandResult cmd_constraint_zero(Session& s, const CommandArgs& a) { return constraint_edit(s, a, false); }

}  // namespace
}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("anim.undo", "Undo Animation Edit", "Animation", "", "restores an animation document (graph, clip, avatar) before its last edit", kDoc, &cmd_undo, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.redo", "Redo Animation Edit", "Animation", "", "re-applies the last undone edit of an animation document", kDoc, &cmd_redo, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.get", "Animation Clip", "Animation", "", "the clips of a model or a .clip.json: duration, sample_rate, sample_rate_source, frames, kept keys, bytes, events, markers, distance curves, property paths", kClip, &cmd_clip_get, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.clip.add_event", "Add Clip Event", "Animation", "", "adds a typed event to a .clip.json at a time", kClipEvent, &cmd_clip_add_event, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.remove_event", "Remove Clip Event", "Animation", "", "removes an event of a .clip.json by index", kClipIndex, &cmd_clip_remove_event, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.add_marker", "Add Clip Marker", "Animation", "", "adds a named marker to a .clip.json at a time", kClipMarker, &cmd_clip_add_marker, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.set_warp", "Set Clip Warp Window", "Animation", "", "adds or changes a warp window of a .clip.json or a model's take: target, time range, scale range per axis, offset and turn limits, the hand or foot pin", kClipWarp, &cmd_clip_set_warp, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.remove_warp", "Remove Clip Warp Window", "Animation", "", "removes a warp window of a .clip.json or a model's take by index", kClipWarpIndex, &cmd_clip_remove_warp, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.find_contacts", "Find Clip Contacts", "Animation", "", "finds planted feet and held grips of a .clip.json or a model's take and writes them as its markers", kClipFindContacts, &cmd_clip_find_contacts, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.set_contact", "Set Clip Contact", "Animation", "", "adds or changes a contact of a .clip.json or a model's take: limb, time range, what a hand holds", kClipContact, &cmd_clip_set_contact, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.remove_contact", "Remove Clip Contact", "Animation", "", "removes a contact of a .clip.json or a model's take by index", kClipContactIndex, &cmd_clip_remove_contact, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.check", "Check Clip Contacts", "Animation", "", "foot slip, floor distance, the hands' miss and each joint's fastest turn of a clip, beside those of its source", kClipCheck, &cmd_clip_check, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.clip.solve", "Solve Clip Contacts", "Animation", "", "keeps a clip's planted feet and grips still over the whole clip; a moved contact or end point takes the rest along", kClipSolve, &cmd_clip_solve, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.clip.retarget", "Retarget Clip", "Animation", "", "carries a clip over to another body as a .clip.json, its feet planted and its hands on their grips", kClipRetarget, &cmd_clip_retarget, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.pose", "Animation Pose", "Animation", "", "a clip's pose at a time on a rig through the runtime's sampler: model-space bone positions (the timeline preview)", kPose, &cmd_pose, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.lipsync.bake", "Bake Viseme Track", "Animation", "", "writes a viseme clip from a voice line", kLipSync, &cmd_lipsync, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.ik.list", "List IK Solvers", "Animation", "", "the IK solvers, grounders, rotation limits, bone adjustments and twist switches of the scene's characters with their bones, targets and what does not resolve; component.add and property.set edit them", kIkList, &cmd_ik_list, true, true, false, None);
JAGE_EDITOR_COMMAND("anim.ik.bake", "Bake IK to Clip", "Animation", "", "plays a character with its solvers in a world of its own and writes the shown pose as a .clip.json", kIkBake, &cmd_ik_bake, true, true, true, None);
JAGE_EDITOR_COMMAND("anim.avatar.new", "Map Avatar", "Animation", "", "writes an avatar document for a model's rig with the mapper's proposal (locked slots of an existing one stay)", kAvatarNew, &cmd_avatar_new, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.ragdoll.get", "Inspect Ragdoll Profile", "Animation", "", "reads a physical animation profile", kMotorGet, &cmd_motor_get, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.ragdoll.set", "Save Ragdoll Profile", "Animation", "", "writes motor groups and get-up states to a physical animation profile", kMotorSet, &cmd_motor_set, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.avatar.ragdoll", "Build Ragdoll", "Animation", "", "builds jointed bodies, optionally driven by an Animator and motor profile. Standalone bodies have no Animator", kRagdoll, &cmd_ragdoll, true, true, true, None);
JAGE_EDITOR_COMMAND("anim.hands.catalog", "Hand Library Catalog", "Animation", "", "a hand library's takes: groups, frames, loop, events, digit contacts and props, one take with its object path", kHandsCatalog, &cmd_hands_catalog, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.hands.import", "Import Hand Library", "Animation", "", "retargets a hand library's takes onto the character's finger slots as .clip.json documents with events, contact markers and the object path, writes the two finger masks and the licence notice, and lists the notice in project.json build.loose", kHandsImport, &cmd_hands_import, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.avatar.get", "Avatar", "Animation", "", "an avatar's profile, slots with their bones and lock, twist bones with their roll shares, and the rest pose", kAvatar, &cmd_avatar_get, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.avatar.set_slot", "Set Avatar Slot", "Animation", "", "maps a profile slot to a bone by hand and locks it against the mapper", kSlot, &cmd_avatar_set_slot, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.posedb.new", "New Pose Database", "Animation", "", "creates a pose database document (.posedb.json) for motion matching", kPoseDbNew, &cmd_posedb_new, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.posedb.get", "Pose Database", "Animation", "", "inspects a pose database document's avatar, sample rate, tag names and clip entries", kPoseDbPath, &cmd_posedb_get, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.posedb.set_tags", "Name Pose Database Tags", "Animation", "", "names the bits of a .posedb.json's tag masks, as the Animation Rewind window and jage anim-rewind then say them", kPoseDbTags, &cmd_posedb_set_tags, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.posedb.add_clip", "Add Pose Database Clip", "Animation", "", "adds a clip entry with tag mask, loop flag and cost bias to a .posedb.json", kPoseDbAddClip, &cmd_posedb_add_clip, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.posedb.remove_clip", "Remove Pose Database Clip", "Animation", "", "removes a clip entry from a .posedb.json by index", kPoseDbRemoveClip, &cmd_posedb_remove_clip, true, false, true, None);
JAGE_EDITOR_COMMAND("anim.posedb.build", "Build Pose Database", "Animation", "", "builds and validates a pose database, reporting frame count, block count and byte size", kPoseDbPath, &cmd_posedb_build, true, false, false, None);
JAGE_EDITOR_COMMAND("anim.live", "Animators Live", "Animation", "", "while playing: every animator's layers (state, time, transition), motion matching state, parameters, movement modifiers, pose budget and counters", kLive, &cmd_live, false, false, false, None);
JAGE_EDITOR_COMMAND("anim.play", "Play Animator State", "Animation", "", "while playing: Play or CrossFade an animator to a state", kPlay, &cmd_play, false, false, true, None);
JAGE_EDITOR_COMMAND("anim.set", "Set Animator Parameter", "Animation", "", "while playing: sets an animator parameter", kSet, &cmd_set, false, false, true, None);
JAGE_EDITOR_COMMAND("anim.constraint.activate", "Activate Constraint", "Animation", "", "sets a TransformConstraint's offsets so its entity keeps the place it has in the scene: Position's position offset, the rotation offset of Rotation, Aim and LookAt, each source's offsets of Parent", kConstraint, &cmd_constraint_activate, true, true, true, None);
JAGE_EDITOR_COMMAND("anim.constraint.zero", "Zero Constraint", "Animation", "", "sets every offset of a TransformConstraint to zero, its own and its sources'", kConstraint, &cmd_constraint_zero, true, true, true, None);
