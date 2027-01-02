// The editor's command set; each has a `jage edit <name>` CLI twin and a `jage mcp` tool.
#include "jage/editor/validators.hpp"
#include "jage/platform/profile_recording.hpp"
#include "profile_memory.hpp"
#include "profile_timeline.hpp"
#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>

#include "brush_box.hpp"
#include "collider_check.hpp"
#include "asset_file_steps.hpp"
#include "component_source.hpp"
#include "edit_step.hpp"
#include "held_prefabs.hpp"
#include "impostor_switch.hpp"
#include "kept_opening.hpp"
#include "names_elsewhere.hpp"
#include "undo_table.hpp"
#include "jage/assets/packages.hpp"
#include "jage/editor/templates.hpp"
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/commands.hpp"
#include "editor_code.hpp"
#include "jage/editor/asset_create.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/editor/hierarchy_edit.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/editor/tour.hpp"
#include "jage/animation/clip.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/output_commands.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/material_names.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/renderer/texture_draw.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/scene/diff.hpp"
#include "jage/scripting/host.hpp"
#include "jage/schema/schema.hpp"
#include "object_brush.hpp"
#include "scene_tool.hpp"
#include "streamed_world.hpp"
#include "terrain_edit.hpp"
#include "environment_inspector.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/migrate.hpp"

namespace jage::editor {
const schema::Type* graph_material_schema(Session& s, const core::json::Value& material);  // shadergraph_panel.cpp: a graph material's schema type
// a matrix without shear as the Transform JSON that composes it (position, rotation, scale)
core::json::Value transform_json(const scene::Mat4& w) {
    const auto col = [&](int c) { return std::array<double, 3>{static_cast<double>(w.m[c * 4]), static_cast<double>(w.m[c * 4 + 1]), static_cast<double>(w.m[c * 4 + 2])}; };
    std::array<std::array<double, 3>, 3> r{col(0), col(1), col(2)};
    std::array<double, 3> sc{};
    for (int c = 0; c < 3; ++c) { sc[static_cast<std::size_t>(c)] = std::sqrt(r[static_cast<std::size_t>(c)][0] * r[static_cast<std::size_t>(c)][0] + r[static_cast<std::size_t>(c)][1] * r[static_cast<std::size_t>(c)][1] + r[static_cast<std::size_t>(c)][2] * r[static_cast<std::size_t>(c)][2]); }
    const double det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[1][0] * (r[0][1] * r[2][2] - r[0][2] * r[2][1]) + r[2][0] * (r[0][1] * r[1][2] - r[0][2] * r[1][1]);
    if (det < 0) sc[0] = -sc[0];
    for (std::size_t c = 0; c < 3; ++c) for (std::size_t k = 0; k < 3; ++k) r[c][k] = sc[c] != 0 ? r[c][k] / sc[c] : (c == k ? 1.0 : 0.0);
    // r[c] is column c: element (row k, col c) = r[c][k]
    const double tr = r[0][0] + r[1][1] + r[2][2];
    double x, y, z, qw;
    if (tr > 0) { const double t = std::sqrt(tr + 1.0) * 2; qw = 0.25 * t; x = (r[1][2] - r[2][1]) / t; y = (r[2][0] - r[0][2]) / t; z = (r[0][1] - r[1][0]) / t; }
    else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) { const double t = std::sqrt(1.0 + r[0][0] - r[1][1] - r[2][2]) * 2; qw = (r[1][2] - r[2][1]) / t; x = 0.25 * t; y = (r[1][0] + r[0][1]) / t; z = (r[2][0] + r[0][2]) / t; }
    else if (r[1][1] > r[2][2]) { const double t = std::sqrt(1.0 + r[1][1] - r[0][0] - r[2][2]) * 2; qw = (r[2][0] - r[0][2]) / t; x = (r[1][0] + r[0][1]) / t; y = 0.25 * t; z = (r[2][1] + r[1][2]) / t; }
    else { const double t = std::sqrt(1.0 + r[2][2] - r[0][0] - r[1][1]) * 2; qw = (r[0][1] - r[1][0]) / t; x = (r[2][0] + r[0][2]) / t; y = (r[2][1] + r[1][2]) / t; z = 0.25 * t; }
    const auto arr = [](std::initializer_list<double> v) { core::json::Array a; for (const double d : v) a.emplace_back(d); return core::json::Value(std::move(a)); };
    return core::json::Value(core::json::Object{{"position", arr({static_cast<double>(w.m[12]), static_cast<double>(w.m[13]), static_cast<double>(w.m[14])})}, {"rotation", arr({x, y, z, qw})}, {"scale", arr({sc[0], sc[1], sc[2]})}});
}

std::vector<std::string> graph_material_texture_slots(Session& s, const core::json::Value& material);  // shadergraph_panel.cpp
std::vector<std::pair<std::string, bool>> graph_material_keywords(Session& s, const core::json::Value& material);  // shadergraph_panel.cpp
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value id_value(scene::LocalId id) { return Value(id.str()); }
scene::LocalId id_arg(const CommandArgs& a, std::string_view key, Session& s) {
    const std::string v = a.str(key);
    if (v.empty() || v == "primary") return s.primary();
    return scene::LocalId::parse(v);
}
Value entity_json(const scene::Document& d, scene::LocalId id) {
    const scene::Entity* e = d.find(id);
    Object o;
    if (e == nullptr) return Value(std::move(o));
    o.emplace_back("id", id_value(id));
    o.emplace_back("name", Value(e->name));
    o.emplace_back("parent", id_value(e->parent));
    Array comps;
    for (const auto& [type, value] : e->components) comps.emplace_back(type);
    o.emplace_back("components", Value(std::move(comps)));
    Array children;
    for (const scene::LocalId c : e->children) children.emplace_back(c.str());
    o.emplace_back("children", Value(std::move(children)));
    if (e->prefab != nullptr) o.emplace_back("prefab", Value(e->prefab->path));
    return Value(std::move(o));
}
CommandResult from_scene(const scene::Result& r, Session& s, Value extra = Value(Object{})) {
    if (!r.ok) return CommandResult::fail(r.reason);
    Object o = extra.type() == core::json::Type::Object ? extra.as_object() : Object{};
    if (r.created.valid()) o.emplace_back("created", id_value(r.created));
    if (!r.warning.empty()) o.emplace_back("warning", Value(r.warning));
    if (r.running) o.emplace_back("running", Value(s.files_running()));
    o.emplace_back("edits", Value(static_cast<std::int64_t>(s.edit_count())));
    return CommandResult::success(Value(std::move(o)));
}
// The document an edit goes to: the played one while the game runs.
const scene::Document& edited_document(Session& s) {
    const scene::Document* played = s.playing() ? s.play_document() : nullptr;
    return played != nullptr ? *played : *s.active()->doc;
}
// the log records creations with their assigned local and stable ids so a replay reproduces the files
CommandResult with_resolved(CommandResult r, const CommandArgs& a, Session& s, const char* id_key = "id", const char* stable_key = "stable", scene::LocalId first = {}) {
    if (!r.ok) return r;
    const Value* created = r.value.find("created");
    if (created == nullptr) return r;
    Object o = a.params.as_object();
    o.erase(std::remove_if(o.begin(), o.end(), [&](const auto& kv) { return kv.first == id_key || kv.first == stable_key; }), o.end());
    o.emplace_back(id_key, first.valid() ? id_value(first) : *created);  // `first`: from before a re-home, which a replay makes again
    if (const scene::Entity* e = s.active() != nullptr ? edited_document(s).find(scene::LocalId::parse(created->as_string())) : nullptr) { char buf[17]; std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(e->stable)); o.emplace_back(stable_key, Value(std::string(buf))); }
    r.resolved = Value(std::move(o));
    return r;
}
// The id the first entity of an edit was created with, also when a streamed world put it into another chunk since.
scene::LocalId made_id(const scene::Result& r) { return r.resolved.type == scene::CommandType::Batch && !r.resolved.batch.empty() ? r.resolved.batch.front().target : r.resolved.target; }
std::uint64_t stable_arg(const CommandArgs& a) { const std::string s = a.str("stable"); return s.empty() ? 0 : std::strtoull(s.c_str(), nullptr, 16); }

constexpr CommandParam kNewProject[] = {{"folder", "string", "project folder", true}, {"name", "string", "the project's name: letters, digits and underscores, a letter first; without it the folder's name with every other character dropped", false}, {"template", "string", "a listed template id or an explicit template folder (default game)", false}, {"framework", "bool", "enable the game framework and add main, options and pause menus", false}, {"discard", "bool", "drop the open project's unsaved changes without a question; they are kept", false}, {"overwrite", "bool", "also replace files another program changed since; they are kept", false}};
constexpr CommandParam kAssetReport[] = {{"path", "string", "the asset, relative to assets/; the Project window's selection by default"}};
constexpr CommandParam kNewScene[] = {{"name", "string", "document name", true}, {"prefab", "bool", "create a prefab instead of a scene", false}, {"camera_and_light", "bool", "a scene starts with a Camera and a directional Sun light (true, the default); false starts it empty", false}};
constexpr CommandParam kSceneSave[] = {{"name", "string", "document name (the active one when absent)", false}, {"overwrite", "bool", "replace files another program changed since the scene was opened; they are kept", false}};
constexpr CommandParam kEmptyDeadNames[] = {{"dry_run", "bool", "lists the fields and changes nothing", false}};
constexpr CommandParam kSaveAll[] = {{"overwrite", "bool", "replace files another program changed since the scenes were opened; they are kept", false}};
constexpr CommandParam kSceneReload[] = {{"name", "string", "document name (the active one when absent)", false}, {"discard", "bool", "drop the unsaved changes without a question; they are kept", false},
                                         {"also", "array", "further open documents read again with it, all or none; an unsaved move between two of them goes", false}};
constexpr CommandParam kSceneGoes[] = {{"name", "string", "document name (the active one when absent)", false}, {"discard", "bool", "drop its unsaved changes without a question; they are kept", false}, {"overwrite", "bool", "also replace files another program changed since; they are kept", false}};
constexpr CommandParam kProjectOpen[] = {{"folder", "string", "project folder", true}, {"discard", "bool", "drop the open project's unsaved changes without a question; they are kept", false}, {"overwrite", "bool", "also replace files another program changed since; they are kept", false}};
constexpr CommandParam kProjectCloses[] = {{"discard", "bool", "drop the unsaved changes without a question; they are kept", false}, {"overwrite", "bool", "also replace files another program changed since; they are kept", false}};
constexpr CommandParam kRecover[] = {{"choice", "string", "keep brings the work back, still unsaved; restore sets it aside as a kept version; without it the command lists the finds and the kept versions", false}, {"kind", "string", "documents or another kind of work; every kind when absent", false}, {"from", "string", "the id of a kept version: opens a scene, unsaved, and puts kept files back where they were; an object that stands in another document of the streamed world now stays there", false}, {"also", "array", "with from: further kept versions opened together with it, all or none, such as both ends of a move", false}, {"overwrite", "bool", "with restore or from: also replace files another program changed since", false}, {"give_up", "string", "alone: the id of a file step a crash cut short whose journal never reads again; it is not taken back any more, its files and kept copies stay as they are and saves go on", false}};
constexpr CommandParam kSceneName[] = {{"name", "string", "document name (the active one when absent)", false}};
constexpr CommandParam kCreate[] = {{"name", "string", "entity name", true}, {"parent", "string", "parent local id ('primary' for the selection's primary)", false}, {"index", "number", "position among the siblings", false}, {"transform", "bool", "add an identity Transform component (default: false; entity.create makes a bare entity unless true, or use object.create)", false}, {"id", "string", "the local id to use (a replay passes the logged one)", false}, {"stable", "string", "the stable id to use, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kEntity[] = {{"id", "string", "local id ('primary' for the selection's primary)", false}};
constexpr CommandParam kGroup[] = {{"ids", "array", "local ids (default: the selection)", false}, {"name", "string", "the new parent's name (Group)", false},
                                   {"position", "array", "[x, y, z] in the shared parent's frame (default: the middle of what they draw)", false},
                                   {"id", "string", "one local id instead of ids", false}, {"group", "string", "the new parent's local id (a replay passes the logged one)", false},
                                   {"stable", "string", "the new parent's stable id, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kToScene[] = {{"ids", "array", "local ids in the scene they leave", true}, {"from", "string", "the open scene they leave", true},
                                     {"to", "string", "the open scene they enter (default: the active one)", false}, {"parent", "string", "the new parent's local id there ('' for roots)", false},
                                     {"before", "string", "the sibling they go in front of (default: after all siblings)", false},
                                     {"entities", "array", "the subtrees as the first run moved them, one per id (a replay passes the logged ones)", false}};
constexpr CommandParam kEntities[] = {{"id", "string", "local id ('primary' for the selection's primary); without it or ids the whole selection", false}, {"ids", "array", "local ids", false}};
constexpr CommandParam kPaste[] = {{"position", "array", "[x, y, z] in metres in the world: the middle of the copies stands there, the lowest one at y (default: where the originals were)", false}, {"copies", "array", "the copies a first run made, each {parent, entity} with its ids (the log's replay)", false}};
constexpr CommandParam kCopies[] = {{"id", "string", "local id ('primary' for the selection's primary); without it or ids the whole selection", false}, {"ids", "array", "local ids", false}, {"copies", "array", "the copies a first run made, each {parent, entity} with its ids (the log's replay)", false},
                                    {"new_id", "string", "an older log's one copy: its local id", false}, {"new_stable", "string", "an older log's one copy: its stable id", false}, {"children", "array", "an older log's one copy: its subtree", false}};
constexpr CommandParam kRename[] = {{"id", "string", "local id", false}, {"name", "string", "new name", true}};
constexpr CommandParam kReparent[] = {{"id", "string", "local id", false}, {"parent", "string", "new parent local id ('' for root)", false}, {"index", "number", "position among the siblings", false}, {"keep_local", "bool", "keep the local Transform (the entity moves with its new parent); by default the world position, rotation and scale stay", false}};
constexpr CommandParam kComponent[] = {{"id", "string", "local id", false}, {"ids", "array", "local ids: each gets the component, one undo step", false}, {"type", "string", "component type", true}, {"value", "object", "field values (defaults for the rest)", false},
                                       {"fit", "bool", "a Collider without a value gets the box physics.collider.add fits, each entity its own (default false; true for a choice in the editor)", false}};
constexpr CommandParam kCharacter[] = {{"id", "string", "character root, default selection", false}};
constexpr CommandParam kCharacterVolume[] = {{"id", "string", "entity local id, default selection", false},
                                             {"mode", "string", "Crouch or Climb", false},
                                             {"size", "array", "full extents in metres; Climb: +Z points into the wall, +Y is the way up", false},
                                             {"center", "array", "the box's middle in the entity's space", false},
                                             {"priority", "number", "the higher of overlapping volumes of one mode rules", false},
                                             {"speed", "number", "metres per second inside, 0 keeps the character's own", false},
                                             {"exit_top", "bool", "Climb: the top leads onto the floor behind it", false},
                                             {"exit_bottom", "bool", "Climb: climbing down ends on a floor or below the box", false},
                                             {"exit_sides", "bool", "Climb: moving past a side lets go", false},
                                             {"exit_jump", "bool", "Climb: a jump leaps off", false},
                                             {"exit_drop", "bool", "Climb: a crouch request lets go", false}};
constexpr CommandParam kCameraRig[] = {{"id", "string", "camera entity local id, default selection", false},
                                       {"CameraRig", "object", "rig fields, defaults when omitted", false},
                                       {"FreeCamera", "object", "detached flight pose", false},
                                       {"CameraGroup", "object", "group framing fields", false},
                                       {"CameraDeoccluder", "object", "wall avoidance fields", false},
                                       {"CameraConfiner", "object", "bounds reference", false},
                                       {"CameraBlend", "object", "selection blend fields", false},
                                       {"CameraState", "object", "state and clear-shot fields", false},
                                       {"CameraImpulse", "object", "impact receiver fields", false}};
constexpr CommandParam kRemoveComponent[] = {{"id", "string", "local id", false}, {"ids", "array", "local ids: each loses the component, one undo step", false}, {"type", "string", "component type", true}};
constexpr CommandParam kProperty[] = {{"id", "string", "local id", false}, {"ids", "array", "local ids: each gets the value, one undo step", false}, {"type", "string", "component type", true}, {"field", "string", "dotted path, list[key] or list[key.member]", true}, {"value", "any", "the value or null to remove a keyed entry; an asset by its id or its path below assets/", false}, {"values", "array", "one value per id instead of value", false}, {"merge", "bool", "merge with the previous edit of the same field (drag)", false}};
constexpr CommandParam kMaterial[] = {{"path", "string", "material asset path relative to the assets folder (materials/<name>.material.json)", true}};
constexpr CommandParam kAssetSettings[] = {{"path", "string", "asset path relative to the assets folder", true}};
constexpr CommandParam kAssetSettingsSet[] = {{"path", "string", "asset path relative to the assets folder", true}, {"field", "string", "import setting key (a model: generate_lods (true by default, false keeps only the source level), faces (file, match_normals: turns a mesh wound against its normals), normals, normal_weighting, smoothing, smoothing_angle, tangents, scale_factor, unit (file, m, cm, mm, in, ft), axes (file, y_up, z_up), rig, sample_rate (0 follows the source, 1 to 240 fixes samples per second), contacts (off, find: planted feet and held grips become markers of the takes, solve: and the takes keep them still), textures (import, skip), texture_remap (object mapping recorded texture paths or names to assets-relative paths or empty/null to skip), clips (every take at once: an object of takes, each with loop auto/true/false, root_travel in_place/root_motion, loop_pose, cycle_offset, bake_rotation, bake_height, bake_xz, speed, sample_rate (absent uses the model, 0 follows the source, 1 to 240 fixes it), markers, contacts: the take's own answer) or clips.<take> (that take's keys merged into its settings, a null takes one away); a texture: role, srgb, alpha_source, cube_mapping, max_size, compression, platforms, the sampler and mip keys of chapter 10 and the sprite keys of chapter 46)", true}, {"value", "any", "the value", true}};
constexpr CommandParam kAssetScan[] = {{"failed", "bool", "imports the sources whose import failed again too, changed or not", false}};
constexpr CommandParam kAssetShow[] = {{"id", "string", "16-digit hex id of an asset or sub-asset", true}};
constexpr CommandParam kInspectorPickers[] = {{"type", "string", "component type name", true}, {"field", "string", "field path (dotted for nested or buffer elements)", true}, {"query", "string", "case-insensitive filter over label, value and path", false}};
constexpr CommandParam kInspectorSelectRef[] = {{"id", "string", "entity id (default primary)", false}, {"type", "string", "component type name", true}, {"field", "string", "reference field path", true}};
constexpr CommandParam kAssetWhy[] = {{"id", "string", "16-digit hex asset id to trace across the project", true}};
constexpr CommandParam kMaterialSet[] = {{"path", "string", "material asset path relative to the assets folder", false}, {"paths", "array", "multiple material paths to edit together in one undo step", false}, {"field", "string", "dotted property path (_Smoothness, layers.0.m_TileSize), shader, tiling/offset (pair or .x/.y scalar), detail_tiling/detail_offset (pair or .x/.y), keywords.<name>, temporal_response, reactive_scale, lying_snow, rain_wetness (full, film or none) or textures.<slot>", true}, {"value", "any", "the value; a texture slot takes a texture's asset id or path, \"\" empties it", true}, {"merge", "bool", "join the previous step of the same material and field (a drag)", false}};
constexpr CommandParam kMaterialInspect[] = {{"path", "string", "material asset path relative to the assets folder; \"\" stops inspecting", false}, {"paths", "array", "multiple material paths to inspect together in the Inspector", false}};
constexpr CommandParam kMaterialPreview[] = {{"path", "string", "material asset path relative to the assets folder", true}, {"shape", "string", "preview shape: sphere (default), cube or plane", false}, {"yaw", "number", "orbit yaw in radians", false}, {"pitch", "number", "orbit pitch in radians", false}, {"width", "number", "image width in pixels (16 to 512, default 256)", false}, {"height", "number", "image height in pixels (16 to 512, default 256)", false}, {"out", "string", "optional .png file path outside assets/ to write the rendered preview", false}};
constexpr CommandParam kDiffusionNew[] = {{"path", "string", "diffusion profile asset path relative to assets (profiles/<name>.diffusion.json)", true}, {"scatter_color", "array", "scatter colour [r, g, b]", false}, {"scatter_distance", "number", "scatter distance in metres (0 to 0.1)", false}, {"transmission_tint", "array", "transmission tint [r, g, b]", false}, {"thickness_remap", "array", "thickness remap [min, max] in metres", false}};
constexpr CommandParam kDiffusionGet[] = {{"path", "string", "diffusion profile asset path relative to assets (profiles/<name>.diffusion.json)", true}};
constexpr CommandParam kDiffusionSet[] = {{"path", "string", "diffusion profile asset path relative to assets (profiles/<name>.diffusion.json)", true}, {"field", "string", "profile field (scatter_color, scatter_distance, transmission_tint, thickness_remap)", true}, {"value", "any", "the value", true}};
constexpr CommandParam kHlod[] = {{"scene", "string", "scene name (the active one when absent)", false}, {"profile", "string", "platform profile whose hlod_cell_size and hlod_triangle_budget apply", false}, {"wait", "bool", "an open editor runs the bake beside its frames and returns its operation; with wait it runs to its end and returns the report", false}};
constexpr CommandParam kImpostor[] = {{"scene", "string", "scene name (the active one when absent)", false}, {"profile", "string", "platform profile whose impostor_frames and impostor_frame_size apply where a component leaves 0", false}, {"entity", "string", "only the Impostor of this entity", false}, {"out", "string", "inspect: the folder for the atlases (default cache/impostors/<scene>)", false}, {"wait", "bool", "an open editor runs the bake beside its frames and returns its operation; with wait it runs to its end and returns the report", false}};
constexpr CommandParam kImpostorCapture[] = {{"scene", "string", "scene name (the active one when absent)", false}, {"profile", "string", "platform profile whose impostor_frames and impostor_frame_size apply where a component leaves 0", false}, {"entity", "string", "only the Impostor of this entity", false}, {"write", "bool", "write assets/impostors/<bake key>.impcap and list it in the manifest (true, the default); false runs without writing files", false}, {"wait", "bool", "an open editor captures beside its frames and returns the operation; with wait it runs to its end and returns the report", false}};
constexpr CommandParam kSelect[] = {{"ids", "array", "local ids", true}, {"primary", "string", "the primary local id", false}};
constexpr CommandParam kPrefab[] = {{"name", "string", "instance name", true}, {"path", "string", "prefab path relative to the project (prefabs/<name>)", true}, {"parent", "string", "parent local id", false}, {"position", "array", "[x, y, z] in metres in the parent's frame (default: the prefab's own)", false}, {"id", "string", "the local id to use (a replay passes the logged one)", false}, {"stable", "string", "the stable id to use, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kDiff[] = {{"ref", "string", "git ref to compare the scene against (default: the saved file)", false}};
constexpr CommandParam kScript[] = {{"kind", "string", "cpp, cs or graph", true}, {"name", "string", "script name; the first free of NewScript, NewScript2 ... by default", false}, {"folder", "string", "optional subfolder below source/", false}};
constexpr CommandParam kOpen[] = {{"file", "string", "file path, absolute or below the project", false}, {"line", "number", "line", false}, {"column", "number", "column", false},
                                  {"type", "string", "instead of a file: a component of the game's C#, opened at the line that declares it", false},
                                  {"dry_run", "bool", "answers the program and arguments without starting them", false}};
constexpr CommandParam kIde[] = {{"ide", "string", "stores the user's code editor: auto, vscode, cursor, rider, vs, xcode or system; a program of one's own is chosen in the editor's Preferences > External Tools alone", false}};
constexpr CommandParam kUndoLimit[] = {{"megabytes", "number", "what the undo steps of all open documents may keep in memory, 64 to 65536; kept for every project of this user", false}};
constexpr CommandParam kReplay[] = {{"log", "string", "command log file", true}};
constexpr CommandParam kLog[] = {{"file", "string", "command log file: a new one, an empty one or a log session.log wrote, which it appends to; a relative one is under the project ('' stops recording)", true}};
constexpr CommandParam kNone[] = {{"", "", "", false}};

CommandResult memory_show(Session& s, const CommandArgs&) {
    core::MemoryReport m = editor_memory_report(s);
    std::ranges::stable_sort(m.rows, std::ranges::greater{}, &core::MemoryRow::bytes);
    const auto bytes = [](std::uint64_t n) { return Value(static_cast<std::int64_t>(n)); };
    core::json::Array parts;
    for (const core::MemoryRow& r : m.rows)
        if (r.bytes != 0) parts.emplace_back(core::json::Object{{"name", Value(r.name)}, {"subsystem", Value(r.subsystem)}, {"kind", Value(core::memory_kind_name(r.kind))}, {"texture", Value(r.texture)}, {"bytes", bytes(r.bytes)}});
    return CommandResult::success(Value(core::json::Object{{"footprint", bytes(platform::resident_bytes())}, {"peak", bytes(platform::peak_resident_bytes())}, {"heap", bytes(m.heap_in_use)},
                                                           {"device", bytes(m.device_allocated)}, {"parts", Value(std::move(parts))}}));
}
constexpr CommandParam kAnySide[] = {{"any", "bool", "the newest step whoever made it: the window or an attached client (default: the newest step of the side that asks)", false},
    {"files", "string", "for a step whose files cannot simply go back: leave keeps files edited since as they are, replace takes them along and keeps their content for the way back, skip leaves all files of the step (default: refused with the files)", false}};
constexpr CommandParam kPlayPause[] = {{"paused", "bool", "pause (true) or resume (false); toggles when absent", false}};
constexpr CommandParam kProfileRecording[] = {
    {"action","string","status, auto, start, stop, list, open, save, select, compare or fit",true},
    {"enabled","bool","record every Play start",false},{"path","string","input recording",false},
    {"out","string","portable recording destination",false},{"baseline","string","comparison file",false},
    {"view","string","play, frames or memory",false},{"filter","string","step or zone substring",false},
    {"from_ns","number","start in nanoseconds",false},{"to_ns","number","end in nanoseconds",false}};
CommandResult profile_recording(Session& s,const CommandArgs& args) {
    auto& recorder = platform::play_recorder();
    const auto action = args.str("action");
    Object result;
    if (action == "auto") s.record_play_starts = args.flag("enabled",true);
    else if (action == "start") {
        if (!recorder.start(s.project_folder(),false)) return CommandResult::fail("Cannot start profiler recording");
    } else if (action == "stop") {
        if (!recorder.busy()) return CommandResult::fail("No recording is running");
        recorder.finish();
    } else if (action == "list") {
        Array files;
        for (const auto& file : platform::play_recordings(s.project_folder())) files.emplace_back(file);
        result.emplace_back("files",std::move(files));
    } else if (action == "open" || action == "save" || action == "select" || action == "compare" || action == "fit") {
        const auto view = args.str("view","play");
        if (view != "play" && view != "frames" && view != "memory") return CommandResult::fail("Expected play, frames or memory");
        std::string path, error;
        const auto given = args.str("path",s.profiler_view.path);
        if (given.empty()) return CommandResult::fail("Choose a profiler recording");
        if (!caller_path(s,"path",given,Reach::Read,path,error)) return CommandResult::fail(error);
        if (s.background_running("profiler-open")) return CommandResult::fail("A recording operation is running");
        std::string out, baseline;
        if (action == "save") {
            if (args.str("out").empty()) return CommandResult::fail("Choose a destination");
            if (!caller_path(s,"out",args.str("out"),Reach::Write,out,error)) return CommandResult::fail(error);
        }
        if (action == "compare") {
            if (args.str("baseline").empty()) return CommandResult::fail("Choose a baseline");
            if (!caller_path(s,"baseline",args.str("baseline"),Reach::Read,baseline,error)) return CommandResult::fail(error);
        }
        std::uint64_t from = 0, to = 0;
        constexpr std::uint64_t day = 86'400'000'000'000ull;
        if (!args.whole("from_ns",0,0,day,from,error) || !args.whole("to_ns",day,1,day,to,error))
            return CommandResult::fail(error);
        if (from >= to) return CommandResult::fail("Choose an increasing interval");
        const Session::ProfilerView request{path,baseline,view,args.str("filter"),static_cast<std::int64_t>(from),
                                            static_cast<std::int64_t>(to),s.profiler_view.revision+1};
        const auto current = s.profiler_capture;
        const bool reuse = current && current->path == path && action != "open";
        const auto apply = [request](ProfileTimeline& timeline) {
            timeline.view = request.view == "memory" ? 2 : request.view == "frames" ? 1 : 0;
            timeline.comparing = !request.baseline.empty();
            if (request.from || request.to < 86'400'000'000'000LL) timeline.select(request.from,request.to);
            else timeline.fit();
            timeline.filter(request.filter);
        };
        s.profiler_error.clear();
        if (reuse && (action == "select" || action == "fit")) {
            apply(*current);
            s.profiler_view = request;
        } else {
            struct Job {
                std::shared_ptr<ProfileTimeline> timeline;
                std::vector<std::string> paths;
                platform::ProfileComparison comparison;
                std::string error;
            };
            const auto job = std::make_shared<Job>();
            job->timeline = reuse ? current : std::make_shared<ProfileTimeline>();
            const auto project = s.project_folder();
            const auto work = [job,project,request,out,reuse,apply] {
                if (!reuse) {
                    platform::Recording capture;
                    if (!platform::read_recording(request.path,capture,job->error)) return;
                    job->timeline->adopt(std::move(capture),request.path);
                    apply(*job->timeline);
                }
                if (!out.empty()) {
                    if (!platform::save_recording(out,job->timeline->data)) job->error = "Cannot save profiler recording";
                    return;
                }
                job->paths = platform::play_recordings(project);
                if (std::find(job->paths.begin(),job->paths.end(),request.path) == job->paths.end())
                    job->paths.insert(job->paths.begin(),request.path);
                if (!request.baseline.empty()) {
                    platform::Recording other;
                    if (!platform::read_recording(request.baseline,other,job->error)) return;
                    job->comparison = platform::compare_recordings(other,job->timeline->data);
                }
            };
            const auto done = [job,project,request,out](Session& owner) {
                if (owner.project_folder() != project) return;
                owner.profiler_error = job->error;
                if (!job->error.empty()) { owner.log(core::Severity::Error,"profiler",job->error); return; }
                if (!out.empty()) return;
                owner.profiler_capture = job->timeline;
                owner.profiler_files = std::move(job->paths);
                owner.profiler_view = request;
                job->timeline->comparison = std::move(job->comparison);
                job->timeline->comparing = !request.baseline.empty();
            };
            if (!s.start_background("profiler-open","Processing recording",work,done,error)) return CommandResult::fail(error);
        }
    } else if (action != "status") return CommandResult::fail("Unknown profiler action");
    const bool pending = s.background_running("profiler-open");
    result.emplace_back("pending",pending);
    result.emplace_back("error",s.profiler_error);
    if (!pending && s.profiler_capture && s.profiler_error.empty()) {
        const auto& timeline = *s.profiler_capture;
        result.emplace_back("stood_still_ns",timeline.data.stood_still(s.profiler_view.from,s.profiler_view.to));
        result.emplace_back("first_picture_ns",timeline.data.first_picture);
        if (timeline.comparing) {
            result.emplace_back("verdict",timeline.comparison.verdict());
            Array steps;
            for (const auto& row : timeline.comparison.steps)
                steps.emplace_back(Object{{"name",row.name},{"before_ns",row.before},{"after_ns",row.after}});
            result.emplace_back("steps",std::move(steps));
        }
    }
    result.emplace_back("recording",recorder.busy());
    result.emplace_back("auto",s.record_play_starts);
    result.emplace_back("lost",recorder.lost());
    result.emplace_back("path",s.profiler_view.path);
    return CommandResult::success(Value(std::move(result)));
}

constexpr CommandParam kPlayStart[] = {{"compile", "bool", "false: play without compiling the project's C#, for the assemblies script.load adds; true by default", false},
                                       {"wait", "bool", "with a frame loop: answer once play mode started or with the refusal, while the frames go on (play.status names as starting what the first step still waits for); else at once", false}};
constexpr CommandParam kDebugCode[] = {{"enabled", "bool", "true: Play compiles and loads Debug code; false: Release code; toggles when absent", false}};
constexpr CommandParam kPlayScene[] = {{"name", "string", "a scene of the project, or the open streamed world", true}, kPlayStart[0], kPlayStart[1]};
constexpr CommandParam kPlayFrom[] = {kPlayStart[0], kPlayStart[1],
                                      {"position", "array", "[x, y, z] in metres in the world: a point on the ground to start at, looking the view's way (default: the Scene view's camera)", false}};
constexpr CommandParam kSnap[] = {{"enabled", "bool", "snapping on or off", false}, {"move", "number", "metres a move snaps to (0.25)", false}, {"rotate", "number", "degrees a rotation snaps to (15)", false}, {"world", "bool", "moves land on the world grid instead of counting from the drag's start (along the world's axes)", false}, {"surface", "bool", "a drag of the move gizmo's centre sets the selection onto the surface under the pointer (Shift does it for one drag)", false}, {"align", "bool", "on a surface the selection turns along its normal", false}, {"scale", "number", "the step a scale factor snaps to (0.1)", false}, {"pixel", "bool", "2D drags land on whole artwork pixels from the scene's 2D camera", false}, {"cell", "bool", "2D drags land on the chosen tile layer's cell grid", false}, {"neighbour", "bool", "2D drags snap to edges, centres and pivots of nearby sprites with guide lines", false}};
constexpr CommandParam kOverlays[] = {{"enabled", "bool", "overlays on or off", false}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false}, {"kind", "string", "overlay kind: tiles, lights_2d, occluders_2d, camera_2d or colliders_2d", false}, {"on", "bool", "that kind on or off; without it the kind toggles", false}};
constexpr CommandParam kDrawMode[] = {{"mode", "string", "scene view draw mode (shaded, wireframe, shaded-wireframe, unlit, lighting, overdraw, normals, roughness, metallic, ao, motion, lod, mip); omitted queries the current mode", false}};
constexpr CommandParam kPivot[] = {{"mode", "string", "pivot or center", false}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false}};
constexpr CommandParam kSpace[] = {{"mode", "string", "global or local", false}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false}};
constexpr CommandParam kFold[] = {{"type", "string", "component type", true}, {"folded", "bool", "collapsed or open; toggles when absent", false}};
constexpr CommandParam kMenu[] = {{"menu", "string", "File, Edit, Entity, View, Play, Tools, Window or Help, a submenu as File/Open Scene", true}};
constexpr CommandParam kPanel[] = {{"panel", "string", "panel id (hierarchy, viewport, inspector, assets, console, validation, profiler, script, palette, session, library, settings, game, shadergraph, vfxgraph, build, packages, audio, particles, animgraph, animtimeline, avatar)", true}};

Closing closing_of(const CommandArgs& a) { return {a.flag("discard"), a.flag("overwrite")}; }

// The answer of a command that opened a project: `value` of it at once, `opening` too while a window's job still reads it, and for a
// caller that waits once it is open.
CommandResult opened_project(Session& s, const std::function<Object(Session&, const scene::Project&)>& value) {
    const scene::Project* const coming = s.project_opening();
    if (coming == nullptr) return CommandResult::success(Value(value(s, *s.project())));
    Object o = value(s, *coming);
    o.emplace_back("opening", Value(true));
    CommandResult r = CommandResult::success(Value(std::move(o)));
    r.later = [value, folder = std::string(coming->folder())](Session& now, CommandResult& out) {
        const auto here = [&](const scene::Project* p) { return p != nullptr && p->folder() == folder; };
        if (here(now.project_opening())) return false;
        out = here(now.project()) ? CommandResult::success(Value(value(now, *now.project()))) : CommandResult::fail(folder + " did not open: another project was asked for meanwhile, or the Console says why");
        return true;
    };
    return r;
}

// A project whose files are still written answers a caller that waits once nothing of the editor writes there any more.
CommandResult closed_project(Session& s, std::string folder) {
    CommandResult r = CommandResult::success();
    if (s.writes_closed(folder)) r.later = [folder = std::move(folder)](Session& now, CommandResult& out) {
        if (now.writes_closed(folder)) return false;
        out = CommandResult::success();
        return true;
    };
    return r;
}

CommandResult project_open(Session& s, const CommandArgs& a) {
    std::string folder = a.str("folder"), error;
    // an MCP caller names the folder: an empty one would open the server's working folder
    if (const std::string given = folder; (!given.empty() || mcp_call()) && !caller_path(s, "folder", given, Reach::Write, folder, error)) return CommandResult::fail(error);
    const auto answer = [](Session& now, const scene::Project& p) {
        Object o;
        o.emplace_back("name", Value(std::string(p.name())));
        Array docs;
        for (const scene::DocumentEntry& d : p.documents()) docs.emplace_back(d.name);
        o.emplace_back("documents", Value(std::move(docs)));
        // opened without its packages: the reader's sentence, which package.resolve or package.restore answers
        if (!now.package_refusal().empty()) o.emplace_back("packages_left_out", Value(now.package_refusal()));
        return o;
    };
    // asked for again while it opens, the opening goes on
    const scene::Project* const coming = s.project_opening();
    if (coming != nullptr && platform::normalize(coming->folder()) == platform::normalize(folder)) return opened_project(s, answer);
    // the folder has to read before anything is asked about the open project
    bool asks = false;
    if (s.open_project_beside(folder, error, [&](std::string&) { asks = s.saving() || !s.unsaved_in(UnsavedScope::Project, {}).empty() || annotation_drafts(s).keep; return !asks; })) return opened_project(s, answer);
    if (!asks) return CommandResult::fail(error);
    return settled_first(s, "project.open", a, UnsavedScope::Project, {}, closing_of(a), GivesUp::Rest, [folder, answer](Session& to, const Closing& closing) {
        std::string why;
        const auto give_up = [&](std::string& e) { return closing.answer != UnsavedAnswer::Discard || to.discard_unsaved(UnsavedScope::Project, {}, closing, e); };
        return to.open_project_beside(folder, why, give_up) ? opened_project(to, answer) : CommandResult::fail(why);
    });
}
CommandResult project_new(Session& s, const CommandArgs& a) {
    std::string folder = a.str("folder");
    const std::string name = a.str("name");
    std::string from = a.str("template", "game");
    if (folder.empty()) return CommandResult::fail("project.new needs a folder (an empty one would create the project in the current directory)");
    if (s.background_running("project.new")) return CommandResult::fail("a new project is being created: it opens when its files are written, start the next one then");
    std::string error;
    if (const std::string given = folder; !caller_path(s, "folder", given, Reach::Write, folder, error)) return CommandResult::fail(error);
    if (const std::string given = from; given.find_first_of("/\\") != std::string::npos && !caller_path(s, "template", given, Reach::Read, from, error)) return CommandResult::fail(error);
    // everything that can fail comes before the open project gives anything up
    if (const NewProjectCheck check = check_new_project(folder, name, from, a.flag("framework")); !check.ok) return CommandResult::fail(check.error);
    const auto open = [folder, from](Session& to, const Closing& closing) {
        std::string why;
        to.created_from = valid_template_id(from) ? from : std::string();
        const auto give_up = [&](std::string& e) { return closing.answer != UnsavedAnswer::Discard || to.discard_unsaved(UnsavedScope::Project, {}, closing, e); };
        if (!to.open_project_beside(folder, why, give_up)) { to.created_from.clear(); return CommandResult::fail(why); }
        return opened_project(to, [](Session&, const scene::Project& p) { return Object{{"name", Value(std::string(p.name()))}, {"project", Value(std::string(p.folder()))}}; });
    };
    return settled_first(s, "project.new", a, UnsavedScope::Project, {}, closing_of(a), GivesUp::Rest, [folder, name, from, open, a, framework = a.flag("framework")](Session& to, const Closing& closing) {
        struct Made { bool ok = false; std::string why; };
        const auto made = std::make_shared<Made>();
        if (to.saves_beside()) to.start_jobs();  // the scan of the new project's assets takes them, and only a frame may start them
        const auto write = [made, folder, name, from, framework, ends = to.session_ends] {
            made->ok = new_project(folder, name, from, made->why, [ends](std::string_view, std::uint64_t, std::uint64_t) { return !ends->load(std::memory_order_acquire); }, framework);
        };
        return checked_first(to, "project.new", a, "Creating " + std::string(platform::file_name(platform::normalize(folder))), write, [made, open, closing, a](Session& now) {
            if (!made->ok) return CommandResult::fail(made->why);
            // an edit made while the files were written is asked about like the first ones
            if (now.saves_beside() && now.asks_to_close(UnsavedScope::Project, {}, closing)) return settled_first(now, "project.new", a, UnsavedScope::Project, {}, closing_of(a), GivesUp::Rest, open);
            return open(now, closing);
        });
    });
}
CommandResult project_close(Session& s, const CommandArgs& a) {
    // while another project is updated before it opens, the open one is asked about like at any close
    if (const scene::Project* const coming = s.project_opening(); coming != nullptr && !s.has_project()) {
        std::string folder(coming->folder());
        s.close_project();
        return closed_project(s, std::move(folder));
    }
    if (!s.has_project()) return CommandResult::fail("project.close: no project open");
    return settled_first(s, "project.close", a, UnsavedScope::Project, {}, closing_of(a), GivesUp::First, [](Session& to, const Closing&) {
        std::string folder = to.project_folder();
        to.close_project();
        return closed_project(to, std::move(folder));
    });
}
// whether the scene, its prefab instances expanded, and the persistent scenes give the world a camera that renders to the screen
bool has_screen_camera(const scene::Project& project, const scene::Document& d, const std::vector<std::string>& persistent) {
    scene::PrefabCache prefabs;
    const scene::PrefabLoader load = scene::project_prefab_loader(project, prefabs);
    ecs::World world;
    std::vector<scene::Issue> issues;
    const auto add = [&](const scene::Document& doc) { scene::Document expanded; (void)scene::expand_prefabs(doc, load, expanded, issues, prefabs); (void)scene::instantiate(expanded, world); };
    add(d);
    for (const std::string& name : persistent) {
        scene::Document other;
        std::string error;
        if (project.load_document(name, other, issues, error)) add(other);
    }
    return renderer::screen_cameras(world) > 0;
}
CommandResult scene_new(Session& s, const CommandArgs& a) {
    if (std::optional<CommandResult> waits = s.after_read("scene.new", a.params); waits.has_value()) return std::move(*waits);
    std::string error;
    if (s.create_scene(a.str("name"), a.flag("prefab"), error, a.get("camera_and_light") == nullptr || a.flag("camera_and_light")) == nullptr) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"save", s.project_save_result()}}));
}
CommandResult scene_open(Session& s, const CommandArgs& a) {
    if (std::optional<CommandResult> waits = s.after_read("scene.open", a.params, a.str("name")); waits.has_value()) return std::move(*waits);
    std::string error;
    if (s.open_scene(a.str("name"), error) == nullptr) return s.open_when_free(a.str("name")) ? CommandResult::success(Value(Object{{"opening", Value(true)}, {"why", Value(error)}})) : CommandResult::fail(error);
    Object o; o.emplace_back("entities", Value(static_cast<std::int64_t>(s.active()->doc->entity_count()))); return CommandResult::success(Value(std::move(o))); }
// A step that may look through files first, `go`: beside the frame in a window. A client hears of its end, and it waits for a step, a save or a close's kept versions.
CommandResult with_its_looks(Session& s, const char* title, const std::function<void(Session&, bool client, const file_steps::Done&)>& go) {
    const auto busy = [](const Session& in) { return !in.files_running().empty() || in.saving() || in.keeping_versions(); };
    if (!s.client_beside())
        return file_steps::answer_of(title, [&](const file_steps::Done& done) {
            if (!s.beside_frame() || !busy(s)) return go(s, false, done);
            s.until([go, done, busy](Session& to, bool closing) {
                if (closing) { done(to, CommandResult::fail("the project was closed")); return true; }
                if (busy(to)) return false;
                go(to, false, done);
                return true;
            });
        });
    struct Beside { bool begun = false, over = false; CommandResult made; };
    const auto run = std::make_shared<Beside>();
    const auto begin = [run, go, busy](Session& to) {
        if (busy(to)) return;
        run->begun = true;
        go(to, true, [run](Session&, const CommandResult& r) { run->over = true; run->made = r; });
    };
    begin(s);
    if (run->over) return run->made;
    CommandResult r = CommandResult::success(Value(Object{{"running", Value(title)}}));
    r.later = [run, begin](Session& to, CommandResult& out) {
        if (!run->begun) begin(to);
        if (run->over) out = run->made;
        return run->over;
    };
    return r;
}
CommandResult scene_reload(Session& s, const CommandArgs& a) {
    const OpenDocument* d = a.str("name").empty() ? s.active() : s.document(a.str("name"));
    if (d == nullptr) return CommandResult::fail("no such open scene");
    std::vector<std::string> names{d->name};
    if (const Value* also = a.get("also"); also != nullptr)
        for (const Value& v : also->as_array()) if (std::find(names.begin(), names.end(), v.as_string()) == names.end()) names.push_back(v.as_string());
    for (const std::string& name : names) {
        const OpenDocument* one = s.document(name);
        if (one == nullptr) return CommandResult::fail("no such open scene: " + name);
        if (s.saving(name)) return CommandResult::fail(name + " is being saved: reload it when that is done");
        if (one->dirty && !a.flag("discard")) return CommandResult::fail(name + " has unsaved changes: scene.save, or discard=true");
    }
    if (!s.saving() && !s.files_running().empty()) return s.saves_beside() ? in_turn(s, "scene.reload", a) : CommandResult::fail(s.files_running() + " still changes its files: reload when it is done");
    return with_its_looks(s, kReloadTitle, [names](Session& to, bool client, const file_steps::Done& done) {
        to.reload_beside(names, [names, done](Session& in, const std::vector<std::string>&, const std::string& error) {
            if (!error.empty()) return done(in, CommandResult::fail(error));
            Array reloaded, unsaved;
            for (const std::string& name : names) { reloaded.emplace_back(name); if (const OpenDocument* const one = in.document(name); one != nullptr && one->dirty) unsaved.emplace_back(name); }
            done(in, CommandResult::success(Value(Object{{"reloaded", Value(std::move(reloaded))}, {"unsaved_moves_in", Value(std::move(unsaved))}})));
        }, client);
    });
}
CommandResult recover_from(Session& s, const CommandArgs& a) {
    const auto o = std::make_shared<KeptOpening>();
    o->ids.push_back(a.str("from"));
    o->overwrite = a.flag("overwrite");
    if (const Value* const also = a.get("also"); also != nullptr)
        for (const Value& v : also->as_array()) if (std::ranges::find(o->ids, v.as_string()) == o->ids.end()) o->ids.push_back(v.as_string());
    constexpr const char* kTitle = "Opening a kept version";
    return with_its_looks(s, kTitle, [o](Session& to, bool client, const file_steps::Done& done) {
        with_looks(to, kTitle, o, client, [o](Session& in, std::string& error) { return in.open_kept(*o, error); }, [o, done](Session& in, bool ok, const std::string& error) {
            const auto list = [](const std::vector<std::string>& names) { Array out; for (const std::string& n : names) out.emplace_back(n); return Value(std::move(out)); };
            done(in, ok ? CommandResult::success(Value(Object{{"opened", list(o->opened)}, {"stand_elsewhere", list(o->stand_elsewhere)}, {"stay", list(o->stay)}})) : CommandResult::fail(error));
        });
    });
}
CommandResult give_up_step(Session& s, const CommandArgs& a) {
    for (const char* other : {"choice", "kind", "from", "also", "overwrite"}) if (a.get(other) != nullptr) return CommandResult::fail(std::string("give_up stands alone, without ") + other);
    const FileTransactionHost host = s.file_host();
    if (host.root == nullptr) return CommandResult::fail("no project is open");
    const auto given = std::make_shared<FileTransaction::GivenUp>();
    return answer_beside(s, a, "Give up a file step", [given, host, id = a.str("give_up")] { *given = FileTransaction::give_up(host, id); return CommandResult::success(); }, [given](Session& to, CommandResult) {
        if (!given->ok) return CommandResult::fail(given->error);
        to.log(core::Severity::Warning, "files", FileTransaction::text(*given));
        Array files;
        for (const std::string& f : given->files) files.emplace_back(f);
        return CommandResult::success(Value(Object{{"given_up", Value(given->id)}, {"what", Value(given->what)}, {"files", Value(std::move(files))}, {"unnamed", Value(static_cast<std::int64_t>(given->unnamed))}}));
    });
}
CommandResult project_recover(Session& s, const CommandArgs& a) {
    if (!a.str("give_up").empty()) return give_up_step(s, a);
    const std::string choice = a.str("choice"), from = a.str("from");
    if (!choice.empty() && choice != "keep" && choice != "restore") return CommandResult::fail("choice is keep or restore");
    if (!from.empty()) return recover_from(s, a);
    if (a.get("also") != nullptr) return CommandResult::fail("also names more kept versions beside from");
    const auto listed = [](const std::vector<FoundWork>& found, const std::vector<KeptEntry>& kept, const std::string& kind, const std::string& chosen) {
        Array left, versions;
        for (const FoundWork& f : found)
            if (kind.empty() || kind == f.kind)
                left.emplace_back(Object{{"kind", Value(f.kind)}, {"what", Value(f.item.what)}, {"edits", Value(static_cast<std::int64_t>(f.item.edits))}, {"saved_wall_ns", Value(f.item.saved_wall_ns)}});
        for (const KeptEntry& k : kept) versions.emplace_back(Object{{"id", Value(k.id)}, {"document", Value(k.document)}, {"what", Value(k.what)}, {"kept_wall_ns", Value(k.kept_wall_ns)}});
        return CommandResult::success(Value(Object{{"found", Value(std::move(left))}, {"kept", Value(std::move(versions))}, {"choice", Value(chosen)}}));
    };
    const auto looked = std::make_shared<UnsavedLook>();
    return answer_beside(s, a, "Look for unsaved work", [looked, look = s.unsaved_look(choice.empty())] { *looked = look(); return CommandResult::success(); },
                         [looked, listed, choice, kind = a.str("kind"), overwrite = a.flag("overwrite")](Session& to, CommandResult) {
        to.add_other_work(looked->found);
        if (choice.empty()) return listed(looked->found, looked->kept, kind, choice);
        const auto r = std::make_shared<Recovery>();
        r->keep = choice == "keep";
        r->kind = kind;
        r->overwrite = overwrite;
        const auto ended = std::make_shared<bool>(false);
        return with_its_looks(to, kRecoveryTitle, [looked, listed, choice, kind, r, ended](Session& in, bool client, const file_steps::Done& done) {
            with_looks(in, kRecoveryTitle, r, client, [looked, r, ended](Session& at, std::string& error) {
                if (!*ended) if (const Session::KeptAnswer answer = at.recover(*r, error); answer != Session::KeptAnswer::Opened) return answer;
                *ended = true;
                const UnsavedLook* const now = r->disk.once<UnsavedLook>("listed", [look = at.unsaved_look(true)](UnsavedLook& out) { out = look(); });
                if (now == nullptr) return Session::KeptAnswer::Look;
                looked->kept = now->kept;
                return Session::KeptAnswer::Opened;
            }, [looked, listed, choice, kind, done](Session& at, bool ok, const std::string& error) { done(at, ok ? listed(looked->found, looked->kept, kind, choice) : CommandResult::fail(error)); });
        });
    });
}
CommandResult scene_save(Session& s, const CommandArgs& a) {
    const OpenDocument* d = a.str("name").empty() ? s.active() : s.document(a.str("name"));
    if (d == nullptr) return CommandResult::fail("no such open scene");
    SaveRequest r{.overwrite = a.flag("overwrite")};
    if (s.in_edited_world(d->name)) r.world = true; else r.scenes = {d->name};
    r.hash_of = d->name;
    return save_command(s, std::move(r), [](Session&, const SaveResult& saved) { return Value(Object{{"hash", Value(std::to_string(saved.hash))}}); });
}
CommandResult scene_save_all(Session& s, const CommandArgs& a) { return save_command(s, {.all = true, .overwrite = a.flag("overwrite")}, [](Session&, const SaveResult&) { return Value(Object{}); }); }
CommandResult scene_close(Session& s, const CommandArgs& a) {
    const std::string name = a.str("name").empty() ? (s.active() != nullptr ? s.active()->name : std::string()) : a.str("name");
    if (s.in_edited_world(name)) return CommandResult::fail(name + " belongs to the open streamed world: world.close closes it");
    return settled_first(s, "scene.close", a, UnsavedScope::Scene, name, closing_of(a), GivesUp::First, [name](Session& to, const Closing&) { to.close_scene(name); return CommandResult::success(); });
}
CommandResult scene_activate(Session& s, const CommandArgs& a) {
    if (std::optional<CommandResult> waits = s.after_read("scene.activate", a.params); waits.has_value()) return std::move(*waits);
    if (s.document(a.str("name")) == nullptr) return CommandResult::fail("not open: " + a.str("name")); s.set_active(a.str("name")); return CommandResult::success(); }
CommandResult scene_list(Session& s, const CommandArgs&) { Object o; Array docs; for (const scene::DocumentEntry& d : s.project()->documents()) { Object e; e.emplace_back("name", Value(d.name)); e.emplace_back("kind", Value(d.kind)); e.emplace_back("open", Value(s.document(d.name) != nullptr)); docs.emplace_back(Value(std::move(e))); } o.emplace_back("documents", Value(std::move(docs))); o.emplace_back("active", Value(s.active() != nullptr ? s.active()->name : std::string())); return CommandResult::success(Value(std::move(o))); }
CommandResult scene_tree(Session& s, const CommandArgs&) { const scene::Document& d = *s.active()->doc; Array ents; for (const scene::LocalId id : d.all()) ents.emplace_back(entity_json(d, id)); Object o; o.emplace_back("name", Value(std::string(d.name()))); o.emplace_back("entities", Value(std::move(ents))); Array roots; for (const scene::LocalId r : d.roots()) roots.emplace_back(r.str()); o.emplace_back("roots", Value(std::move(roots))); o.emplace_back("hash", Value(std::to_string(d.content_hash()))); return CommandResult::success(Value(std::move(o))); }
CommandResult scene_validate(Session& s, const CommandArgs& a) {
    if (s.saves_beside() && !s.files_running().empty()) return in_turn(s, "scene.validate", a);
    const OpenDocument& d = *s.active();
    const scene::DocumentEntry* const e = s.project()->document(d.name);
    std::optional<std::vector<std::string>> persistent;  // of a boot scene, which needs a camera
    if (e != nullptr && e->boot) {
        persistent.emplace();
        for (const scene::DocumentEntry& x : s.project()->documents()) if (x.kind == "scene" && x.persistent && x.name != d.name) persistent->push_back(x.name);
    }
    const auto found = validator_issues(s);
    std::vector<scene::SourcedIssue> checks(found.begin(), found.end());
    const auto doc = std::make_shared<const scene::Document>(d.doc->copy());
    return answer_beside(s, a, "Validate " + d.name, [doc, checks = std::move(checks), name = d.name, persistent, boxes = boxes_of(s, d), root = s.resolved_root()] {
        const schema::ReadScope scope("editor");
        scene::Project own;
        std::vector<scene::Issue> issues;
        std::string error;
        if (!own.open(root, error)) return CommandResult::fail(error);
        doc->validate(issues);
        scene::ProjectChecks(own).validate(*doc, issues);
        for (scene::Issue& i : scene::take_unknown_fields(issues)) issues.push_back(std::move(i));
        Array arr, details;
        const auto add = [&](const scene::Issue& i, const std::string& source, std::string line) {
            arr.emplace_back(std::move(line));
            details.emplace_back(Object{{"file", Value(i.file)}, {"entity", Value(i.entity)},
                {"stable", Value(i.stable ? scene::stable_ref_text(i.stable) : std::string())}, {"component", Value(i.component)},
                {"field", Value(i.field)}, {"expected", Value(i.expected)}, {"message", Value(i.message)}, {"source", Value(source)}});
        };
        for (const scene::Issue& i : issues) add(i, "schema", i.text());
        for (const auto& line : outside_boxes(own, boxes)) add({name, {}, {}, {}, {}, line}, "world", line);
        if (persistent && !has_screen_camera(own, *doc, *persistent)) {
            const auto line = renderer::no_screen_camera_message("boot scene " + name);
            add({name, {}, "Camera", {}, {}, line}, "camera", line);
        }
        for (const auto& item : checks) add(item.issue, item.source, item.source + " - " + item.issue.text());
        return CommandResult::success(Value(Object{{"issues", Value(std::move(arr))}, {"details", Value(std::move(details))}}));
    });
}
CommandResult scene_differences(Session& s, const OpenDocument& d, const scene::Document& other) {
    const std::vector<scene::Change> changes = scene::diff(other, *d.doc);
    Object o;
    TerrainSubject at;
    std::string no_terrain;
    Value terrain = terrain_subject(s, at, no_terrain) ? terrain_changes(*at.world) : Value(Array{});
    std::string text = scene::format_diff(changes);
    std::size_t terrain_count = 0;
    for (const Value& chunk : terrain.as_array())
        for (const Value& layer : chunk.find("layers")->as_array()) {
            text += "terrain " + chunk.find("chunk")->as_string() + ": " + layer.as_string() + " differs from the session save\n";
            ++terrain_count;
        }
    o.emplace_back("text", Value(std::move(text)));
    o.emplace_back("count", Value(static_cast<std::int64_t>(changes.size() + terrain_count)));
    o.emplace_back("terrain", std::move(terrain));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult scene_diff(Session& s, const CommandArgs& a) {
    struct Other { scene::Document doc; std::string error; };
    const std::string ref = a.str("ref"), name = s.active()->name;
    std::string rel, error;
    if (!s.project()->scene_relative(name, rel, error)) return CommandResult::fail(error);
    if (ref.empty() && !s.saves_beside() && s.saving(name)) return CommandResult::fail(name + " is being saved: compare it when that is done");
    const auto other = std::make_shared<Other>();
    return looked_first(s, "scene.diff", a, "Read " + name + " to compare it", [other, root = s.resolved_root(), rel, ref] {
        const schema::ReadScope scope("editor");
        std::vector<scene::Issue> issues;
        if (!ref.empty()) (void)scene::load_from_git(root->resolved(), ref, rel, other->doc, other->error);
        else if (!other->doc.load(root, rel, issues)) other->error = "saved scene does not load: " + (scene::first_fault(issues) == nullptr ? rel : scene::first_fault(issues)->text());
    }, [other, name](Session& to) {
        const OpenDocument* const d = to.document(name);
        if (!other->error.empty()) return CommandResult::fail(other->error);
        return d != nullptr ? scene_differences(to, *d, other->doc) : CommandResult::fail(name + " was closed");
    });
}
CommandResult entity_create(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no scene open");
    const scene::LocalId parent = a.str("parent").empty() ? scene::LocalId{} : id_arg(a, "parent", s);
    const std::uint32_t index = a.get("index") != nullptr ? static_cast<std::uint32_t>(a.num("index")) : 0xFFFFFFFFu;
    const bool add_transform = a.flag("transform");
    const scene::LocalId requested_id = a.str("id").empty() ? (add_transform ? s.active()->doc->next_id() : scene::LocalId{}) : scene::LocalId::parse(a.str("id"));
    scene::Command c = scene::cmd_create(a.str("name", "Entity"), parent, index, requested_id);
    c.stable = stable_arg(a);
    scene::Result r;
    if (add_transform) {
        std::vector<scene::Command> steps;
        steps.push_back(std::move(c));
        steps.push_back(scene::cmd_set_component(requested_id, "Transform", Value(Object{
            {"position", Value(Array{Value(0.0), Value(0.0), Value(0.0)})},
            {"rotation", Value(Array{Value(0.0), Value(0.0), Value(0.0), Value(1.0)})},
            {"scale", Value(Array{Value(1.0), Value(1.0), Value(1.0)})},
        })));
        r = s.apply_selecting(scene::cmd_batch(std::move(steps)));
        if (r.ok && !r.created.valid()) r.created = requested_id;
    } else {
        r = s.apply_selecting(c);
    }
    return with_resolved(from_scene(r, s, Value(Object{{"transform", Value(add_transform)}})), a, s, "id", "stable", made_id(r));
}
std::vector<scene::LocalId> selection_roots(Session& s);
std::vector<scene::LocalId> target_ids(const CommandArgs& a, Session& s);
// The delete's answer with the fields it emptied because they named what is gone, and where one may still stand.
CommandResult with_emptied(CommandResult r, const Session& s) {
    const UnreachedNames& left = s.unreached_names();
    if (!r.ok || (s.emptied_names().empty() && left.none())) return r;
    if (r.value.type() != core::json::Type::Object) r.value = Value(Object{});
    Array fields;
    for (const EmptiedName& n : s.emptied_names()) fields.push_back(named_field_json(n.document, n.field));
    if (!fields.empty()) r.value.set("emptied", Value(std::move(fields)));
    put_unreached(r.value, left);
    if (!left.world.empty()) r.value.set("hint", Value(left.hint()));
    return r;
}
std::string play_blocked(const Session& s);
CommandResult scene_empty_dead_names(Session& s, const CommandArgs& a) {
    if (std::string why = play_blocked(s); !why.empty()) return CommandResult::fail(std::move(why));
    return empty_dead_names_command(s, a);
}
std::optional<CommandResult> read_names_of(Session& s, std::string_view command, const std::vector<scene::LocalId>& ids) {
    Array named;
    for (const scene::LocalId id : ids) named.emplace_back(id.str());
    return read_names_first(s, command, Value(Object{{"ids", Value(std::move(named))}}), ids);
}
CommandResult entity_delete(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no scene open");
    const std::vector<scene::LocalId> ids = target_ids(a, s);
    if (ids.empty()) return CommandResult::fail("nothing selected");
    if (std::optional<CommandResult> waits = read_names_of(s, "entity.delete", ids)) return std::move(*waits);
    std::vector<scene::Command> batch;
    for (const scene::LocalId id : ids) batch.push_back(scene::cmd_destroy(id));
    // a spline corridor among them gives its ground back in the same step, or nothing happens
    bool handled = false;
    const std::uint64_t noted = deletes_noted(s);
    const std::size_t mark = s.undo_mark();
    CommandResult with_ground = remove_with_corridors(s, ids, true, batch, handled);
    if (handled) { if (with_ground.ok) { s.select_undoable({}); s.join_undo(mark); } return with_names_elsewhere(s, with_emptied(std::move(with_ground), s), noted); }
    // its undo selects what it brings back
    const scene::Result r = s.apply_selecting(batch.size() == 1 ? batch[0] : scene::cmd_batch(std::move(batch)));
    return with_names_elsewhere(s, with_emptied(from_scene(r, s), s), noted);
}
CommandResult entity_rename(Session& s, const CommandArgs& a) { return from_scene(s.apply(scene::cmd_rename(id_arg(a, "id", s), a.str("name"))), s); }
CommandResult entity_reparent(Session& s, const CommandArgs& a) {
    const scene::LocalId parent = a.str("parent").empty() ? scene::LocalId{} : scene::LocalId::parse(a.str("parent"));
    const scene::LocalId id = id_arg(a, "id", s);
    const scene::Command move = scene::cmd_reparent(id, parent, a.get("index") != nullptr ? static_cast<std::uint32_t>(a.num("index")) : 0xFFFFFFFFu);
    const scene::Document& doc = *s.active()->doc;
    const scene::Entity* e = doc.find(id);
    // the world pose stays: the local Transform recomputed through the new parent, one undo step
    std::map<std::string, Value> room;
    std::vector<scene::Command> steps{move};
    if (e != nullptr) append_part(steps, doc, *e, parent);
    if (a.flag("keep_local") || e == nullptr || !placed_components(s, *e, room).contains("Transform") || (parent.value != 0 && doc.find(parent) == nullptr))
        return from_scene(s.apply(steps.size() == 1 ? move : scene::cmd_batch(std::move(steps))), s);
    const scene::Mat4 world = prefab_world_matrix(s, doc, id);
    const scene::Mat4 local = parent.value == 0 ? world : prefab_world_matrix(s, doc, parent).inverse() * world;
    scene::Command batch;
    batch.type = scene::CommandType::Batch;
    batch.batch = std::move(steps);
    append_transform(batch.batch, *e, transform_json(local));
    return from_scene(s.apply(batch), s);
}
// the selected entities without those under another selected one, in tree order: what a whole-selection edit acts on
std::vector<scene::LocalId> selection_roots(Session& s) {
    std::vector<scene::LocalId> out;
    const OpenDocument* d = s.active();
    if (d == nullptr) return out;
    const std::vector<scene::LocalId>& sel = s.selection();
    const auto selected = [&](scene::LocalId id) { return std::find(sel.begin(), sel.end(), id) != sel.end(); };
    for (const scene::LocalId id : d->doc->all()) {
        if (!selected(id)) continue;
        bool under = false;
        for (const scene::LocalId other : sel) under = under || (other != id && d->doc->is_ancestor(other, id));
        if (!under) out.push_back(id);
    }
    return out;
}
// the ids a command names: `id`, else every selected entity (a whole-selection edit), else none
std::vector<scene::LocalId> target_ids(const CommandArgs& a, Session& s) {
    if (const Value* ids = a.get("ids"); ids != nullptr && ids->type() == core::json::Type::Array) {
        std::vector<scene::LocalId> out;
        for (const Value& v : ids->as_array()) if (v.type() == core::json::Type::String) out.push_back(v.as_string() == "primary" ? s.primary() : scene::LocalId::parse(v.as_string()));
        return out;
    }
    if (a.get("id") != nullptr) return {id_arg(a, "id", s)};
    return selection_roots(s);
}
void remap_struct_refs(const schema::Type& st, Value& obj, const std::unordered_map<std::string, std::string>& id_map);
void remap_field_refs(const schema::Field& f, Value& val, const std::unordered_map<std::string, std::string>& id_map) {
    const bool many = f.count > 1 || f.kind == schema::Kind::Buffer;
    const schema::Kind elem = f.kind == schema::Kind::Buffer ? f.element : f.kind;
    const auto remap_one = [&](Value& v) {
        if (elem == schema::Kind::EntityRef) {
            if (v.type() == core::json::Type::String) {
                if (const auto it = id_map.find(v.as_string()); it != id_map.end()) v = Value(it->second);
            }
        } else if (elem == schema::Kind::Struct) {
            if (const schema::Type* nt = schema::find_type(f.type)) remap_struct_refs(*nt, v, id_map);
        }
    };
    if (!many) { remap_one(val); return; }
    if (val.type() != core::json::Type::Array) return;
    for (Value& item : val.as_array()) remap_one(item);
}
void remap_struct_refs(const schema::Type& st, Value& obj, const std::unordered_map<std::string, std::string>& id_map) {
    if (obj.type() != core::json::Type::Object) return;
    for (const schema::Field& field : st.fields)
        if (Value* fv = obj.find(std::string(field.name))) remap_field_refs(field, *fv, id_map);
}
// Of a component whose script is not compiled nobody knows which text is a reference: each that names one of `ids` counts as one.
void remap_texts(Value& v, const std::unordered_map<std::string, std::string>& ids) {
    if (v.type() == core::json::Type::String) { if (const auto it = ids.find(v.as_string()); it != ids.end()) v = Value(it->second); }
    else if (v.type() == core::json::Type::Array) { for (Value& x : v.as_array()) remap_texts(x, ids); }
    else if (v.type() == core::json::Type::Object) { for (auto& x : v.as_object()) remap_texts(x.second, ids); }
}
// An override's path, one of a child's too, names a component whose script is not compiled.
bool overrides_uncompiled(std::string_view path) {
    const std::size_t field = path.rfind('/');
    if (field == std::string_view::npos) return false;
    const std::size_t type = field == 0 ? std::string_view::npos : path.rfind('/', field - 1), from = type == std::string_view::npos ? 0 : type + 1;
    return schema::find_type(path.substr(from, field - from)) == nullptr;
}
void remap_override_ref(std::string_view key, Value& val, const std::unordered_map<std::string, std::string>& id_map) {
    const std::size_t slash = key.rfind('/');
    if (slash == std::string_view::npos || slash == 0) return;
    const std::size_t prev = key.rfind('/', slash - 1);
    const std::string_view comp = prev == std::string_view::npos ? key.substr(0, slash) : key.substr(prev + 1, slash - prev - 1);
    const schema::Type* st = schema::find_type(comp);
    if (st == nullptr) return;
    std::string_view rest = key.substr(slash + 1);
    const schema::Field* leaf = nullptr;
    while (!rest.empty() && st != nullptr) {
        const std::size_t dot = rest.find('.');
        const std::string_view seg = dot == std::string_view::npos ? rest : rest.substr(0, dot);
        rest = dot == std::string_view::npos ? std::string_view{} : rest.substr(dot + 1);
        if (leaf != nullptr && (leaf->kind == schema::Kind::Buffer || leaf->count > 1)) {
            if (rest.empty()) {
                if (leaf->element == schema::Kind::EntityRef && val.type() == core::json::Type::String) {
                    if (const auto it = id_map.find(val.as_string()); it != id_map.end()) val = Value(it->second);
                } else if (leaf->element == schema::Kind::Struct) {
                    if (const schema::Type* nt = schema::find_type(leaf->type)) remap_struct_refs(*nt, val, id_map);
                }
                return;
            }
            st = leaf->element == schema::Kind::Struct ? schema::find_type(leaf->type) : nullptr;
            leaf = nullptr;
            continue;
        }
        leaf = nullptr;
        for (const schema::Field& f : st->fields) if (f.name == seg) { leaf = &f; break; }
        if (leaf == nullptr) return;
        if (rest.empty()) { remap_field_refs(*leaf, val, id_map); return; }
        if (leaf->kind == schema::Kind::Struct) { st = schema::find_type(leaf->type); leaf = nullptr; }
    }
}
void gather_texts(const Value& v, std::unordered_map<std::string, std::string>& out) {
    if (v.type() == core::json::Type::String) { if (!v.as_string().empty()) out.emplace(v.as_string(), std::string()); }
    else if (v.type() == core::json::Type::Array) { for (const Value& x : v.as_array()) gather_texts(x, out); }
    else if (v.type() == core::json::Type::Object) { for (const auto& x : v.as_object()) gather_texts(x.second, out); }
}
// Assigns fresh unused ids to every entity in `roots` and remaps internal EntityRef fields to those copies; `elsewhere`: they come from another
// scene, whose objects it names, so a reference to what is not among them becomes empty.
void freshen_and_remap_payloads(const scene::Document& d, std::vector<core::json::Value*>& roots, const std::set<std::string>* elsewhere = nullptr) {
    scene::LocalId last;
    for (const scene::LocalId existing : d.all()) last = std::max(last, existing);
    std::unordered_map<std::string, std::string> id_map, loose;
    if (elsewhere != nullptr) {
        for (const core::json::Value* r : roots) gather_texts(*r, id_map);
        for (const std::string& id : *elsewhere) loose.emplace(id, std::string());
    }
    std::function<void(core::json::Value&)> assign = [&](core::json::Value& v) {
        last = d.free_id(last);
        const std::string fresh = last.str();
        if (core::json::Value* idv = v.find("id")) {
            if (idv->type() == core::json::Type::String && !idv->as_string().empty()) id_map[idv->as_string()] = loose[idv->as_string()] = fresh;
            *idv = core::json::Value(fresh);
        }
        if (core::json::Value* st = v.find("stable")) *st = core::json::Value(std::string());
        if (core::json::Value* ch = v.find("children")) for (core::json::Value& c : ch->as_array()) assign(c);
    };
    for (core::json::Value* r : roots) assign(*r);
    if (id_map.empty()) return;
    std::function<void(core::json::Value&)> remap = [&](core::json::Value& v) {
        if (core::json::Value* comps = v.find("components"); comps != nullptr && comps->type() == core::json::Type::Object) {
            for (auto& [type, cval] : comps->as_object())
                if (const schema::Type* st = schema::find_type(type); st != nullptr) { remap_struct_refs(*st, cval, id_map); } else { remap_texts(cval, loose); }
        }
        if (core::json::Value* pref = v.find("prefab"); pref != nullptr && pref->type() == core::json::Type::Object) {
            if (core::json::Value* ov = pref->find("overrides"); ov != nullptr && ov->type() == core::json::Type::Object)
                for (auto& [k, oval] : ov->as_object()) {
                    if (overrides_uncompiled(k)) { remap_texts(oval, loose); } else { remap_override_ref(k, oval, id_map); }
                }
        }
        if (core::json::Value* ch = v.find("children")) for (core::json::Value& c : ch->as_array()) remap(c);
    };
    for (core::json::Value* r : roots) remap(*r);
}
core::json::Value fresh_payload(const scene::Document& d, scene::LocalId id) {
    core::json::Value payload = d.entity_json(id);
    std::vector<core::json::Value*> roots{&payload};
    freshen_and_remap_payloads(d, roots);
    return payload;
}
// Creates the copies {parent, entity} as one undo step that selects them; the log records each with the ids it got, which a replay passes back.
CommandResult create_copies(Session& s, const CommandArgs& a, Array copies) {
    if (const Value* given = a.get("copies"); given != nullptr && given->type() == core::json::Type::Array) copies = given->as_array();
    if (copies.empty()) return CommandResult::fail("nothing to copy");
    std::vector<scene::Command> batch;
    for (const Value& c : copies) {
        const Value* entity = c.find("entity");
        const Value* parent = c.find("parent");
        if (entity == nullptr) return CommandResult::fail("a copy without its entity");
        const Value* name = entity->find("name");
        scene::Command create = scene::cmd_create(name != nullptr && name->type() == core::json::Type::String ? name->as_string() : "Entity", parent != nullptr && parent->type() == core::json::Type::String ? scene::LocalId::parse(parent->as_string()) : scene::LocalId{});
        create.payload = *entity;
        batch.push_back(std::move(create));
    }
    std::vector<LandedEntity> at;
    const scene::Result r = s.apply_selecting(scene::cmd_batch(std::move(batch)), &at);
    CommandResult res = from_scene(r, s);
    if (!res.ok) return res;
    Array made, logged;
    for (std::size_t i = 0; i < at.size() && i < copies.size(); ++i) {
        const OpenDocument* home = s.playing() ? nullptr : s.document(at[i].document);
        const scene::Document& d = home != nullptr ? *home->doc : edited_document(s);
        if (d.find(at[i].id) == nullptr) continue;
        made.emplace_back(at[i].id.str());
        Object one;
        if (const Value* parent = copies[i].find("parent")) one.emplace_back("parent", *parent);
        one.emplace_back("entity", s.entity_as_made(d, at[i].id));
        logged.emplace_back(Value(std::move(one)));
    }
    Object o = a.params.type() == core::json::Type::Object ? a.params.as_object() : Object{};
    o.erase(std::remove_if(o.begin(), o.end(), [](const auto& kv) { return kv.first == "copies"; }), o.end());
    o.emplace_back("copies", Value(std::move(logged)));
    res.resolved = Value(std::move(o));
    res.value.set("copies", Value(std::move(made)));
    return res;
}
// Entity copy and paste keep the copied subtrees in the session.
struct EntityClipboard final : CommandState { Array copies; std::string scene; std::set<std::string> named; };  // named: the objects of that scene the copies name
CommandResult entity_duplicate_one(Session& s, const CommandArgs& a, scene::LocalId id) {
    const scene::Document& d = *s.active()->doc;
    const scene::Entity* e = d.find(id);
    if (e == nullptr) return CommandResult::fail("no such entity");
    core::json::Value payload = fresh_payload(d, id);
    if (core::json::Value* n = payload.find("name")) *n = core::json::Value(e->name + " Copy");
    // a replay passes the ids the first run assigned
    if (!a.str("new_id").empty()) { if (core::json::Value* idv = payload.find("id")) *idv = core::json::Value(a.str("new_id")); }
    if (!a.str("new_stable").empty()) { if (core::json::Value* st = payload.find("stable")) *st = core::json::Value(a.str("new_stable")); }
    if (const core::json::Value* kids = a.get("children")) payload.set("children", *kids);  // the subtree the first run produced
    scene::Command c = scene::cmd_create(e->name + " Copy", e->parent);
    c.payload = payload;
    const scene::Result r = s.apply_selecting(c);
    CommandResult res = with_resolved(from_scene(r, s), a, s, "new_id", "new_stable", made_id(r));
    if (res.ok && r.created.valid()) { core::json::Value full = s.entity_as_made(*s.active()->doc, r.created); if (const core::json::Value* kids = full.find("children")) res.resolved.set("children", *kids); }
    return res;
}
// each side of the session copies and pastes its own (manual 14, "Two sides in one editor")
std::unique_ptr<CommandState>& clipboard(Session& s) { return s.command_state(s.seat() != nullptr ? "entity.clipboard/" + s.seat()->name : "entity.clipboard"); }
// the whole selection (or `id`), each copy beside its original under the same parent, in tree order, the copies selected
CommandResult entity_duplicate(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no scene open");
    if (a.get("copies") != nullptr) return create_copies(s, a, {});
    const std::vector<scene::LocalId> ids = target_ids(a, s);
    if (ids.empty()) return CommandResult::fail("nothing selected");
    if (ids.size() == 1) return entity_duplicate_one(s, a, ids[0]);
    const scene::Document& d = *s.active()->doc;
    Array copies;
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = d.find(id);
        if (e == nullptr) return CommandResult::fail("no such entity " + id.str());
        core::json::Value payload = d.entity_json(id);
        if (core::json::Value* n = payload.find("name")) *n = core::json::Value(e->name + " Copy");
        Object one;
        one.emplace_back("parent", Value(e->parent.valid() ? e->parent.str() : std::string()));
        one.emplace_back("entity", std::move(payload));
        copies.emplace_back(Value(std::move(one)));
    }
    std::vector<core::json::Value*> roots;
    roots.reserve(copies.size());
    for (Value& c : copies) if (Value* ent = c.find("entity")) roots.push_back(ent);
    freshen_and_remap_payloads(d, roots);
    return create_copies(s, a, std::move(copies));
}
bool holds_placed(const scene::Document& d, scene::LocalId id);
CommandResult entity_copy(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no scene open");
    const std::vector<scene::LocalId> ids = target_ids(a, s);
    if (ids.empty()) return CommandResult::fail("nothing selected");
    const scene::Document& d = *s.active()->doc;
    auto clip = std::make_unique<EntityClipboard>();
    std::unordered_map<std::string, std::string> texts;
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = d.find(id);
        if (e == nullptr) return CommandResult::fail("no such entity " + id.str());
        Object one;
        one.emplace_back("parent", Value(e->parent.valid() ? e->parent.str() : std::string()));
        one.emplace_back("entity", d.entity_json(id));
        gather_texts(one.back().second, texts);
        if (e->parent.valid()) {  // where it stands in the world, for a paste without that parent
            one.emplace_back("part", Value(greybox_part_of(d.find(e->parent))));
            one.emplace_back("under", Value(scene::stable_ref_text(d.find(e->parent)->stable)));
            const std::map<std::string, Value> shown = e->prefab != nullptr ? prefab_effective_root_components(s, *e) : e->components;
            const bool affine = shown.contains("AffineTransform");
            if (!shown.contains("WorldPosition") && (affine || shown.contains("Transform") || holds_placed(d, id))) {
                const scene::Mat4 world = prefab_world_matrix(s, d, id);
                Array numbers;
                for (std::size_t c = 0; affine && c < 4; ++c) for (std::size_t r = 0; r < 3; ++r) numbers.emplace_back(static_cast<double>(world.m[c * 4 + r]));
                one.emplace_back("world", affine ? Value(Object{{"AffineTransform", Value(Object{{"matrix", Value(std::move(numbers))}})}}) : Value(Object{{"Transform", transform_json(world)}}));
            }
        }
        clip->copies.emplace_back(Value(std::move(one)));
    }
    const std::size_t n = clip->copies.size();
    clip->scene = s.active()->name;
    for (const auto& [text, unused] : texts) if (const scene::LocalId id = scene::LocalId::parse(text); id.valid() && d.find(id) != nullptr) clip->named.insert(text);
    clipboard(s) = std::move(clip);
    Object o;
    o.emplace_back("copied", Value(static_cast<std::int64_t>(n)));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult entity_cut(Session& s, const CommandArgs& a) {
    if (s.active() != nullptr) if (std::optional<CommandResult> waits = read_names_of(s, "entity.cut", target_ids(a, s))) return std::move(*waits);
    if (CommandResult copied = entity_copy(s, a); !copied.ok) return copied;
    return entity_delete(s, a);
}
bool read_position(const CommandArgs& a, std::array<double, 3>& at) {
    const Value* p = a.get("position");
    if (p == nullptr || p->type() != core::json::Type::Array || p->as_array().size() != 3) return false;
    for (std::size_t i = 0; i < 3; ++i) { const Value& v = p->as_array()[i]; if (!v.is_number() || !std::isfinite(v.as_double())) return false; at[i] = v.as_double(); }
    return true;
}
constexpr std::array<const char*, 2> kPlaces{"Transform", "AffineTransform"};
// Where a Transform or an AffineTransform places its entity in the parent's frame; false when it cannot be read.
bool place_of(const Value& component, bool affine, std::array<double, 3>& at) {
    at = {};
    if (affine) {
        double m[12];
        if (!scene::read_affine_json(component, m)) return false;
        at = {m[9], m[10], m[11]};
        return true;
    }
    if (const Value* p = component.find("position"); p != nullptr && p->type() == core::json::Type::Array && p->as_array().size() == 3) for (std::size_t i = 0; i < 3; ++i) at[i] = p->as_array()[i].as_double();
    return true;
}
// Its rotation and scale stay.
void set_place(Value& component, bool affine, const std::array<double, 3>& at) {
    Array numbers;
    double m[12];
    if (affine && scene::read_affine_json(component, m)) numbers.assign(m, m + 9);
    for (const double v : at) numbers.emplace_back(v);
    component.set(affine ? "matrix" : "position", Value(std::move(numbers)));
}
// What a copied entity shows: its own components, with its prefab's and its overrides when it is an instance.
std::map<std::string, Value> shown_components(const Session& s, const Value& entity) {
    scene::Entity e;
    if (const Value* own = entity.find("components"); own != nullptr && own->type() == core::json::Type::Object) for (const auto& [type, v] : own->as_object()) e.components[type] = v;
    const Value* prefab = entity.find("prefab");
    const Value* path = prefab != nullptr ? prefab->find("path") : nullptr;
    if (path == nullptr || path->type() != core::json::Type::String) return e.components;
    e.prefab = std::make_unique<scene::PrefabInstance>();
    e.prefab->path = path->as_string();
    if (const Value* over = prefab->find("overrides"); over != nullptr && over->type() == core::json::Type::Object) for (const auto& [at, v] : over->as_object()) e.prefab->overrides.push_back(scene::Override{at, v});
    return prefab_effective_root_components(s, e);
}
// An instance gets the placement it shows as its own, without the overrides that would put it back.
void own_place(const std::map<std::string, Value>& shown, Value& entity) {
    Value* prefab = entity.find("prefab");
    if (prefab == nullptr) return;
    if (entity.find("components") == nullptr) entity.set("components", Value(Object{}));
    for (const char* name : kPlaces) if (const auto it = shown.find(name); it != shown.end()) entity.find("components")->set(name, it->second);
    const Value* over = prefab->find("overrides");
    if (over == nullptr || over->type() != core::json::Type::Object) return;
    Object kept;
    for (const auto& [path, v] : over->as_object()) if (std::none_of(kPlaces.begin(), kPlaces.end(), [&](const char* name) { return path.starts_with(std::string(name) + "/"); })) kept.emplace_back(path, v);
    prefab->set("overrides", Value(std::move(kept)));
}
// Moves the copies together: the middle of their origins over `at`, the lowest origin at its height; the answer is a refusal.
std::string move_copies(Session& s, Array& copies, const std::array<double, 3>& at) {
    const scene::Document& d = edited_document(s);
    struct One { Value* component; bool affine; scene::Mat4 parent; schema::Vec3 at; };
    std::vector<One> all;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (Value& c : copies) {
        Value* entity = c.find("entity");
        if (entity == nullptr) continue;
        const std::map<std::string, Value> shown = shown_components(s, *entity);
        if (shown.contains("WorldPosition")) {
            const Value* name = entity->find("name");
            return "its WorldPosition places " + (name != nullptr && name->type() == core::json::Type::String ? name->as_string() : std::string("a copied entity")) + " on the earth: paste it without position and move it with geo.place";
        }
        own_place(shown, *entity);
        Value* components = entity->find("components");
        if (components == nullptr) continue;
        const Value* under = c.find("parent");
        const scene::LocalId parent = under != nullptr && !under->as_string().empty() ? scene::LocalId::parse(under->as_string()) : scene::LocalId{};
        for (std::size_t k = 0; k < kPlaces.size(); ++k) {
            std::array<double, 3> local{};
            Value* component = components->find(kPlaces[k]);
            if (component == nullptr || !place_of(*component, k == 1, local)) continue;
            One one{component, k == 1, parent.valid() ? prefab_world_matrix(s, d, parent) : scene::Mat4{}, {}};
            one.at = one.parent.transform_point({static_cast<float>(local[0]), static_cast<float>(local[1]), static_cast<float>(local[2])});
            const float w[3] = {one.at.x, one.at.y, one.at.z};
            for (int i = 0; i < 3; ++i) { lo[i] = std::min(lo[i], w[i]); hi[i] = std::max(hi[i], w[i]); }
            all.push_back(one);
        }
    }
    const double by[3] = {at[0] - static_cast<double>(lo[0] + hi[0]) / 2, at[1] - static_cast<double>(lo[1]), at[2] - static_cast<double>(lo[2] + hi[2]) / 2};
    for (const One& o : all) {
        const schema::Vec3 p = o.parent.inverse().transform_point({static_cast<float>(static_cast<double>(o.at.x) + by[0]), static_cast<float>(static_cast<double>(o.at.y) + by[1]), static_cast<float>(static_cast<double>(o.at.z) + by[2])});
        set_place(*o.component, o.affine, {static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)});
    }
    return {};
}
// Something below an entity without a place of its own has one: a new parent's place has to be taken off the entity itself.
bool holds_placed(const scene::Document& d, scene::LocalId id) {
    const scene::Entity& e = *d.find(id);
    if (e.prefab != nullptr) return true;
    return std::any_of(e.children.begin(), e.children.end(), [&](scene::LocalId child) {
        const scene::Entity& c = *d.find(child);
        return std::any_of(kPlaces.begin(), kPlaces.end(), [&](const char* place) { return c.components.contains(place); }) || holds_placed(d, child);
    });
}
bool shape_part(const scene::Entity& e) { return e.components.contains("CsgCombine") || e.components.contains("CsgBrush"); }
// A new parent for the selection at the middle of what it draws, under the nearest parent they share; nothing moves in the world.
CommandResult entity_group(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no scene open");
    const scene::Document& d = edited_document(s);
    const std::vector<scene::LocalId> ids = topmost(d, a.get("ids") != nullptr || a.get("id") != nullptr ? target_ids(a, s) : s.selection());
    if (ids.empty()) return CommandResult::fail("nothing selected");
    for (const scene::LocalId id : ids)
        if (const scene::Entity& e = *d.find(id); e.parent.valid() && shape_part(e) && shape_part(*d.find(e.parent)))
            return CommandResult::fail(e.name + " is a part of the shape " + d.find(e.parent)->name + ", and a group between them would take it out of the shape: group the whole shape");
    scene::LocalId parent = d.find(ids.front())->parent;
    while (parent.valid() && !std::all_of(ids.begin(), ids.end(), [&](scene::LocalId id) { return d.is_ancestor(parent, id); })) parent = d.find(parent)->parent;
    const scene::Mat4 to_parent = parent.valid() ? prefab_world_matrix(s, d, parent).inverse() : scene::Mat4{};
    std::array<double, 3> at{};
    if (a.get("position") != nullptr) {
        if (!read_position(a, at)) return CommandResult::fail("position is [x, y, z] in the shared parent's frame");
    } else {
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        SceneView& view = scene_view(s);
        if (!view.drawn_bounds(view.world_entities(ids), lo, hi))
            for (const scene::LocalId id : ids) {
                const schema::Vec3 p = prefab_world_matrix(s, d, id).transform_point({0, 0, 0});
                const float w[3] = {p.x, p.y, p.z};
                for (int i = 0; i < 3; ++i) { lo[i] = std::min(lo[i], w[i]); hi[i] = std::max(hi[i], w[i]); }
            }
        const schema::Vec3 p = to_parent.transform_point({(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2});
        at = {std::round(static_cast<double>(p.x) * 1000) / 1000 + 0.0, std::round(static_cast<double>(p.y) * 1000) / 1000 + 0.0, std::round(static_cast<double>(p.z) * 1000) / 1000 + 0.0};
    }
    // it takes the place of the first one among the shared parent's children
    scene::LocalId first = ids.front();
    while (d.find(first)->parent != parent) first = d.find(first)->parent;
    const std::vector<scene::LocalId> there = parent.valid() ? d.find(parent)->children : d.roots();
    const auto index = static_cast<std::uint32_t>(std::find(there.begin(), there.end(), first) - there.begin());
    const scene::LocalId id = a.str("group").empty() ? d.next_id() : scene::LocalId::parse(a.str("group"));
    const std::uint64_t stable = a.str("stable").empty() ? scene::random_stable_id() : std::strtoull(a.str("stable").c_str(), nullptr, 16);
    const std::string name = a.str("name", "Group");
    scene::Command made = scene::cmd_create(name, parent, index, id);
    made.stable = stable;
    std::vector<scene::Command> steps{std::move(made), scene::cmd_set_component(id, "Transform", Value(Object{{"position", Value(Array{Value(at[0]), Value(at[1]), Value(at[2])})}}))};
    Array list;
    std::uint32_t place = 0;
    for (const scene::LocalId one : ids) {
        const scene::Entity* e = d.find(one);
        list.emplace_back(one.str());
        steps.push_back(scene::cmd_reparent(one, id, place++));
        std::map<std::string, Value> shown = e->prefab != nullptr ? prefab_effective_root_components(s, *e) : e->components;
        if (std::none_of(kPlaces.begin(), kPlaces.end(), [&](const char* place) { return shown.contains(place); }) && holds_placed(d, one)) shown.emplace(kPlaces[0], transform_json(scene::Mat4{}));
        for (std::size_t k = 0; k < kPlaces.size(); ++k) {
            const auto it = shown.find(kPlaces[k]);
            if (it == shown.end()) continue;
            Value moved = it->second;
            std::array<double, 3> own{};
            if (e->parent != parent) {
                if (k == 1) return CommandResult::fail(e->name + " has an AffineTransform and another parent than the others: group what shares a parent");
                moved = transform_json(to_parent * prefab_world_matrix(s, d, one));
            }
            if (!place_of(moved, k == 1, own)) return CommandResult::fail("the " + std::string(kPlaces[k]) + " of " + e->name + " cannot be read");
            set_place(moved, k == 1, {own[0] - at[0], own[1] - at[1], own[2] - at[2]});
            steps.push_back(scene::cmd_set_component(one, kPlaces[k], std::move(moved)));
        }
    }
    const scene::Result r = s.apply_selecting(scene::cmd_batch(std::move(steps)));
    if (!r.ok) return CommandResult::fail(r.reason);
    s.select({r.created}, r.created);
    if (s.frame_loop && !core::mcp_call()) reveal_for_rename(s, r.created);
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(stable));
    CommandResult out = CommandResult::success(Value(Object{{"created", Value(r.created.str())}, {"name", Value(name)}, {"grouped", Value(static_cast<std::int64_t>(ids.size()))}}));
    out.resolved = Value(Object{{"ids", Value(std::move(list))}, {"name", Value(name)}, {"group", Value(id.str())}, {"stable", Value(std::string(hex))}, {"position", Value(Array{Value(at[0]), Value(at[1]), Value(at[2])})}});
    return out;
}
// the copied entities again with fresh ids, each under the parent it had when it still exists, else at the root
CommandResult entity_paste(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no scene open");
    if (a.get("copies") != nullptr) return create_copies(s, a, {});
    const auto* clip = static_cast<const EntityClipboard*>(clipboard(s).get());  // only entity.copy fills the slot
    if (clip == nullptr || clip->copies.empty()) return CommandResult::fail("nothing copied");
    Array copies = clip->copies;
    const std::string& here = s.active()->name;
    const bool foreign = clip->scene != here && !(s.in_edited_world(clip->scene) && s.in_edited_world(here));  // the same ids are other objects there
    std::vector<core::json::Value*> roots;
    roots.reserve(copies.size());
    for (Value& c : copies) {
        Value* const ent = c.find("entity");
        if (ent != nullptr) roots.push_back(ent);
        Value* const parent = c.find("parent");
        const Value* const under = c.find("under");
        if (parent == nullptr || under == nullptr) continue;
        if (const scene::Entity* there = foreign ? nullptr : edited_document(s).find(scene::LocalId::parse(parent->as_string())); there != nullptr && scene::stable_ref_text(there->stable) == under->as_string()) continue;
        *parent = Value(std::string());
        if (const Value* const part = c.find("part"); part != nullptr && ent != nullptr) fit_part(*ent, part->as_bool(), false);
        const Value* const world = c.find("world");
        if (world == nullptr || ent == nullptr) continue;
        own_place(shown_components(s, *ent), *ent);
        if (ent->find("components") == nullptr) ent->set("components", Value(Object{}));
        for (const auto& [type, place] : world->as_object()) ent->find("components")->set(type, place);
    }
    std::array<double, 3> at{};
    if (a.get("position") != nullptr) {
        if (!read_position(a, at)) return CommandResult::fail("position is [x, y, z] in metres");
        if (std::string refusal = move_copies(s, copies, at); !refusal.empty()) return CommandResult::fail(std::move(refusal));
    }
    freshen_and_remap_payloads(edited_document(s), roots, foreign ? &clip->named : nullptr);
    return create_copies(s, a, std::move(copies));
}
// A move between two scenes: a step in each history, and undoing or redoing one turns the other with it.
struct SceneMovePair {
    struct Half {
        std::string scene;
        std::vector<scene::LocalId> ids;
        std::vector<std::string> texts;  // the objects as they were when this scene last had them
        std::vector<std::uint64_t> stables;  // who they are: a scene opened anew gives their ids to others
        std::map<scene::LocalId, std::uint64_t> parents;  // whom they stood under, by its id then
        scene::Command go, back;
        std::uint64_t step = 0;  // the one in this scene's history
        bool forward = true;     // its redo moves, its undo moves back; false for a step made by a turn back
        bool arrives = false;
    };
    std::array<Half, 2> halves;
    bool turning = false;
};
struct SceneMove final : scene::UndoEffect {
    Session& s;
    std::shared_ptr<SceneMovePair> pair;
    std::size_t own;
    bool forward;
    SceneMove(Session& session, std::shared_ptr<SceneMovePair> both, std::size_t half, bool moves = true) : s(session), pair(std::move(both)), own(half), forward(moves) {}
    bool undo(std::string& error) override { return turn(false, error); }
    bool redo(std::string& error) override { return turn(true, error); }
    bool leads() const noexcept override { return true; }
    bool writes_outside() const noexcept override { return false; }
    std::size_t bytes() const noexcept override {
        const SceneMovePair::Half& h = pair->halves[own];
        std::size_t n = h.scene.size() + h.ids.capacity() * sizeof(scene::LocalId) + h.stables.capacity() * sizeof(std::uint64_t) + h.parents.size() * (sizeof(scene::LocalId) + sizeof(std::uint64_t)) + scene::held_bytes(h.go) + scene::held_bytes(h.back);
        for (const std::string& text : h.texts) n += sizeof text + text.size();
        return n;
    }
    bool spent() const noexcept override { return spent_; }

private:
    bool spent_ = false;
    bool turn(bool redo, std::string& error) {
        spent_ = false;
        if (pair->turning) return true;
        pair->turning = true;
        const bool ok = other(redo == forward, error);
        pair->turning = false;
        if (ok) s.note_moved_between(pair->halves[0].scene, pair->halves[1].scene);
        return ok;
    }
    bool gone(const std::string& scene) const {
        std::string folder, why;
        return s.document(scene) == nullptr && (s.project()->document(scene) == nullptr || (s.project()->scene_path(scene, "", folder, why) && !platform::exists(folder)));
    }
    bool other(bool moved, std::string& error) {
        SceneMovePair::Half& h = pair->halves[1 - own];
        if (gone(h.scene)) {
            if (h.arrives != moved) return true;  // it took its copy along
            spent_ = true;
            error = "the scene " + h.scene + " is not there any more: what moved stays here, and this step is let go";
            return false;
        }
        bool found = false;
        const scene::Result r = s.turn_beside(h.scene, h.step, moved == h.forward, found);
        if (found || s.document(h.scene) == nullptr) { error = r.reason; return r.ok; }
        // that scene was opened anew or went another way since: what it holds decides
        const scene::Document& d = *s.document(h.scene)->doc;
        const bool wanted = h.arrives == moved;
        std::vector<scene::LocalId> at(h.ids.size());
        for (const scene::LocalId id : d.all()) if (const auto it = std::find(h.stables.begin(), h.stables.end(), d.find(id)->stable); it != h.stables.end()) at[static_cast<std::size_t>(it - h.stables.begin())] = id;
        const auto here = static_cast<std::size_t>(std::count_if(at.begin(), at.end(), [](scene::LocalId id) { return id.valid(); }));
        if (here == (wanted ? h.ids.size() : 0)) return true;
        bool same = here == (wanted ? 0 : h.ids.size());
        for (std::size_t i = 0; same && !wanted && i < h.ids.size(); ++i) same = at[i] == h.ids[i] && core::json::write_line(d.entity_json(h.ids[i])) == h.texts[i];
        if (!same) { error = "what moved was changed in " + h.scene + " since: delete it there or move it by hand"; return false; }
        scene::Command change = moved ? h.go : h.back;
        std::map<scene::LocalId, scene::LocalId> fresh;
        if (wanted && !free_ids(d, h, change, fresh, error)) return false;
        // a step of the pair again, so a turn in that scene brings this one along
        const scene::Result put = s.apply_beside(h.scene, change, std::make_shared<SceneMove>(s, pair, 1 - own, moved));
        error = put.reason;
        if (!put.ok) return false;
        h.step = s.document(h.scene)->undo->step_id(false, 0);
        h.forward = moved;
        if (fresh.empty()) return true;
        (moved ? h.go : h.back) = put.resolved;
        (moved ? h.back : h.go) = put.inverse;
        for (std::size_t i = 0; i < h.ids.size(); ++i) {
            if (const auto it = fresh.find(h.ids[i]); it != fresh.end()) h.ids[i] = it->second;
            h.texts[i] = core::json::write_line(d.entity_json(h.ids[i]));
        }
        return true;
    }
    // Objects that come back where others have their ids by now get free ones, all of them, with the references among them.
    static bool free_ids(const scene::Document& d, const SceneMovePair::Half& h, scene::Command& change, std::map<scene::LocalId, scene::LocalId>& fresh, std::string& error) {
        std::vector<scene::Command*> steps;
        if (change.type == scene::CommandType::Batch) for (scene::Command& c : change.batch) steps.push_back(&c); else steps.push_back(&change);
        std::vector<scene::LocalId> ids;
        for (const scene::Command* c : steps) {
            if (c->type != scene::CommandType::CreateEntity) continue;
            const auto parent = h.parents.find(c->parent);
            const scene::Entity* under = d.find(c->parent);
            if (c->parent.valid() && (under == nullptr || (parent != h.parents.end() && under->stable != parent->second))) { error = "what it stood under in " + h.scene + " is not there any more: move it there by hand"; return false; }
            const std::size_t from = ids.size();
            collect_subtree_ids(c->payload, ids);
            if (ids.size() == from) ids.push_back(c->target);
        }
        if (std::none_of(ids.begin(), ids.end(), [&](scene::LocalId id) { return d.find(id) != nullptr || d.unread_object(id, true); })) return true;
        scene::LocalId last;
        for (const scene::LocalId id : d.all()) last = std::max(last, id);
        for (const scene::LocalId id : ids) if (!fresh.contains(id)) fresh[id] = last = d.free_id(std::max(last, id));
        for (scene::Command* c : steps) {
            rewrite_subtree_ids(c->payload, fresh);
            if (const auto it = fresh.find(c->target); it != fresh.end()) c->target = it->second;
        }
        return true;
    }
};
bool names_any(const Value& v, const std::unordered_map<std::string, std::string>& ids) {
    if (v.type() == core::json::Type::String) return ids.contains(v.as_string());
    if (v.type() == core::json::Type::Array) return std::any_of(v.as_array().begin(), v.as_array().end(), [&](const Value& x) { return names_any(x, ids); });
    return v.type() == core::json::Type::Object && std::any_of(v.as_object().begin(), v.as_object().end(), [&](const auto& x) { return names_any(x.second, ids); });
}
// The first entity below `roots`, or outside them, whose fields name an entity of the other part; empty when none does.
std::string crossing_reference(const scene::Document& d, const std::vector<scene::LocalId>& roots) {
    std::unordered_map<std::string, std::string> inside, outside;
    const auto moved = [&](scene::LocalId id) { return std::any_of(roots.begin(), roots.end(), [&](scene::LocalId r) { return r == id || d.is_ancestor(r, id); }); };
    const std::vector<scene::LocalId> all = d.all();
    std::vector<bool> in;
    in.reserve(all.size());
    for (const scene::LocalId id : all) { in.push_back(moved(id)); (in.back() ? inside : outside).emplace(id.str(), "?"); }
    for (std::size_t i = 0; i < all.size(); ++i) {
        const scene::Entity& e = *d.find(all[i]);
        const std::unordered_map<std::string, std::string>& others = in[i] ? outside : inside;
        for (const auto& [type, value] : e.components) {
            const schema::Type* t = schema::find_type(type);
            if (t == nullptr) {  // its script is not compiled: any text of it may be a reference
                if (names_any(value, others)) return e.name + " (" + type + ", which is not compiled)";
                continue;
            }
            Value after = value;
            remap_struct_refs(*t, after, others);
            if (core::json::write_line(after) != core::json::write_line(value)) return e.name + " (" + type + ")";
        }
        if (e.prefab != nullptr)
            for (const scene::Override& o : e.prefab->overrides) {
                if (overrides_uncompiled(o.path) && names_any(o.value, others)) return e.name + " (" + o.path + ", whose script is not compiled)";
                Value after = o.value;
                remap_override_ref(o.path, after, others);
                if (core::json::write_line(after) != core::json::write_line(o.value)) return e.name + " (" + o.path + ")";
            }
    }
    return {};
}
CommandResult entity_to_scene(Session& s, const CommandArgs& a) {
    const std::string from = a.str("from"), to = a.str("to").empty() && s.active() != nullptr ? s.active()->name : a.str("to");
    if (std::string why = scene_move_refusal(s, from, to); !why.empty()) return CommandResult::fail(std::move(why));
    const scene::Document& source = *s.document(from)->doc;
    const scene::Document& target = *s.document(to)->doc;
    std::vector<scene::LocalId> ids;
    if (const Value* list = a.get("ids"); list != nullptr && list->type() == core::json::Type::Array)
        for (const Value& v : list->as_array()) if (v.type() == core::json::Type::String) ids.push_back(scene::LocalId::parse(v.as_string()));
    for (const scene::LocalId id : ids) if (source.find(id) == nullptr) return CommandResult::fail("no entity " + id.str() + " in " + from);
    ids = topmost(source, ids);
    if (ids.empty()) return CommandResult::fail("ids names the entities to move");
    const scene::LocalId parent = a.str("parent").empty() ? scene::LocalId{} : scene::LocalId::parse(a.str("parent"));
    if (parent.valid() && target.find(parent) == nullptr) return CommandResult::fail("no parent " + a.str("parent") + " in " + to);
    if (const std::string held = crossing_reference(source, ids); !held.empty()) return CommandResult::fail(held + " refers from the moved entities to the ones that stay, or back: clear it first");
    const std::vector<scene::LocalId> there = parent.valid() ? target.find(parent)->children : target.roots();
    auto index = static_cast<std::uint32_t>(there.size());
    if (!a.str("before").empty()) {
        const auto at = std::find(there.begin(), there.end(), scene::LocalId::parse(a.str("before")));
        if (at == there.end()) return CommandResult::fail("before names no child of the new parent");
        index = static_cast<std::uint32_t>(at - there.begin());
    }
    const scene::Mat4 to_parent = parent.valid() ? prefab_world_matrix(s, target, parent).inverse() : scene::Mat4{};
    std::vector<Value> payloads;
    std::map<std::size_t, Value> places;  // the local place that keeps an object where it stands in the world
    auto pair = std::make_shared<SceneMovePair>();
    SceneMovePair::Half& leave = pair->halves[0];
    SceneMovePair::Half& arrive = pair->halves[1];
    std::vector<scene::Command> leaving;
    // a root that stays a root under the same origin keeps its place on the Earth as it is written
    const bool same_earth = !parent.valid() && s.same_earth_frame(from, to);
    std::vector<std::size_t> stands;
    for (const scene::LocalId id : ids) {
        const scene::Entity& e = *source.find(id);
        Value payload = source.entity_json(id);
        fit_part(payload, greybox_part_of(source.find(e.parent)), greybox_part_of(target.find(parent)));
        if (same_earth && !e.parent.valid()) stands.push_back(payloads.size());
        if (e.parent.valid() || parent.valid()) {
            const std::map<std::string, Value> shown = e.prefab != nullptr ? prefab_effective_root_components(s, e) : e.components;
            if (shown.contains("AffineTransform")) return CommandResult::fail(e.name + " has an AffineTransform: move it from the top of one scene to the top of the other");
            if (shown.contains("Transform") || holds_placed(source, id)) places[payloads.size()] = transform_json(to_parent * prefab_world_matrix(s, source, id));
        }
        payloads.push_back(std::move(payload));
        leaving.push_back(scene::cmd_destroy(id));
        leave.texts.push_back(core::json::write_line(source.entity_json(id)));
        leave.stables.push_back(e.stable);
        if (e.parent.valid()) leave.parents[e.parent] = source.find(e.parent)->stable;
    }
    std::vector<Value*> roots;
    for (Value& p : payloads) roots.push_back(&p);
    freshen_and_remap_payloads(target, roots);
    // a replay passes the entities as the first run made them
    if (const Value* made = a.get("entities"); made != nullptr && made->type() == core::json::Type::Array && made->as_array().size() == payloads.size()) { payloads = made->as_array(); places.clear(); }
    std::vector<scene::Command> arriving;
    std::vector<scene::LocalId> as_written;
    for (const std::size_t i : stands) if (const Value* id = payloads[i].find("id"); id != nullptr) as_written.push_back(scene::LocalId::parse(id->as_string()));
    for (const Value& p : payloads) {
        const Value* name = p.find("name");
        scene::Command create = scene::cmd_create(name != nullptr ? name->as_string() : "Entity", parent, index++);
        create.payload = p;
        arriving.push_back(std::move(create));
        const auto place = places.find(static_cast<std::size_t>(&p - payloads.data()));
        const Value* id = p.find("id");
        if (place != places.end() && id != nullptr) arriving.push_back(scene::cmd_set_component(scene::LocalId::parse(id->as_string()), "Transform", place->second));
    }
    leave.scene = from;
    leave.ids = ids;
    const std::vector<std::uint64_t> was = ids_below(s, source, ids);
    arrive.scene = to;
    arrive.arrives = true;
    const scene::Result gone = s.apply_beside(from, scene::cmd_batch(std::move(leaving)), std::make_shared<SceneMove>(s, pair, 0));
    if (!gone.ok) return CommandResult::fail(gone.reason);
    leave.go = gone.resolved;
    leave.back = gone.inverse;
    leave.step = s.document(from)->undo->step_id(false, 0);
    s.set_active(to);
    const scene::Result r = s.apply(scene::cmd_batch(std::move(arriving)), false, std::make_shared<SceneMove>(s, pair, 1), as_written);
    if (!r.ok) {
        pair->turning = true;
        bool found = false;
        const scene::Result again = s.turn_beside(from, leave.step, false, found);
        s.document(from)->undo->drop_newest_redo();
        return CommandResult::fail(again.ok ? r.reason : r.reason + "; " + again.reason);
    }
    arrive.go = r.resolved;
    // made again in a scene that lost its step they are the same objects, not new ones
    for (scene::Command& c : arrive.go.batch) if (c.type == scene::CommandType::CreateEntity) c.payload = target.entity_json(c.target);
    arrive.back = r.inverse;
    arrive.step = s.active()->undo->step_id(false, 0);
    s.note_moved_between(from, to);
    std::vector<scene::LocalId> made;
    Array out, entities, left;
    for (const scene::Command& c : r.resolved.batch) if (c.type == scene::CommandType::CreateEntity) { made.push_back(c.target); out.emplace_back(c.target.str()); entities.push_back(target.entity_json(c.target)); }
    arrive.ids = made;
    for (const scene::LocalId id : made) { arrive.texts.push_back(core::json::write_line(target.entity_json(id))); arrive.stables.push_back(target.find(id)->stable); }
    if (parent.valid()) arrive.parents[parent] = target.find(parent)->stable;
    for (const scene::LocalId id : ids) left.emplace_back(id.str());
    const std::vector<std::uint64_t> now = ids_below(s, target, made);
    std::map<std::uint64_t, std::string> renamed;
    for (std::size_t i = 0; i < std::min(was.size(), now.size()); ++i) if (was[i] != now[i]) renamed.emplace(was[i], scene::stable_ref_text(now[i]));
    note_renamed(s, renamed, from, to);
    s.select(made, made.empty() ? scene::LocalId{} : made.front());
    CommandResult res = CommandResult::success(Value(Object{{"scene", Value(to)}, {"ids", Value(std::move(out))}}));
    res.resolved = Value(Object{{"ids", Value(std::move(left))}, {"from", Value(from)}, {"to", Value(to)}, {"parent", Value(a.str("parent"))}, {"before", Value(a.str("before"))}, {"entities", Value(std::move(entities))}});
    return res;
}
CommandResult entity_show(Session& s, const CommandArgs& a) { const scene::LocalId id = id_arg(a, "id", s); const scene::Document& d = *s.inspected_document(); if (d.find(id) == nullptr) return CommandResult::fail("no such entity"); Object o; o.emplace_back("entity", entity_json(d, id)); o.emplace_back("json", d.entity_json(id)); o.emplace_back("assets", entity_asset_names(s.assets(), *d.find(id))); return CommandResult::success(Value(std::move(o))); }
const schema::Field* find_schema_field(const schema::Type& type, std::string_view path, schema::Field& synthetic_out) {
    const schema::Type* st = &type;
    std::string_view rest = path;
    while (!rest.empty() && st != nullptr) {
        const std::size_t dot = rest.find('.');
        const std::string_view seg = dot == std::string_view::npos ? rest : rest.substr(0, dot);
        rest = dot == std::string_view::npos ? std::string_view{} : rest.substr(dot + 1);
        const schema::Field* found = nullptr;
        for (const schema::Field& f : st->fields) if (f.name == seg) { found = &f; break; }
        if (found == nullptr) return nullptr;
        if (rest.empty()) return found;
        if (found->kind == schema::Kind::Buffer || found->count > 1) {
            const std::size_t next_dot = rest.find('.');
            rest = next_dot == std::string_view::npos ? std::string_view{} : rest.substr(next_dot + 1);
            if (rest.empty()) {
                synthetic_out = *found;
                if (found->kind == schema::Kind::Buffer) synthetic_out.kind = found->element;
                synthetic_out.count = 1;
                return &synthetic_out;
            }
            st = found->element == schema::Kind::Struct ? schema::find_type(found->type) : nullptr;
        } else if (found->kind == schema::Kind::Struct) {
            st = schema::find_type(found->type);
        } else {
            return nullptr;
        }
    }
    return nullptr;
}
const Value* json_value_at(const Value& v, std::string_view path) {
    const Value* cur = &v;
    std::string_view rest = path;
    while (!rest.empty() && cur != nullptr) {
        const std::size_t dot = rest.find('.');
        const std::string_view seg = dot == std::string_view::npos ? rest : rest.substr(0, dot);
        rest = dot == std::string_view::npos ? std::string_view{} : rest.substr(dot + 1);
        if (cur->type() == core::json::Type::Object) cur = cur->find(seg);
        else if (cur->type() == core::json::Type::Array) {
            char* end = nullptr;
            const unsigned long idx = std::strtoul(std::string(seg).c_str(), &end, 10);
            cur = end != nullptr && *end == '\0' && idx < cur->as_array().size() ? &cur->as_array()[idx] : nullptr;
        } else return nullptr;
    }
    return cur;
}
CommandResult inspector_pickers(Session& s, const CommandArgs& a) {
    const schema::Type* st = schema::find_type(a.str("type"));
    if (st == nullptr) return CommandResult::fail("unknown component type " + a.str("type"));
    schema::Field synthetic{};
    const schema::Field* field = find_schema_field(*st, a.str("field"), synthetic);
    if (field == nullptr) return CommandResult::fail("unknown field " + a.str("field"));
    FieldRef ref;
    ref.component = a.str("type");
    ref.path = a.str("field");
    ref.field = field;
    bind_pickers(&s);
    const PickerItems got = picker_items(ref);
    const std::string title = picker_title(ref);
    auto lower_s = [](std::string_view x) { std::string r(x); for (char& c : r) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); return r; };
    const std::string needle = lower_s(a.str("query"));
    Array items;
    for (const PickerItem& it : got.items) {
        if (!needle.empty() && lower_s(it.label).find(needle) == std::string::npos && lower_s(it.value).find(needle) == std::string::npos && lower_s(it.detail).find(needle) == std::string::npos) continue;
        items.emplace_back(Value(Object{{"value", Value(it.value)}, {"label", Value(it.label)}, {"detail", Value(it.detail)}, {"kind", Value(it.kind)}, {"thumbnail", Value(it.thumbnail)}}));
    }
    Object o;
    o.emplace_back("title", Value(title));
    o.emplace_back("hint", Value(got.hint));
    o.emplace_back("items", Value(std::move(items)));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult inspector_select_reference(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no scene open");
    const scene::LocalId id = id_arg(a, "id", s);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) return CommandResult::fail("no such entity");
    const std::string type = a.str("type"), path = a.str("field");
    const schema::Type* st = schema::find_type(type);
    if (st == nullptr) return CommandResult::fail("unknown component type " + type);
    schema::Field synthetic{};
    const schema::Field* field = find_schema_field(*st, path, synthetic);
    if (field == nullptr) return CommandResult::fail("unknown field " + path);
    const auto cit = e->components.find(type);
    if (cit == e->components.end()) return CommandResult::fail("entity lacks component " + type);
    const Value* fv = json_value_at(cit->second, path);
    const std::string ref_id = fv != nullptr && fv->type() == core::json::Type::String ? fv->as_string() : std::string();
    if (ref_id.empty()) return CommandResult::fail("field holds no reference");
    if (field->kind == schema::Kind::EntityRef) {
        const scene::LocalId target = scene::LocalId::parse(ref_id);
        if (s.active()->doc->find(target) == nullptr) return CommandResult::fail("referenced entity missing: " + ref_id);
        Array ids; ids.emplace_back(target.str());
        return s.run("selection.set", Value(Object{{"ids", Value(std::move(ids))}, {"primary", Value(target.str())}}));
    }
    if (field->kind == schema::Kind::AssetRef) return s.run("asset.show", Value(Object{{"id", Value(ref_id)}}));
    return CommandResult::fail("field is not an entity or asset reference");
}

// the Project panel opens the folder of the asset (a sub-asset's file) and selects it
CommandResult asset_show(Session& s, const CommandArgs& a) {
    assets::Database* db = s.assets();
    if (db == nullptr) return CommandResult::fail("no project");
    const assets::AssetId id = assets::AssetId::parse(a.str("id"));
    if (!id.valid()) return CommandResult::fail("id: an asset id of 16 hex digits");
    std::shared_ptr<const assets::AssetRecord> r = db->find(id);
    if (r == nullptr) r = db->find_subasset_owner(id);
    if (r == nullptr) return CommandResult::fail("no asset of the project has the id " + id.str());
    s.asset_selection = r->path;
    ++s.asset_reveals;
    s.window_request = "show:assets";
    s.touch("window");
    Object o;
    o.emplace_back("path", Value(r->path));
    return CommandResult::success(Value(std::move(o)));
}
// one command, or a batch of them over several entities: one undo step either way
scene::Result apply_each(Session& s, std::vector<scene::Command> batch, bool merge = false) {
    if (batch.size() == 1) return s.apply(batch[0], merge);
    return s.apply(scene::cmd_batch(std::move(batch)), merge);
}
// `ids` names several entities, `id` one, without either the primary
std::vector<scene::LocalId> field_targets(const CommandArgs& a, Session& s) { return a.get("ids") != nullptr ? target_ids(a, s) : std::vector<scene::LocalId>{id_arg(a, "id", s)}; }
CommandResult component_add(Session& s, const CommandArgs& a) {
    const core::json::Value* v = a.get("value");
    Value given = v != nullptr ? *v : Value();
    if (std::string why; v != nullptr && !take_asset_names(s, a.str("type"), {}, given, why)) return CommandResult::fail(why);
    if (v != nullptr) v = &given;
    std::vector<scene::Command> batch;
    const std::vector<scene::LocalId> targets = field_targets(a, s);
    const scene::Document* const fit = v == nullptr && a.flag("fit") && a.str("type") == "Collider" ? s.inspected_document() : nullptr;
    {
        const assets::KeepModels keep;  // copies of one model are one read
        for (const scene::LocalId id : targets) batch.push_back(scene::cmd_set_component(id, a.str("type"), v != nullptr ? *v : fit != nullptr ? collider_that_fits(s, *fit, id) : Value(Object{})));
    }
    if (batch.empty()) return CommandResult::fail("no entity named");
    CommandResult r = from_scene(apply_each(s, std::move(batch)), s);
    if (r.ok && v != nullptr && a.str("type") == "Collider" && r.value.type() == core::json::Type::Object) {
        // as the document holds it, defaults filled in: the log and the Inspector ask for that one
        const Value* held = nullptr;
        if (const scene::Entity* e = s.active()->doc->find(targets.front()); e != nullptr)
            if (const auto c = e->components.find("Collider"); c != e->components.end()) held = &c->second;
        if (const std::string issue = held != nullptr ? collider_issue(s, *held) : std::string(); !issue.empty()) {
            if (!s.in_edited_chunk(s.active()->name)) log_collider_issues(s, *s.active()->doc, s.active()->name);
            r.value.as_object().emplace_back("collider_issue", Value(issue));
        }
    }
    return r;
}

CommandResult add_character(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (!active || !active->doc) return CommandResult::fail("activate a scene to add a character");
    const auto id = id_arg(a, "id", s);
    const auto* entity = active->doc->find(id);
    if (!entity) return CommandResult::fail("no entity " + id.str());
    std::vector<scene::Command> batch;
    for (const char* type : {"Transform", "CharacterMotor", "CharacterCommand", "ThirdPerson", "ThirdPersonInput",
                             "CapsuleMotion", "StrideWarp", "OrientationWarp", "FootLock", "FootPlacement"}) {
        if (entity->components.contains(type)) continue;
        Object fields;
        if (std::string_view(type) == "FootLock") fields.emplace_back("source", Value("Markers"));
        batch.push_back(scene::cmd_set_component(id, type, Value(std::move(fields))));
    }
    if (batch.empty()) return CommandResult::success();
    return from_scene(apply_each(s, std::move(batch)), s);
}

// Adds the volume or changes the fields given, the others as they are.
CommandResult character_volume(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (!active || !active->doc) return CommandResult::fail("activate a scene to add a character volume");
    const scene::LocalId id = id_arg(a, "id", s);
    const scene::Entity* entity = active->doc->find(id);
    if (!entity) return CommandResult::fail("no entity " + id.str());
    std::vector<scene::Command> batch;
    if (!entity_has(s, *entity, "Transform")) batch.push_back(scene::cmd_set_component(id, "Transform", Value(Object{})));
    const auto found = entity->components.find("CharacterVolume");
    Object fields = found != entity->components.end() ? found->second.as_object() : Object{};
    bool changed = found == entity->components.end();
    const auto settable = std::span(kCharacterVolume).subspan(1);
    for (const CommandParam& p : settable) {
        const Value* value = a.get(p.name);
        if (value == nullptr) continue;
        std::erase_if(fields, [&](const auto& field) { return field.first == p.name; });
        fields.emplace_back(p.name, *value);
        changed = true;
    }
    if (changed) batch.push_back(scene::cmd_set_component(id, "CharacterVolume", Value(std::move(fields))));
    if (batch.empty()) return CommandResult::success();
    return from_scene(apply_each(s, std::move(batch)), s);
}

CommandResult camera_rig(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (!active || !active->doc) return CommandResult::fail("activate a scene to add a camera rig");
    const scene::LocalId id = id_arg(a, "id", s);
    const scene::Entity* entity = active->doc->find(id);
    if (!entity) return CommandResult::fail("no entity " + id.str());
    std::vector<scene::Command> batch;
    for (const char* type : {"Transform", "VirtualCamera"})
        if (!entity_has(s, *entity, type)) batch.push_back(scene::cmd_set_component(id, type, Value(Object{})));
    for (const char* type : {"CameraRig", "FreeCamera", "CameraGroup", "CameraDeoccluder", "CameraConfiner", "CameraBlend", "CameraState", "CameraImpulse"}) {
        const Value* value = a.get(type);
        if (value == nullptr && std::string_view(type) != "CameraRig") continue;
        if (value == nullptr && entity->components.contains(type)) continue;
        if (value != nullptr && value->type() != core::json::Type::Object)
            return CommandResult::fail(std::string(type) + " must be an object of component fields");
        batch.push_back(scene::cmd_set_component(id, type, value ? *value : Value(Object{})));
    }
    if (batch.empty()) return CommandResult::success();
    return from_scene(apply_each(s, std::move(batch)), s);
}
CommandResult component_remove(Session& s, const CommandArgs& a) {
    std::vector<scene::Command> batch;
    const std::vector<scene::LocalId> ids = field_targets(a, s);
    for (const scene::LocalId id : ids) batch.push_back(scene::cmd_remove_component(id, a.str("type")));
    if (batch.empty()) return CommandResult::fail("no entity named");
    if (a.str("type") == "SplineCorridor" || a.str("type") == "Spline") {
        bool handled = false;
        CommandResult with_ground = remove_with_corridors(s, ids, false, batch, handled);
        if (handled) return with_ground;
    }
    return from_scene(apply_each(s, std::move(batch)), s);
}
constexpr CommandParam kEnvironmentField[] = {
    {"field", "string", "Environment field name", true}, {"value", "any", "the field value", true},
    {"merge", "bool", "continue the current environment slider drag", false}};

CommandResult environment_get(Session& s, const CommandArgs&) {
    const OpenDocument* d = s.active();
    if (d == nullptr || !environment_document(*d->doc)) return CommandResult::fail("activate a scene or world to inspect its environment");
    const schema::Type* type = schema::find_type("Environment");
    if (type == nullptr) return CommandResult::fail("Environment is not registered");
    const scene::Document* doc = s.playing() ? s.play_document() : d->doc.get();
    if (!doc) return CommandResult::fail("no play document");
    Value fields = environment_fields(*doc, *type);
    fields.set("effective", effective_environment_json(resolve_effective_environment(s)));
    return CommandResult::success(std::move(fields));
}

struct EnvironmentDrag final : CommandState {
    const scene::Document* document = nullptr;
    std::uint64_t revision = 0;
    std::string field;
};

CommandResult environment_set(Session& s, const CommandArgs& a) {
    OpenDocument* d = s.active();
    if (d == nullptr || !environment_document(*d->doc)) return CommandResult::fail("activate a scene or world to edit its environment");
    const schema::Type* type = schema::find_type("Environment");
    if (type == nullptr) return CommandResult::fail("Environment is not registered");
    const std::string field = a.str("field");
    const auto it = std::find_if(type->fields.begin(), type->fields.end(), [&](const schema::Field& f) { return f.name == field; });
    const Value* value = a.get("value");
    if (it == type->fields.end() || it->read_only || value == nullptr || value->is_null()) return CommandResult::fail("expected a writable Environment field and value");
    if (it->kind == schema::Kind::AssetRef) {
        if (value->type() != core::json::Type::String) return CommandResult::fail("expected a material id");
        const auto& id = value->as_string();
        if (!id.empty() && (id.size() != 16 || id.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos))
            return CommandResult::fail("expected a 16 digit hexadecimal material id");
    }
    const scene::Document* doc = s.playing() ? s.play_document() : d->doc.get();
    if (!doc) return CommandResult::fail("no play document");
    const auto old = doc->singletons().find("Environment");
    if (old != doc->singletons().end() && old->second.type() != core::json::Type::Object) return CommandResult::fail("Environment must be an object");
    renderer::Environment checked;
    std::vector<schema::Issue> issues;
    const auto& codec = scene::scene_ref_codec();
    Value given(Object{{field, *value}});
    (void)schema::stamp_version(*type, given);
    const bool ok = schema::from_json(*type, given, &checked, issues, codec);
    for (const auto& issue : issues) if (issue.error) return CommandResult::fail(field + ": " + issue.message);
    if (!ok) return CommandResult::fail("invalid Environment value for " + field);
    const Value canonical = schema::to_json(*type, &checked, codec);
    const Value* next = canonical.find(field);
    if (next == nullptr) return CommandResult::fail("cannot write Environment field " + field);
    Value fields = old == doc->singletons().end() ? Value(Object{}) : old->second;
    schema::migrate_in_place(*type, fields);
    fields.set(field, *next);
    auto& state = s.command_state("environment.drag");
    if (!state) state = std::make_unique<EnvironmentDrag>();
    auto& drag = static_cast<EnvironmentDrag&>(*state);
    const bool merge = a.flag("merge") && drag.document == doc && drag.revision == d->revision && drag.field == field;
    const auto result = s.apply(scene::cmd_set_singleton("Environment", std::move(fields)), merge);
    if (result.ok) {
        drag.document = doc;
        drag.revision = d->revision;
        drag.field = field;
    }
    return from_scene(result, s);
}

CommandResult set_fields(Session& s, const CommandArgs& a, const core::json::Value* v, const core::json::Value* values) {
    const std::vector<scene::LocalId> ids = field_targets(a, s);
    if (values != nullptr && (values->type() != core::json::Type::Array || values->as_array().size() != ids.size())) return CommandResult::fail("values needs one value per id");
    const std::string type = a.str("type"), field = a.str("field");
    if (ids.size() == 1 && (type != "Collider" || field != "shape")) {
        const Value& one = values != nullptr ? values->as_array()[0] : *v;
        CommandResult pf;
        if (prefab_try_property_set(s, ids[0], type, field, one, a.flag("merge"), pf)) return pf;
    }
    std::vector<scene::Command> batch;
    std::string pf_err;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        FieldValues fields{{field, values != nullptr ? values->as_array()[i] : *v}};
        append_shape_fields(s, *s.inspected_document(), ids[i], type, fields);
        for (const auto& [name, val] : fields) {
            if (!prefab_build_property_set_commands(s, ids[i], type, name, val, batch, pf_err)) batch.push_back(scene::cmd_set_property(ids[i], type, name, val));
            else if (!pf_err.empty()) return CommandResult::fail(pf_err);
        }
    }
    if (batch.empty()) return CommandResult::fail("no entity named");
    return from_scene(apply_each(s, std::move(batch), a.flag("merge")), s);
}
CommandResult property_set(Session& s, const CommandArgs& a) {
    const core::json::Value* v = a.get("value");
    const core::json::Value* values = a.get("values");
    if (v == nullptr && values == nullptr) return CommandResult::fail("value missing");
    Value given = values != nullptr ? *values : *v;
    const auto take = [&](Value& one, std::string& why) { return take_asset_names(s, a.str("type"), a.str("field"), one, why); };
    if (std::string why; values == nullptr) { if (!take(given, why)) return CommandResult::fail(why); }
    else if (given.type() == core::json::Type::Array) { for (Value& one : given.as_array()) if (!take(one, why)) return CommandResult::fail(why); }
    (values != nullptr ? values : v) = &given;
    const auto set = [&] { return set_fields(s, a, v, values); };
    const bool names = given.type() == core::json::Type::String || given.type() == core::json::Type::Array;
    return names && sprite_field(a.str("type"), a.str("field")) ? set_with_sprites(s, given, set) : set();
}
CommandResult component_types(Session&, const CommandArgs&) { Array arr; for (const schema::Type* t : schema::types()) if (t->is_component && !t->internal) arr.emplace_back(std::string(t->name)); Object o; o.emplace_back("types", Value(std::move(arr))); return CommandResult::success(Value(std::move(o))); }
Value type_names(const std::vector<std::uint64_t>& hashes) {
    Array out;
    for (const std::uint64_t h : hashes) {
        const schema::Type* t = schema::find_type(h);
        out.emplace_back(t != nullptr ? std::string(t->name) : std::to_string(h));
    }
    return Value(std::move(out));
}
CommandResult system_list(Session&, const CommandArgs&) {
    Array arr;
    for (const schema::SystemType* st : schema::systems()) {
        if (st->internal) continue;
        Object o;
        o.emplace_back("name", Value(std::string(st->name)));
        o.emplace_back("subsystem", Value(std::string(st->subsystem)));
        o.emplace_back("group", Value(std::string(schema::system_group_name(st->group))));
        o.emplace_back("hz", Value(static_cast<std::int64_t>(st->hz)));
        o.emplace_back("phase", Value(static_cast<std::int64_t>(st->phase)));
        o.emplace_back("order", Value(static_cast<std::int64_t>(st->order)));
        o.emplace_back("reads", type_names(st->reads));
        o.emplace_back("writes", type_names(st->writes));
        o.emplace_back("doc", Value(std::string(st->doc)));
        arr.emplace_back(Value(std::move(o)));
    }
    Object o;
    o.emplace_back("systems", Value(std::move(arr)));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult event_list(Session&, const CommandArgs&) {
    Array arr;
    for (const schema::Type* t : schema::types()) {
        if (!t->is_event || t->internal) continue;
        Array fields;
        for (const schema::Field& f : t->fields) {
            Object fo;
            fo.emplace_back("name", Value(std::string(f.name)));
            fo.emplace_back("kind", Value(std::string(schema::kind_name(f.kind))));
            fields.emplace_back(Value(std::move(fo)));
        }
        Object o;
        o.emplace_back("name", Value(std::string(t->name)));
        o.emplace_back("version", Value(static_cast<std::int64_t>(t->version)));
        o.emplace_back("route", Value(std::string(schema::event_route_name(t->route))));
        o.emplace_back("doc", Value(std::string(t->doc)));
        o.emplace_back("fields", Value(std::move(fields)));
        arr.emplace_back(Value(std::move(o)));
    }
    Object o;
    o.emplace_back("events", Value(std::move(arr)));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult selection_set(Session& s, const CommandArgs& a) { std::vector<scene::LocalId> ids; if (const core::json::Value* arr = a.get("ids")) for (const core::json::Value& v : arr->as_array()) ids.push_back(scene::LocalId::parse(v.as_string())); s.select_undoable(ids, a.str("primary").empty() ? scene::LocalId{} : scene::LocalId::parse(a.str("primary"))); Array out; for (const scene::LocalId id : s.selection()) out.emplace_back(id.str()); Object o; o.emplace_back("selection", Value(std::move(out))); o.emplace_back("primary", id_value(s.primary())); return CommandResult::success(Value(std::move(o))); }
CommandResult selection_clear(Session& s, const CommandArgs&) { s.select_undoable({}); return CommandResult::success(); }
CommandResult selection_all(Session& s, const CommandArgs&) { s.select_undoable(s.active()->doc->all()); return CommandResult::success(); }
CommandResult selection_get(Session& s, const CommandArgs&) { Array out; for (const scene::LocalId id : s.selection()) out.emplace_back(id.str()); Object o; o.emplace_back("selection", Value(std::move(out))); o.emplace_back("primary", id_value(s.primary())); return CommandResult::success(Value(std::move(o))); }
// What an undo or redo does with files edited since its step, for this one call.
struct FilesChoiceScope {
    Session& s;
    FilesChoiceScope(Session& session, const CommandArgs& a, std::string& error) : s(session) {
        const std::string files = a.str("files");
        if (files == "leave") s.files_choice = FilesChoice::Leave; else if (files == "replace") s.files_choice = FilesChoice::Replace; else if (files == "skip") s.files_choice = FilesChoice::Skip; else if (!files.empty()) error = "files is leave, replace or skip";
    }
    ~FilesChoiceScope() { s.files_choice.reset(); }
    FilesChoiceScope(const FilesChoiceScope&) = delete;
    FilesChoiceScope& operator=(const FilesChoiceScope&) = delete;
};
// A stroke of Paint Objects that is in no scene yet is the newest there is: no step, so the command log keeps nothing of it.
CommandResult turned_released(Session& s) {
    CommandResult r = CommandResult::success(Value(Object{{"edits", Value(static_cast<std::int64_t>(s.edit_count()))}}));
    r.no_step = true;
    return r;
}
CommandResult edit_undo(Session& s, const CommandArgs& a) {
    std::string wrong;
    const FilesChoiceScope choice(s, a, wrong);
    if (!wrong.empty()) return CommandResult::fail(wrong);
    if (ObjectBrush* const brush = find_object_brush(s); brush != nullptr && brush->undo_released(a.flag("any"))) return turned_released(s);
    if (std::string refusal; !a.flag("any") && !s.raise_own_step(false, refusal)) return CommandResult::fail(refusal);
    if (std::optional<CommandResult> reads = documents_first(s, "edit.undo", a, s.closed_in_step(false))) return std::move(*reads);
    return turned_first(s, "edit.undo", a, false, [](Session& to, const scene::Result& r) { return from_scene(r, to); });
}
CommandResult edit_redo(Session& s, const CommandArgs& a) {
    std::string wrong;
    const FilesChoiceScope choice(s, a, wrong);
    if (!wrong.empty()) return CommandResult::fail(wrong);
    if (ObjectBrush* const brush = find_object_brush(s); brush != nullptr && brush->redo_released(a.flag("any"))) return turned_released(s);
    if (std::string refusal; !a.flag("any") && !s.raise_own_step(true, refusal)) return CommandResult::fail(refusal);
    if (std::optional<CommandResult> reads = documents_first(s, "edit.redo", a, s.closed_in_step(true))) return std::move(*reads);
    return turned_first(s, "edit.redo", a, true, [](Session& to, const scene::Result& r) { return from_scene(r, to); });
}
CommandResult prefab_instantiate(Session& s, const CommandArgs& a) {
    std::string folded, error;
    if (!platform::fold_relative(a.str("path"), folded, error)) return CommandResult::fail(error);
    if (std::optional<CommandResult> reads = prefabs_first(s, "prefab.instantiate", a, {folded})) return std::move(*reads);
    if (const OpenDocument* active = s.active(); active != nullptr && active->doc->is_prefab() && s.has_project()) {
        if (const scene::DocumentEntry* owner = s.project()->document(active->name)) {
            std::string chain;
            if (prefab_would_cycle(s, owner->path, folded, chain)) return CommandResult::fail("prefab cycle: " + chain);
        }
    }
    const scene::LocalId parent = a.str("parent").empty() ? scene::LocalId{} : id_arg(a, "parent", s);
    scene::Command c = scene::cmd_instantiate_prefab(a.str("name"), a.str("path"), parent);
    c.target = a.str("id").empty() ? scene::LocalId{} : scene::LocalId::parse(a.str("id"));
    c.stable = stable_arg(a);
    std::array<double, 3> at{};
    const bool placed = a.get("position") != nullptr;
    if (placed && !read_position(a, at)) return CommandResult::fail("position is [x, y, z] in metres");
    if (placed) {
        if (s.active() == nullptr) return CommandResult::fail("no active scene");
        if (!c.target.valid()) c.target = edited_document(s).next_id();
        scene::Entity bare;
        bare.prefab = std::make_unique<scene::PrefabInstance>();
        bare.prefab->path = a.str("path");
        std::map<std::string, Value> root = prefab_effective_root_components(s, bare);
        if (root.contains("WorldPosition")) return CommandResult::fail("its WorldPosition places " + a.str("path") + " on the earth: place it without position and move it with geo.place");
        if (!root.contains("Transform") && !root.contains("AffineTransform")) root["Transform"] = Value(Object{});
        std::vector<scene::Command> steps{c};
        for (std::size_t k = 0; k < kPlaces.size(); ++k) {
            const auto it = root.find(kPlaces[k]);
            if (it == root.end()) continue;
            set_place(it->second, k == 1, at);
            steps.push_back(scene::cmd_set_component(c.target, kPlaces[k], std::move(it->second)));
        }
        c = scene::cmd_batch(std::move(steps));
    }
    scene::Result r = s.apply(c);
    const scene::LocalId first = made_id(r);
    if (r.ok) r.created = s.select_created(first.valid() ? first : r.created);
    return with_resolved(from_scene(r, s), a, s, "id", "stable", first);
}
CommandResult played(Session& s) { return CommandResult::success(Value(Object{{"entities", Value(static_cast<std::int64_t>(s.world() != nullptr ? s.world()->entity_count() : 0))}})); }
// the reader drains a pipe at most 2 s after the child ended (manual 04, "Operations")
constexpr int kPlayCompileEndMs = 3000;
constexpr const char* kWaitsForDebugger = "Play waits until the debugger is detached in your code editor";
// Nobody says when the person detaches: the caller hears what Play waits for, and it starts by itself.
CommandResult waits_for_debugger() { return CommandResult::success(Value(Object{{"starting", Value(true)}, {"waits_for", Value(kWaitsForDebugger)}})); }
// the answer of a Play that compiled: play mode started, or the refusal
bool play_answer(Session& s, std::uint64_t id, CommandResult& out) {
    const int outcome = s.play_build_outcome(id);
    if (outcome == 0 && s.play_waits_for_debugger()) { out = waits_for_debugger(); return true; }
    if (outcome == 0) return false;
    out = outcome > 0 ? played(s) : CommandResult::fail(s.play_refusal());
    return true;
}
// Why no Play starts now, empty when one may.
std::string play_blocked(const Session& s) {
    if (s.play_starting()) return s.play_note() + "; play.stop cancels it";
    if (s.playing()) return "already playing";
    if (s.play_waits()) return "Play waits for the scene that opens; play.stop cancels it";
    if (!s.files_running().empty() && !s.saving()) return s.files_refusal(": play when it is done");
    if (s.play_waits_for_debugger()) return std::string(kWaitsForDebugger) + "; play.stop cancels it";
    if (s.play_ready()) return "Play waits for the shaders of the views; play.stop cancels it";
    if (s.play_build() != 0) return "Play waits for the compile of the project's C# (operation " + std::to_string(s.play_build()) + "): operation.cancel ends it";
    return {};
}
// Why the open project cannot play as it stands, empty when it can.
std::string play_lacks(Session& s) {
    std::string error;
    if (s.clearing_cache()) return "the project cache is being cleared: play when it is done";
    return s.project() != nullptr && !assets::project_has_modules(s.project()->folder(), error) ? error : std::string();
}
}  // namespace
bool compile_for_play(Session& s, std::uint64_t& operation, std::string& error) {
    std::string program;
    if (!s.tool_program(program, error)) return false;
    const std::string folder = s.project_folder();
    platform::OperationDesc desc{"Compile " + std::string(platform::file_name(folder)) + "'s C# for Play", platform::ProgramClass::Engine, std::move(program), {"script", "build", folder}, "play"};
    if (s.debug_code) { desc.args.emplace_back("--code"); desc.args.emplace_back("debug"); }
    if (const auto& recorder = platform::play_recorder(); recorder.recording_play()) {
        desc.args.emplace_back("--profile-child");
        desc.args.emplace_back(recorder.token());
    }
    operation = s.operations().start(desc, error);
    if (operation == 0) return false;
    s.begin_play_build(operation);
    s.after_operation(operation, [](Session& session, const platform::OperationState& o) { session.end_play_build(o); });
    s.touch("operations");
    return true;
}
// Play of a project with code compiles it first as an operation; with a frame loop Play starts at the frame after the compile (manual 14)
CommandResult start_play(Session& s, const CommandArgs& a, const std::optional<PlayStart>& from, std::unique_ptr<sim::Replay> replay) {
    if (std::string why = play_blocked(s); !why.empty()) return CommandResult::fail(std::move(why));
    s.cancel_schema_build();
    // the compile of a project that was closed meanwhile may still be ending: its process goes before the next one starts
    if (s.operations().running("play")) {
        for (const platform::OperationState& o : s.operations().list()) {
            platform::OperationState ended;
            if (o.group == "play") (void)s.operations().wait(o.id, kPlayCompileEndMs, ended);
        }
        s.touch("operations");
    }
    s.note_play_pressed();
    s.play_from(from);
    s.play_back(std::move(replay));
    std::string error;
    const auto refused = [&s](const std::string& why) { s.play_not_started(why); return CommandResult::fail(why); };
    if (const std::string why = play_lacks(s); !why.empty()) return refused(why);
    s.say_missing_tools();
    if (!a.flag("compile", true) || !s.play_compiles()) {
        const SceneTools* const tools = find_scene_tools(s);
        const ObjectBrush* const brush = find_object_brush(s);
        const bool client = s.play_opens_beside();  // its answer waits for the first step's world, the frames and other clients do not
        if (s.frame_loop && s.active() != nullptr && (s.in_window() || client || !scene_view(s).shaders_ready() || (tools != nullptr && tools->goes_on()) || (brush != nullptr && brush->goes_on()))) {
            s.hold_play();
            CommandResult r = CommandResult::success(Value(Object{{"starting", Value(true)}}));
            if (a.flag("wait") || (client && !s.in_window())) r.later = [](Session& session, CommandResult& out) {
                if (session.play_waits_for_debugger()) { out = waits_for_debugger(); return true; }
                if (session.play_ready()) return false;
                out = session.playing() ? played(session) : CommandResult::fail(session.play_refusal());
                return true;
            };
            return r;
        }
        if (!s.play(error)) return refused(error);
        return played(s);
    }
    if (s.active() == nullptr) return refused("no active scene");
    std::uint64_t id = 0;
    if (!compile_for_play(s, id, error)) return refused(error);
    if (s.frame_loop) {
        // the frame thread never waits: wait true answers once Play started or was refused, the frames go on meanwhile
        CommandResult r = CommandResult::success(Value(Object{{"building", Value(true)}, {"operation", Value(id)}}));
        if (a.flag("wait")) r.later = [id](Session& session, CommandResult& out) { return play_answer(session, id, out); };
        return r;
    }
    platform::OperationState o;
    (void)s.operations().wait(id, -1, o);
    s.finish_operations();
    CommandResult r;
    if (!play_answer(s, id, r)) return CommandResult::fail("the compile of the project's C# for Play did not end");
    return r;
}
namespace {
CommandResult play_start(Session& s, const CommandArgs& a) {
    if (std::string why = play_blocked(s); !why.empty()) return CommandResult::fail(std::move(why));
    if (std::optional<CommandResult> waits = s.after_read("play.start", a.params); waits.has_value()) return std::move(*waits);
    return start_play(s, a, std::nullopt);
}
CommandResult play_scene(Session& s, const CommandArgs& a) {
    const std::string name = a.str("name");
    if (std::string why = play_blocked(s); !why.empty()) return CommandResult::fail(std::move(why));
    const scene::DocumentEntry* e = s.project()->document(name);
    if (e == nullptr) return CommandResult::fail("no scene " + name + " in the project");
    if (e->kind != "scene" && e->kind != "world") return CommandResult::fail(name + " is a " + e->kind + ": play.scene takes a scene");
    if (e->kind == "world" && s.document(name) == nullptr) return CommandResult::fail(name + " is a streamed world that is not open: world.open, then play.start");
    // before the switch: a project that cannot play keeps the scene it shows
    if (const std::string why = play_lacks(s); !why.empty()) { s.play_not_started(why); return CommandResult::fail(why); }
    if (std::optional<CommandResult> waits = s.after_read("play.scene", a.params, name); waits.has_value()) return std::move(*waits);
    std::string error;
    if ((s.active() == nullptr || s.active()->name != name) && s.open_scene(name, error) == nullptr) return CommandResult::fail(error);
    return start_play(s, a, std::nullopt);
}
CommandResult play_from_view(Session& s, const CommandArgs& a) {
    if (std::string why = play_blocked(s); !why.empty()) return CommandResult::fail(std::move(why));
    if (std::optional<CommandResult> waits = s.after_read("play.from_view", a.params); waits.has_value()) return std::move(*waits);
    PlayStart from{s.window_camera(), std::nullopt};
    if (const Value* p = a.get("position"); p != nullptr) {
        const bool three = p->type() == core::json::Type::Array && p->as_array().size() == 3;
        schema::Vec3 at;
        float* const out[3] = {&at.x, &at.y, &at.z};
        for (std::size_t i = 0; i < 3; ++i) {
            if (!three || !p->as_array()[i].is_number() || !std::isfinite(p->as_array()[i].as_double())) return CommandResult::fail("position takes three numbers");
            *out[i] = static_cast<float>(p->as_array()[i].as_double());
        }
        from.point = at;
    }
    return start_play(s, a, from);
}
CommandResult play_start_anyway(Session& s, const CommandArgs&) { std::string error; return s.start_anyway(error) ? CommandResult::success() : CommandResult::fail(error); }
CommandResult play_stop(Session& s, const CommandArgs&) {
    if (!s.playing() && s.cancel_play_start()) return CommandResult::success(Value(Object{{"cancelled", Value(true)}}));
    if (!s.playing()) return CommandResult::fail("not playing");
    Object o{{"discarded", Value(static_cast<std::int64_t>(s.play_discarded().size()))}, {"frames", Value(static_cast<std::int64_t>(s.play_frames()))}};
    s.stop();
    const Session::KeptValues& kept = s.kept_values();
    if (kept.values != 0) o.emplace_back("kept", Value(static_cast<std::int64_t>(kept.values)));
    if (!kept.lost.empty()) { Array lost; for (const std::string& why : kept.lost) lost.emplace_back(why); o.emplace_back("not_kept", Value(std::move(lost))); }
    return CommandResult::success(Value(std::move(o)));
}
CommandResult play_pause(Session& s, const CommandArgs& a) {
    if (!s.playing()) return CommandResult::fail("not playing");
    const bool paused = a.flag("paused", !s.paused());
    if (std::string why = resume_refusal(s, "play.pause", paused); !why.empty()) return CommandResult::refusal(std::move(why));
    s.pause(paused);
    return CommandResult::success();
}
CommandResult play_step(Session& s, const CommandArgs&) {
    if (!s.playing()) return CommandResult::fail("not playing");
    s.pause(true);
    s.step();
    s.tick(1.0f / 60.0f);
    Object o;
    o.emplace_back("frames", Value(static_cast<std::int64_t>(s.play_frames())));
    if (const std::string why = s.step_waits_for(); !why.empty()) o.emplace_back("waits_for", Value(why));  // the step is taken once that is over
    return CommandResult::success(Value(std::move(o)));
}
CommandResult play_status(Session& s, const CommandArgs&) {
    Object o;
    o.emplace_back("playing", Value(s.playing()));
    o.emplace_back("paused", Value(s.paused()));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(s.play_frames())));
    o.emplace_back("code", Value(s.debug_code && s.play_compiles() ? "debug" : "release"));
    if (const sim::Simulation* sim = s.simulation()) { o.emplace_back("step", Value(static_cast<std::int64_t>(sim->step()))); o.emplace_back("utc", Value(sim::format_utc(sim->now_ns()))); }
    if (s.play_starting()) o.emplace_back("starting", Value(s.play_note()));
    else if (s.play_waits()) o.emplace_back("starting", Value("Play waits for the scene that opens"));
    else if (s.play_waits_for_debugger()) o.emplace_back("starting", Value(kWaitsForDebugger));
    // the compile a Play waits for, and why the last Play did not start
    if (s.play_build() != 0) o.emplace_back("compiling", Value(s.play_build()));
    if (std::size_t done = 0, total = 0; s.play_ready() && scene_view(s).preparing(done, total)) o.emplace_back("preparing", Value(Object{{"done", Value(static_cast<std::int64_t>(done))}, {"total", Value(static_cast<std::int64_t>(total))}}));
    if (s.play_writing()) o.emplace_back("saving", Value(true));
    if (!s.playing() && !s.play_refusal().empty()) o.emplace_back("refusal", Value(s.play_refusal()));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult play_debug_code(Session& s, const CommandArgs& a) {
    const bool on = a.flag("enabled", !s.debug_code);
    if (on != s.debug_code) {
        if (std::string why = s.debug_code_refusal(); !why.empty()) return CommandResult::fail(std::move(why));
        s.choose_debug_code(on);
    }
    return CommandResult::success(Value(Object{{"code", Value(on ? "debug" : "release")}}));
}
CommandResult script_new(Session& s, const CommandArgs& a) {
    std::string folder, error;
    if (!script_folder(a.str("folder"), folder, error)) return CommandResult::fail(error);
    if (!s.has_project()) return CommandResult::fail("no project");
    const std::string kind = a.str("kind", "cpp"), source = platform::join(s.project_folder(), "source"), dir = folder.empty() ? source : platform::join(source, folder);
    if (kind == "cpp" && !s.cpp_scripts) return CommandResult::fail("an installed JAGE has no headers for a C++ module: make a C# script (cs) or a script graph (graph)");
    const std::string given = a.str("name");
    const bool named = a.get("name") != nullptr;
    if (named && !(error = script_name_error(given)).empty()) return CommandResult::fail(error);
    if (!EditStep(s, "New Script").ready(error) || !platform::confinement_admits_write(dir, error)) return CommandResult::fail(error);
    const auto scripts = std::make_shared<ScriptNames>();
    const auto exists = std::make_shared<bool>(false);
    const auto params = std::make_shared<Value>(a.params);
    return looked_first(s, "script.new", a, "Look at the project's scripts", [scripts, exists, source, dir, kind, given, named] {
        *scripts = read_script_names(source);
        const std::string name = named ? given : free_script_name(*scripts);
        std::string ext, ignored_err;
        (void)build_script_source(kind, name, ext, ignored_err);
        if (!ext.empty()) *exists = platform::exists(platform::join(dir, name + ext));
    }, [scripts, exists, params, given, named, kind, dir](Session& to) {
        const std::string name = named ? given : free_script_name(*scripts);
        std::string why = script_name_clash(name, *scripts, engine_type_names()), ext, relative, ignored;
        if (!why.empty()) return CommandResult::fail(why);
        if (!EditStep(to, "New Script " + name).ready(why)) return CommandResult::fail(why);
        const std::string content = build_script_source(kind, name, ext, why), path = platform::join(dir, name + ext);
        if (!why.empty()) return CommandResult::fail(why);
        if (to.resolved_root() == nullptr || !to.resolved_root()->relative_of(path, relative, ignored)) return CommandResult::fail("path leaves the project");
        if (*exists) return CommandResult::fail("exists: " + path);
        FilePlan plan("New Script " + name);
        plan.write(relative, content);
        const CommandArgs next{*params, "script.new"};
        return files_first(to, "script.new", next, std::move(plan), [path, name, compiles = kind == "cs" && to.project_code_open()](Session& end, const scene::Result& step) {
            if (!step.ok) return CommandResult::fail(step.reason);
            end.log(core::Severity::Info, "script", "created " + path);
            if (compiles) end.await_new_script();
            return CommandResult::success(Value(Object{{"path", Value(path)}, {"name", Value(name)}}));
        });
    });
}
Value launch_json(const IdeLaunch& l) {
    Object o;
    o.emplace_back("ide", Value(l.ide));
    o.emplace_back("name", Value(l.name));
    if (!l.own || !mcp_call()) {
        o.emplace_back("program", Value(l.default_app ? std::string("(system default app)") : l.program));
        Array args;
        for (const std::string& x : l.args) args.emplace_back(x);
        o.emplace_back("args", Value(std::move(args)));
    }
    if (l.pid != 0) o.emplace_back("pid", Value(static_cast<std::int64_t>(l.pid)));
    if (l.terminal) o.emplace_back("terminal", Value(l.terminal->program.empty() ? std::string("(a console window)") : l.terminal->program));
    if (!l.opened_in.empty()) o.emplace_back("opened_in", Value(l.opened_in));
    if (!l.note.empty()) o.emplace_back("note", Value(l.note));
    return Value(std::move(o));
}
CommandResult script_open(Session& s, const CommandArgs& a) {
    std::string error;
    IdeLaunch l;
    const bool dry = a.flag("dry_run");
    std::string file = a.str("file");
    int line = static_cast<int>(a.num("line", 1));
    const int column = static_cast<int>(a.num("column", 0));
    const std::string type = a.str("type");
    if (file.empty() == type.empty()) return CommandResult::fail("script.open takes a file or a component type");
    if (!type.empty() && !find_component_source(s, type, file, line, error)) return CommandResult::fail(error);
    // the files the code editor reads of the project are written before it starts
    if (!dry && s.saves_beside() && s.has_project() && (file.ends_with(".cs") || ide_supports(file))) {
        if (!s.open_in_ide(file, line, error, &l, true, false, column)) return CommandResult::fail(error);
        std::string program;
        if (!s.tool_program(program, error)) program.clear();
        return answer_beside(s, a, "Write the code project's files", [root = s.project_folder(), ide = l.ide, file, program] {
            // a fault of the C# project stops a script and no other file
            std::string said, why;
            if (!scripting::write_project_files(root, said) && file.ends_with(".cs")) return CommandResult::fail(said);
            if (!write_ide_files(root, ide, file, program, why) && why != said) said += (said.empty() ? "" : "\n") + why;
            return CommandResult::success(Value(said));
        }, [file, line, column](Session& to, CommandResult r) {
            IdeLaunch now;
            std::string why;
            if (!r.ok) return r;
            if (!r.value.as_string().empty()) to.log(core::Severity::Warning, "script", r.value.as_string());
            return to.open_in_ide(file, line, why, &now, false, true, column) ? CommandResult::success(launch_json(now)) : CommandResult::fail(why);
        });
    }
    if (!s.open_in_ide(file, line, error, &l, dry, false, column)) return CommandResult::fail(error);
    return CommandResult::success(launch_json(l));
}
CommandResult script_ide(Session& s, const CommandArgs& a) {
    if (a.get("ide") != nullptr) {
        const std::string id = a.str("ide");
        if (!known_ide(id) && id != kOwnEditor) return CommandResult::fail("unknown code editor " + id + " (auto, vscode, cursor, rider, vs, xcode, system)");
        std::string error;
        if (!preference_set(s, "external_tools.code_editor", Value(id), error)) return CommandResult::fail(error);
    }
    Object o;
    o.emplace_back("ide", Value(s.ide));
    IdeLaunch l;
    std::string error;
    if (ide_launch(s.ide, s.ide_search, {}, {}, "Script.cs", 1, l, error)) o.emplace_back("opens", Value(l.ide));
    else o.emplace_back("refusal", Value(error));
    if (const OwnEditor& own = s.ide_search.own; s.ide == kOwnEditor) {
        Object program{{"name", Value(editor_form(own.program).name)}, {"terminal", Value(own_editor_in_terminal(own))}};
        if (!mcp_call()) {  // as prefs.get
            program.emplace_back("path", Value(own.program));
            program.emplace_back("arguments", Value(own_editor_line(own)));
        }
        o.emplace_back("program", Value(std::move(program)));
    }
    Array installed;
    for (const IdeInstall& i : find_ides(s.ide_search)) { Object x; x.emplace_back("id", Value(i.id)); x.emplace_back("name", Value(i.name)); x.emplace_back("program", Value(i.program)); installed.emplace_back(Value(std::move(x))); }
    o.emplace_back("installed", Value(std::move(installed)));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult edit_undo_limit(Session& s, const CommandArgs& a) {
    if (a.get("megabytes") != nullptr) {
        std::uint64_t megabytes = 0;
        std::string error;
        if (!a.whole("megabytes", 0, UserState::kLeastUndoMegabytes, UserState::kMostUndoMegabytes, megabytes, error)) return CommandResult::fail(error);
        UserState user;
        (void)user.load(error);
        user.set_undo_megabytes(static_cast<std::size_t>(megabytes));
        error.clear();
        if (!user.save(error)) return CommandResult::fail(error);
        s.undo_megabytes = static_cast<std::size_t>(megabytes);
        s.touch_values();
    }
    std::size_t held = 0;
    for (const auto& d : s.documents()) held += d->undo->undo_bytes();
    return CommandResult::success(Value(Object{{"megabytes", Value(static_cast<std::int64_t>(s.undo_megabytes))}, {"held_bytes", Value(static_cast<std::int64_t>(held))}, {"steps_kept", Value(static_cast<std::int64_t>(Session::kUndoStepsKept))}}));
}
CommandResult session_replay(Session& s, const CommandArgs& a) { std::size_t applied = 0; std::string log = a.str("log"), error; if (const std::string given = log; !given.empty() && !caller_path(s, "log", given, Reach::Read, log, error)) return CommandResult::fail(error); if (!s.replay(log, applied, error)) return CommandResult::fail(error + " (after " + std::to_string(applied) + ")"); Object o; o.emplace_back("applied", Value(static_cast<std::int64_t>(applied))); return CommandResult::success(Value(std::move(o))); }
CommandResult session_log(Session& s, const CommandArgs& a) {
    const std::string file = a.str("file");
    std::string full, error;
    if (std::shared_ptr<const platform::ResolvedRoot> root; !file.empty() && platform::is_absolute(file) && mcp_call()) {
        std::string relative;
        if (!mcp_write_target(s, "file", file, root, relative, error) || !s.set_command_log(*root, relative, error)) return CommandResult::fail(error);
    } else if (file.empty() || platform::is_absolute(file)) {
        if (!s.set_command_log(file, error)) return CommandResult::fail(error);
    } else if (!project_path(s, "file", file, full, error) || !s.set_command_log(*s.resolved_root(), file, error)) {
        return CommandResult::fail(error);
    }
    return CommandResult::success();
}
CommandResult session_status(Session& s, const CommandArgs&) { Object o; o.emplace_back("project", Value(s.project_folder())); o.emplace_back("active", Value(s.active() != nullptr ? s.active()->name : std::string())); o.emplace_back("edits", Value(static_cast<std::int64_t>(s.edit_count()))); o.emplace_back("dirty", Value(s.active() != nullptr && s.active()->dirty)); o.emplace_back("playing", Value(s.playing())); o.emplace_back("undo", Value(static_cast<std::int64_t>(s.active() != nullptr ? s.active()->undo->undo_count() : 0))); return CommandResult::success(Value(std::move(o))); }
// scene tools: what a left drag in the viewport does; the scene toolbar and Q W E R run these
Value tools_state(const Session& s) {
    Object o;
    o.emplace_back("tool", Value(s.tool));
    o.emplace_back("pivot", Value(s.pivot_center ? "center" : "pivot"));
    o.emplace_back("space", Value(s.space_local ? "local" : "global"));
    Object snap;
    snap.emplace_back("enabled", Value(s.snap.enabled));
    snap.emplace_back("move", Value(static_cast<double>(s.snap.move)));
    snap.emplace_back("rotate", Value(static_cast<double>(s.snap.rotate)));
    snap.emplace_back("scale", Value(static_cast<double>(s.snap.scale)));
    snap.emplace_back("world", Value(s.snap.world));
    snap.emplace_back("surface", Value(s.snap.surface));
    snap.emplace_back("align", Value(s.snap.align));
    snap.emplace_back("pixel", Value(s.snap.pixel));
    snap.emplace_back("cell", Value(s.snap.cell));
    snap.emplace_back("neighbour", Value(s.snap.neighbour));
    o.emplace_back("snap", Value(std::move(snap)));
    o.emplace_back("overlays", Value(s.overlays));
    Object okinds;
    okinds.emplace_back("tiles", Value(s.view_overlays.tiles));
    okinds.emplace_back("lights_2d", Value(s.view_overlays.lights_2d));
    okinds.emplace_back("occluders_2d", Value(s.view_overlays.occluders_2d));
    okinds.emplace_back("camera_2d", Value(s.view_overlays.camera_2d));
    okinds.emplace_back("colliders_2d", Value(s.view_overlays.colliders_2d));
    o.emplace_back("overlay_kinds", Value(std::move(okinds)));
    o.emplace_back("draw_mode", Value(s.draw_mode));
    return Value(std::move(o));
}
// Tells the panels of a tool or view setting, when the command changed one.
class ToolChange {
public:
    explicit ToolChange(Session& s) : s_(s), was_(core::json::write(tools_state(s))) {}
    ~ToolChange() { if (core::json::write(tools_state(s_)) != was_) s_.touch("tool"); }
    ToolChange(const ToolChange&) = delete;
    ToolChange& operator=(const ToolChange&) = delete;
private:
    Session& s_;
    std::string was_;
};
CommandResult set_tool(Session& s, std::string_view tool) { const ToolChange change(s); s.tool = std::string(tool); return CommandResult::success(tools_state(s)); }
CommandResult tool_hand(Session& s, const CommandArgs&) { return set_tool(s, "hand"); }
CommandResult tool_select(Session& s, const CommandArgs&) { return set_tool(s, "select"); }
CommandResult tool_move(Session& s, const CommandArgs&) { return set_tool(s, "move"); }
CommandResult tool_rotate(Session& s, const CommandArgs&) { return set_tool(s, "rotate"); }
CommandResult tool_scale(Session& s, const CommandArgs&) { return set_tool(s, "scale"); }
CommandResult tool_rect(Session& s, const CommandArgs&) { return set_tool(s, "rect"); }
CommandResult tool_transform(Session& s, const CommandArgs&) { return set_tool(s, "transform"); }
CommandResult view_snap(Session& s, const CommandArgs& a) {
    const ToolChange change(s);
    for (const auto& [key, field] : {std::pair<const char*, bool*>{"enabled", &s.snap.enabled}, {"world", &s.snap.world}, {"surface", &s.snap.surface}, {"align", &s.snap.align}, {"pixel", &s.snap.pixel}, {"cell", &s.snap.cell}, {"neighbour", &s.snap.neighbour}})
        if (const Value* v = a.get(key)) { if (v->type() != core::json::Type::Bool) return CommandResult::fail(std::string(key) + " is true or false"); *field = v->as_bool(); }
    for (const auto& [key, field] : {std::pair<const char*, float*>{"move", &s.snap.move}, {"rotate", &s.snap.rotate}, {"scale", &s.snap.scale}})
        if (const Value* v = a.get(key)) { if (!v->is_number() || !(v->as_double() > 0) || !std::isfinite(v->as_double())) return CommandResult::fail(std::string(key) + " is a positive number"); *field = static_cast<float>(v->as_double()); }
    return CommandResult::success(tools_state(s));
}
CommandResult tool_get(Session& s, const CommandArgs&) { return CommandResult::success(tools_state(s)); }
CommandResult view_pivot(Session& s, const CommandArgs& a) {
    const ToolChange change(s);
    const std::string m = a.str("mode");
    if (!m.empty() && m != "pivot" && m != "center") return CommandResult::fail("mode is pivot or center");
    s.pivot_center = m.empty() ? s.pivot_center != a.flag("toggle") : m == "center";
    return CommandResult::success(tools_state(s));
}
CommandResult view_overlays(Session& s, const CommandArgs& a) {
    const ToolChange change(s);
    const bool had_kind = a.get("kind") != nullptr;
    const Value* on = a.get("on");
    if (on != nullptr && on->type() != core::json::Type::Bool) return CommandResult::fail("on is true or false");
    if (had_kind) {
        const std::string kind = a.str("kind");
        bool* target = nullptr;
        if (kind == "tiles") target = &s.view_overlays.tiles;
        else if (kind == "lights_2d") target = &s.view_overlays.lights_2d;
        else if (kind == "occluders_2d") target = &s.view_overlays.occluders_2d;
        else if (kind == "camera_2d") target = &s.view_overlays.camera_2d;
        else if (kind == "colliders_2d") target = &s.view_overlays.colliders_2d;
        else return CommandResult::fail("kind is tiles, lights_2d, occluders_2d, camera_2d or colliders_2d");
        const bool next = on != nullptr ? on->as_bool() : !*target;
        if (*target != next) { *target = next; ++s.view_overlays.revision; }
    } else if (on != nullptr) {
        return CommandResult::fail("on switches one kind: name it");
    }
    if (!had_kind || a.get("enabled") != nullptr || a.get("toggle") != nullptr) {
        if (std::string error; !asked_state(a, "enabled", s.overlays, s.overlays, error)) return CommandResult::fail(error);
    }
    return CommandResult::success(tools_state(s));
}
CommandResult view_draw_mode(Session& s, const CommandArgs& a) {
    const ToolChange change(s);
    const std::string m = a.str("mode");
    if (!m.empty()) {
        const DrawModeInfo* info = find_scene_draw_mode(m);
        if (info == nullptr) return CommandResult::fail("unknown draw mode: " + m);
        s.draw_mode = std::string(info->id);
        (void)scene_view(s).set_draw_mode({});
    }
    const DrawModeInfo* cur = find_scene_draw_mode(s.draw_mode);
    Array modes;
    for (const DrawModeInfo& info : scene_draw_modes()) {
        Object entry;
        entry.emplace_back("id", Value(std::string(info.id)));
        entry.emplace_back("title", Value(std::string(info.title)));
        entry.emplace_back("group", Value(std::string(info.group)));
        modes.emplace_back(Value(std::move(entry)));
    }
    Object o;
    o.emplace_back("mode", Value(cur != nullptr ? std::string(cur->id) : std::string("shaded")));
    o.emplace_back("title", Value(cur != nullptr ? std::string(cur->title) : std::string("Shaded")));
    o.emplace_back("debug_view", Value(static_cast<std::int64_t>(cur != nullptr ? cur->debug_view : 0u)));
    o.emplace_back("modes", Value(std::move(modes)));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult view_space(Session& s, const CommandArgs& a) {
    const ToolChange change(s);
    const std::string m = a.str("mode");
    if (!m.empty() && m != "global" && m != "local") return CommandResult::fail("mode is global or local");
    s.space_local = m.empty() ? s.space_local != a.flag("toggle") : m == "local";
    return CommandResult::success(tools_state(s));
}
// inspector foldouts: collapsed component types per user, persisted with the preferences
CommandResult inspector_fold(Session& s, const CommandArgs& a) {
    const std::string type = a.str("type");
    if (type.empty()) return CommandResult::fail("type is required");
    auto it = std::find(s.folded_components.begin(), s.folded_components.end(), type);
    const bool folded = a.get("folded") != nullptr ? a.flag("folded") : it == s.folded_components.end();
    const bool was = it != s.folded_components.end();
    if (folded && !was) s.folded_components.push_back(type);
    else if (!folded && was) s.folded_components.erase(it);
    if (folded != was) s.touch("inspector");
    Array arr; for (const std::string& f : s.folded_components) arr.emplace_back(f);
    Object o; o.emplace_back("type", Value(type)); o.emplace_back("folded", Value(folded)); o.emplace_back("collapsed", Value(std::move(arr)));
    return CommandResult::success(Value(std::move(o)));
}
CommandResult window_show(Session& s, const CommandArgs& a) {
    const auto id = a.str("panel");
    if (editor_code(s).show_corner(s, id, true)) return CommandResult::success();
    s.window_request = "show:" + id;
    s.touch("window");
    return CommandResult::success();
}
CommandResult window_menu(Session& s, const CommandArgs& a) {
    const std::string menu = a.str("menu");
    const std::string_view top = std::string_view(menu).substr(0, menu.find('/'));
    if (std::ranges::find(menu_bar(), top) == menu_bar().end()) return CommandResult::fail("no menu " + std::string(top) + " (File, Edit, Entity, View, Play, Tools, Window, Help)");
    s.window_request = "menu:" + menu;
    s.touch("window");
    return CommandResult::success();
}
CommandResult window_undock(Session& s, const CommandArgs& a) { s.window_request = "undock:" + a.str("panel"); s.touch("window"); return CommandResult::success(); }
CommandResult window_close(Session& s, const CommandArgs& a) {
    const auto id = a.str("panel");
    if (editor_code(s).show_corner(s, id, false)) return CommandResult::success();
    s.window_request = "close:" + id;
    s.touch("window");
    return CommandResult::success();
}
CommandResult window_reset(Session& s, const CommandArgs&) { return s.run("layout.reset"); }
CommandResult window_quit(Session& s, const CommandArgs& a) {
    // an agent gets the refusal here: the question would wait for a person; discard=true settles even without a window
    const Closing closing = closing_of(a);
    const auto quit = [](Session& to, const Closing&) { to.window_request = "quit"; to.touch("window"); return CommandResult::success(); };
    if (!closing.discard && !(s.ask_unsaved && s.unattended())) return quit(s, closing);
    return settled_first(s, "window.quit", a, UnsavedScope::Project, {}, closing, GivesUp::First, quit);
}
CommandResult window_layout(Session& s, const CommandArgs&) { Object o; o.emplace_back("layout", s.layout.is_null() ? Value(Object{}) : s.layout); return CommandResult::success(Value(std::move(o))); }
CommandResult help_commands(Session& s, const CommandArgs&) { Array arr; for (const EditorCommand& c : editor_commands(s)) { Object o; o.emplace_back("name", Value(std::string(c.name))); o.emplace_back("title", Value(std::string(c.title))); o.emplace_back("category", Value(std::string(c.category))); o.emplace_back("shortcut", Value(std::string(c.shortcut)));
    if (const std::optional<UndoAnswer> undo = undo_answer(c)) { o.emplace_back("undo", Value(undo->undone)); if (!undo->note.empty()) o.emplace_back("undo_note", Value(std::string(undo->note))); }
    arr.emplace_back(Value(std::move(o))); } Object o; o.emplace_back("commands", Value(std::move(arr))); return CommandResult::success(Value(std::move(o))); }
// Material assets: the property block is checked against the schema type the file names ("schema").
bool read_material(Session& s, const std::string& path, Value& doc, const schema::Type*& type, std::string& error) {
    if (path.empty()) { error = "path is required"; return false; }
    std::string full;
    if (assets::Database* db = s.assets()) {
        if (!db->file(path, full, error) || full.empty()) { if (error.empty()) error = "cannot read material " + path; return false; }
    } else {
        if (!assets_path(s, "path", path, full, error)) return false;
    }
    std::string text;
    core::json::ParseError perr;
    if (!platform::read_text(full, text)) { error = "cannot read material " + path; return false; }
    if (!core::json::parse(text, doc, perr) || doc.type() != core::json::Type::Object) { error = "material " + path + " is not JSON"; return false; }
    const renderer::MaterialJsonKind kind = renderer::material_json_kind(doc);
    const Value* schema_name = doc.find("schema");
    if (kind == renderer::MaterialJsonKind::None) { error = path + " is not a jage-material"; return false; }
    // version 1 files carry no schema name: a plain one's properties are the surface block, a graph one's its graph's type
    const bool named = schema_name != nullptr && schema_name->type() == core::json::Type::String;
    type = named ? schema::find_type(schema_name->as_string()) : kind == renderer::MaterialJsonKind::Plain ? schema::find_type("UrpSurfaceMaterial") : nullptr;
    if (type == nullptr) type = graph_material_schema(s, doc);  // a shader graph material: its graph's schema
    if (type == nullptr) { error = "material schema type " + (schema_name != nullptr ? schema_name->as_string() : std::string("UrpSurfaceMaterial")) + " is not registered"; return false; }
    return true;
}
// sets `value` at a dotted path (object keys, array indices) inside `root`
bool set_dotted(Value& root, std::string_view field, const Value& value) {
    Value* at = &root;
    std::size_t pos = 0;
    while (true) {
        const std::size_t dot = field.find('.', pos);
        const std::string key(field.substr(pos, dot == std::string_view::npos ? std::string_view::npos : dot - pos));
        if (key.empty()) return false;
        Value* next = nullptr;
        if (at->type() == core::json::Type::Array) {
            char* end = nullptr;
            const unsigned long i = std::strtoul(key.c_str(), &end, 10);
            if (end == nullptr || *end != '\0' || i >= at->as_array().size()) return false;
            next = &at->as_array()[i];
        } else if (at->type() == core::json::Type::Object) {
            next = at->find(key);
            if (next == nullptr) { if (dot != std::string_view::npos) return false; at->set(key, value); return true; }
        } else return false;
        if (dot == std::string_view::npos) { *next = value; return true; }
        at = next;
        pos = dot + 1;
    }
}
// the texture slots its shader reads, then the others its file names
std::vector<std::string> material_texture_slots(Session& s, const Value& doc) {
    std::vector<std::string> out;
    if (const Value* shader = doc.find("shader"); shader != nullptr && shader->type() == core::json::Type::String && shader->as_string() == "ShaderGraph") {
        out = graph_material_texture_slots(s, doc);
    } else {
        renderer::MaterialAsset asset;
        std::string error;
        if (asset.from_json(doc, error)) out = asset.texture_slots();
    }
    if (const Value* t = doc.find("textures"); t != nullptr && t->type() == core::json::Type::Object)
        for (const auto& [k, v] : t->as_object()) if (std::find(out.begin(), out.end(), k) == out.end()) out.push_back(k);
    return out;
}
// The values one material edit changes, as pointers into the file: a key of properties or textures, or a key of the material itself.
ValueChange value_change(std::string pointer, std::optional<Value> before, std::optional<Value> after) {
    ValueChange c;
    c.pointer = std::move(pointer);
    c.before = std::move(before);
    c.after = std::move(after);
    return c;
}
void material_changes(const Value& before, const Value& after, const std::string& at, int depth, std::vector<ValueChange>& out) {
    const bool objects = before.type() == core::json::Type::Object && after.type() == core::json::Type::Object;
    if (!objects || depth == 2) { if (core::json::write_line(before) != core::json::write_line(after)) out.push_back(value_change(at, before, after)); return; }
    for (const auto& [k, v] : before.as_object()) {
        const Value* now = after.find(k);
        if (now == nullptr) out.push_back(value_change(at + pointer_part(k), v, std::nullopt));
        else material_changes(v, *now, at + pointer_part(k), depth + 1, out);
    }
    for (const auto& [k, v] : after.as_object()) if (before.find(k) == nullptr) out.push_back(value_change(at + pointer_part(k), std::nullopt, v));
}
// the step a merge may join: the newest of the active document, nothing redone since
struct MaterialStepMark { const void* doc = nullptr; std::string path, field; std::size_t mark = 0, steps = 0; };
MaterialStepMark& material_step_mark() { static MaterialStepMark mark; return mark; }

std::vector<std::string> available_material_shaders(Session& s, Array& built_ins, Array& graphs) {
    std::vector<std::string> all;
    renderer::link_material_types();
    for (const renderer::EngineShader& es : renderer::engine_shaders()) {
        if (es.kind != renderer::EngineShaderKind::Material) continue;
        renderer::MaterialAsset probe;
        probe.shader = std::string(es.name);
        if (probe.schema_type().empty() || schema::find_type(probe.schema_type()) == nullptr) continue;
        built_ins.emplace_back(std::string(es.name));
        all.emplace_back(es.name);
    }
    if (assets::Database* db = s.assets()) {
        std::vector<std::string> gpaths;
        for (const assets::AssetRecord& r : db->records())
            if (r.path.ends_with(".shadergraph.json")) gpaths.push_back(r.path);
        std::sort(gpaths.begin(), gpaths.end());
        for (const std::string& g : gpaths) {
            graphs.emplace_back(g);
            all.push_back("ShaderGraph:" + g);
        }
    }
    return all;
}

struct MaterialKeywordInfo { std::string name, field; bool enabled = false, read_only = false; };
std::vector<MaterialKeywordInfo> material_keywords_of(Session& s, const Value& doc, const schema::Type& type) {
    std::vector<MaterialKeywordInfo> out;
    Value merged = schema::to_json(type, type.defaults);
    if (const Value* stated = doc.find("properties"); stated != nullptr && stated->type() == core::json::Type::Object)
        for (const auto& [k, v] : stated->as_object()) merged.set(k, v);
    const Value* tex = doc.find("textures");
    const auto has_tex = [&](std::string_view slot) {
        if (tex == nullptr || tex->type() != core::json::Type::Object) return false;
        const Value* v = tex->find(slot);
        return v != nullptr && v->type() == core::json::Type::String && !v->as_string().empty();
    };
    const auto bval = [&](std::string_view key, bool def) {
        const Value* v = merged.find(key);
        return v != nullptr && v->type() == core::json::Type::Bool ? v->as_bool() : def;
    };
    const auto sval = [&](std::string_view key) -> std::string {
        const Value* v = merged.find(key);
        return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
    };
    const auto add = [&](std::string name, bool enabled, std::string field, bool read_only) {
        for (const auto& e : out) if (e.name == name) return;
        out.push_back(MaterialKeywordInfo{std::move(name), std::move(field), enabled, read_only});
    };
    const std::string shader = doc.find("shader") != nullptr && doc.find("shader")->type() == core::json::Type::String ? doc.find("shader")->as_string() : std::string();
    if (shader == "ShaderGraph") {
        for (const auto& [kname, def] : graph_material_keywords(s, doc)) add(kname, bval(kname, def), kname, false);
    } else if (type.name == "UrpSurfaceMaterial") {
        add("_ALPHATEST_ON", bval("_AlphaClip", false), "_AlphaClip", false);
        if (shader == "Lit" || shader == "ComplexLit") add("_SPECULAR_SETUP", sval("_WorkflowMode") == "specular", "_WorkflowMode", false);
        const bool preserve_shader = shader == "Lit" || shader == "ComplexLit" || shader == "SimpleLit";
        const std::string blend = sval("_Blend");
        if (preserve_shader && sval("_Surface") == "transparent" && (blend.empty() || blend == "alpha" || blend == "additive"))
            add("_ALPHAPREMULTIPLY_ON", bval("_BlendModePreserveSpecular", true), "_BlendModePreserveSpecular", false);
        add("_RECEIVE_SHADOWS_OFF", !bval("_ReceiveShadows", true), "_ReceiveShadows", false);
        if (shader == "ComplexLit") add("_CLEARCOAT", bval("_ClearCoat", false), "_ClearCoat", false);
        add("_NORMALMAP", has_tex("_BumpMap"), "", true);
        bool has_em = has_tex("_EmissionMap");
        if (const Value* ec = merged.find("_EmissionColor"); ec != nullptr && ec->type() == core::json::Type::Array && ec->as_array().size() >= 3)
            has_em = has_em || ec->as_array()[0].as_double() > 0.0 || ec->as_array()[1].as_double() > 0.0 || ec->as_array()[2].as_double() > 0.0;
        add("_EMISSION", has_em, "", true);
        add("_OCCLUSIONMAP", has_tex("_OcclusionMap"), "", true);
        if (shader == "Lit" || shader == "ComplexLit")
            add("_DETAIL_MULX2", has_tex("_DetailAlbedoMap") || has_tex("_DetailNormalMap"), "", true);
    } else if (type.name == "UrpParticleMaterial") {
        add("_ALPHATEST_ON", bval("_AlphaClip", false), "_AlphaClip", false);
        add("_RECEIVE_SHADOWS_OFF", !bval("_ReceiveShadows", true), "_ReceiveShadows", false);
        add("_NORMALMAP", has_tex("_BumpMap"), "", true);
    } else if (type.name == "UrpTerrainMaterial") {
        add("_TERRAIN_BLEND_HEIGHT", bval("_EnableHeightBlend", false), "_EnableHeightBlend", false);
        add("_TERRAIN_INSTANCED_PERPIXEL_NORMAL", bval("_EnableInstancedPerPixelNormal", false), "_EnableInstancedPerPixelNormal", false);
    }
    return out;
}

std::vector<std::string> material_paths_arg(const CommandArgs& a) {
    std::vector<std::string> paths;
    if (const Value* arr = a.get("paths"); arr != nullptr && arr->type() == core::json::Type::Array) {
        for (const Value& v : arr->as_array())
            if (v.type() == core::json::Type::String && !v.as_string().empty() && std::find(paths.begin(), paths.end(), v.as_string()) == paths.end())
                paths.push_back(v.as_string());
    }
    if (paths.empty()) {
        const std::string one = a.str("path");
        if (!one.empty()) paths.push_back(one);
    }
    return paths;
}

CommandResult material_shaders(Session& s, const CommandArgs&) {
    Array built_ins, graphs, all;
    for (const std::string& sh : available_material_shaders(s, built_ins, graphs)) all.emplace_back(sh);
    Object o;
    o.emplace_back("shaders", Value(std::move(built_ins)));
    o.emplace_back("graphs", Value(std::move(graphs)));
    o.emplace_back("all", Value(std::move(all)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult material_preview(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (path.empty()) return CommandResult::fail("path is required");
    const std::string shape = a.str("shape").empty() ? std::string("sphere") : a.str("shape");
    if (shape != "sphere" && shape != "cube" && shape != "plane") return CommandResult::fail("shape takes sphere, cube or plane");
    const float yaw = a.get("yaw") != nullptr && a.get("yaw")->is_number() ? static_cast<float>(a.get("yaw")->as_double()) : s.material_preview_yaw;
    const float pitch = a.get("pitch") != nullptr && a.get("pitch")->is_number() ? static_cast<float>(a.get("pitch")->as_double()) : s.material_preview_pitch;
    const std::uint32_t w = a.get("width") != nullptr && a.get("width")->is_number() ? std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::max<std::int64_t>(16, a.get("width")->as_int())), 16u, 512u) : 256u;
    const std::uint32_t h = a.get("height") != nullptr && a.get("height")->is_number() ? std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::max<std::int64_t>(16, a.get("height")->as_int())), 16u, 512u) : 256u;
    const std::string given_out = a.str("out");
    std::string out;
    if (!given_out.empty()) {
        if (!given_out.ends_with(".png")) return CommandResult::fail("preview output must end with .png");
        if (std::string out_error; !caller_path(s, "out", given_out, Reach::Write, out, out_error)) return CommandResult::fail(out_error);
        const std::string assets_raw = platform::normalize(s.assets() != nullptr ? s.assets()->assets_dir() : platform::join(s.project_folder(), "assets"));
        const std::string out_norm = platform::normalize(platform::is_absolute(out) ? out : platform::join(platform::current_directory(), out));
        std::string why;
        if (out_norm == assets_raw || out_norm.starts_with(assets_raw + "/") || platform::inside_folders(out_norm, std::span<const std::string>(&assets_raw, 1), why))
            return CommandResult::fail("preview output must be outside assets/");
    }
    std::vector<std::uint8_t> rgba;
    std::string error;
    if (!render_material_preview_image(s, path, shape, yaw, pitch, w, h, rgba, error)) return CommandResult::fail(error);
    const std::uint64_t hash = core::fnv1a64(std::string_view(reinterpret_cast<const char*>(rgba.data()), rgba.size()));
    const std::size_t center_off = (static_cast<std::size_t>(h / 2) * w + (w / 2)) * 4u;
    Array center_rgb;
    for (std::size_t c = 0; c < 3; ++c) center_rgb.emplace_back(static_cast<std::int64_t>(rgba[center_off + c]));
    double sum[3] = {0, 0, 0};
    const std::size_t count = static_cast<std::size_t>(w) * h;
    for (std::size_t i = 0; i < count; ++i) for (std::size_t c = 0; c < 3; ++c) sum[c] += static_cast<double>(rgba[i * 4u + c]);
    Array mean_rgb;
    for (std::size_t c = 0; c < 3; ++c) mean_rgb.emplace_back(count > 0 ? sum[c] / static_cast<double>(count) : 0.0);
    std::string wrote;
    if (!out.empty()) {
        assets::Image img;
        img.width = w; img.height = h; img.pixels = rgba;
        const std::vector<std::uint8_t> png = assets::encode_png(img);
        if (!write_guarded_output(s, "Write Material Preview", out, png, wrote, error, true)) return CommandResult::fail("cannot write preview " + out + ": " + error);
    }
    char hbuf[20];
    std::snprintf(hbuf, sizeof hbuf, "%016llx", static_cast<unsigned long long>(hash));
    Object o;
    o.emplace_back("path", Value(path));
    o.emplace_back("shape", Value(shape));
    o.emplace_back("width", Value(static_cast<std::int64_t>(w)));
    o.emplace_back("height", Value(static_cast<std::int64_t>(h)));
    o.emplace_back("hash", Value(std::string(hbuf)));
    o.emplace_back("center_rgb", Value(std::move(center_rgb)));
    o.emplace_back("mean_rgb", Value(std::move(mean_rgb)));
    if (!wrote.empty()) o.emplace_back("wrote", Value(wrote));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult material_inspect(Session& s, const CommandArgs& a) {
    const std::vector<std::string> paths = material_paths_arg(a);
    for (const std::string& path : paths) {
        Value doc;
        const schema::Type* type = nullptr;
        std::string error;
        if (!read_material(s, path, doc, type, error)) return CommandResult::fail(error);
    }
    if (!paths.empty()) {
        s.clear_selection();
        s.asset_selection = paths.front();
        s.asset_selections = paths;
    }
    s.inspected_volume.clear();
    s.graph_choice.shown = false;
    s.inspected_content.clear();
    s.inspected_materials = paths;
    s.inspected_material = paths.empty() ? std::string() : paths.front();
    s.touch("selection");
    Array out_paths;
    for (const std::string& p : paths) out_paths.emplace_back(p);
    Object o;
    o.emplace_back("inspected", Value(s.inspected_material));
    o.emplace_back("paths", Value(std::move(out_paths)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult material_get(Session& s, const CommandArgs& a) {
    Value doc;
    const schema::Type* type = nullptr;
    std::string error;
    if (!read_material(s, a.str("path"), doc, type, error)) return CommandResult::fail(error);
    const std::string shader = doc.find("shader") != nullptr && doc.find("shader")->type() == core::json::Type::String ? doc.find("shader")->as_string() : std::string();
    const std::string graph = doc.find("graph") != nullptr && doc.find("graph")->type() == core::json::Type::String ? doc.find("graph")->as_string() : std::string();
    Object o;
    const Value* ver = doc.find("version");
    o.emplace_back("version", Value(ver != nullptr && ver->is_number() ? ver->as_int() : 1));
    o.emplace_back("shader", Value(shader));
    o.emplace_back("graph", Value(graph));
    o.emplace_back("shader_display", Value(shader == "ShaderGraph" && !graph.empty() ? "ShaderGraph:" + graph : shader));
    o.emplace_back("schema", Value(std::string(type->name)));
    o.emplace_back("properties", doc.find("properties") != nullptr ? *doc.find("properties") : Value(Object{}));
    o.emplace_back("textures", doc.find("textures") != nullptr ? *doc.find("textures") : Value(Object{}));
    // the keys every material states beside its properties; a file without them reads the defaults
    const Value* response = doc.find("temporal_response");
    o.emplace_back("temporal_response", response != nullptr && response->type() == core::json::Type::String ? *response : Value("auto"));
    const Value* scale = doc.find("reactive_scale");
    o.emplace_back("reactive_scale", scale != nullptr && scale->is_number() ? *scale : Value(1.0));
    const Value* snow = doc.find("lying_snow");
    o.emplace_back("lying_snow", snow != nullptr && snow->type() == core::json::Type::Bool ? *snow : Value(true));
    const Value* rain = doc.find("rain_wetness");
    o.emplace_back("rain_wetness", rain != nullptr && rain->type() == core::json::Type::String ? *rain : Value("full"));
    Array slots;
    const Value* textures = doc.find("textures");
    for (const std::string& slot : material_texture_slots(s, doc)) {
        const Value* t = textures != nullptr ? textures->find(slot) : nullptr;
        slots.emplace_back(Object{{"slot", Value(slot)}, {"texture", t != nullptr && t->type() == core::json::Type::String ? *t : Value("")}});
    }
    o.emplace_back("texture_slots", Value(std::move(slots)));
    Array kws;
    for (const MaterialKeywordInfo& kw : material_keywords_of(s, doc, *type)) {
        kws.emplace_back(Object{{"name", Value(kw.name)}, {"enabled", Value(kw.enabled)}, {"field", Value(kw.field)}, {"read_only", Value(kw.read_only)}});
    }
    o.emplace_back("keywords", Value(std::move(kws)));
    Array issues;
    for (std::string& issue : renderer::material_name_issues(doc, platform::join(s.project_folder(), "assets"))) issues.emplace_back(std::move(issue));
    o.emplace_back("issues", Value(std::move(issues)));
    return CommandResult::success(Value(std::move(o)));
}

bool validate_material_properties(const schema::Type& target_type, const Value& props, std::string_view context, std::string& error) {
    std::vector<unsigned char> scratch(target_type.size + 64);
    void* data = scratch.data() + ((64 - reinterpret_cast<std::uintptr_t>(scratch.data()) % 64) % 64);
    if (target_type.copy != nullptr) target_type.copy(data, target_type.defaults); else std::memcpy(data, target_type.defaults, target_type.size);
    std::vector<schema::Issue> issues;
    const bool ok = schema::from_json(target_type, props, data, issues);
    if (target_type.destroy != nullptr) target_type.destroy(data);
    for (const schema::Issue& i : issues) {
        if (!i.error) continue;
        error = std::string(context) + ": " + (i.field.empty() ? i.message : i.field + ": " + i.message);
        return false;
    }
    if (!ok) { error = std::string(context) + ": not accepted by " + std::string(target_type.name); return false; }
    return true;
}

bool apply_material_edit_to_doc(Session& s, const std::string& path, Value& doc, const schema::Type& type, const std::string& field, const Value& value, std::string& error) {
    // Switching shader checks kept properties against the target schema before updating /shader and /schema (or /graph).
    if (field == "shader") {
        if (value.type() != core::json::Type::String || value.as_string().empty()) { error = "shader must be a non-empty shader name"; return false; }
        const std::string target = value.as_string();
        const Value props = doc.find("properties") != nullptr && doc.find("properties")->type() == core::json::Type::Object ? *doc.find("properties") : Value(Object{});
        if (target.starts_with("ShaderGraph:")) {
            const std::string gpath = target.substr(12);
            assets::Database* db = s.assets();
            if (db == nullptr || !gpath.ends_with(".shadergraph.json") || db->checked_file(gpath).empty() || db->find_path(gpath) == nullptr) {
                error = "unknown or invalid shader graph " + gpath;
                return false;
            }
            Value probe(Object{{"shader", Value("ShaderGraph")}, {"graph", Value(gpath)}});
            const schema::Type* target_type = graph_material_schema(s, probe);
            if (target_type == nullptr) { error = "unknown or invalid shader graph " + gpath; return false; }
            if (!validate_material_properties(*target_type, props, "shader " + target, error)) return false;
            doc.set("shader", Value("ShaderGraph"));
            doc.set("graph", Value(gpath));
            (void)doc.erase("schema");
            return true;
        }
        renderer::link_material_types();
        bool found = false;
        for (const renderer::EngineShader& es : renderer::engine_shaders())
            if (es.kind == renderer::EngineShaderKind::Material && es.name == target) { found = true; break; }
        if (!found) { error = "unknown material shader \"" + target + "\""; return false; }
        renderer::MaterialAsset probe;
        probe.shader = target;
        const std::string_view sch = probe.schema_type();
        const schema::Type* target_type = sch.empty() ? nullptr : schema::find_type(sch);
        if (target_type == nullptr) { error = "shader \"" + target + "\" has no editable schema"; return false; }
        if (!validate_material_properties(*target_type, props, "shader " + target, error)) return false;
        doc.set("shader", Value(target));
        doc.set("schema", Value(std::string(sch)));
        (void)doc.erase("graph");
        return true;
    }
    // Tiling and offset (pair or per-axis .x/.y) map onto _BaseMap_ST (or _DetailAlbedoMap_ST / <slot>_ST).
    std::string base_field = field;
    int single_axis = -1;
    if (base_field.ends_with(".x")) { single_axis = 0; base_field.resize(base_field.size() - 2); }
    else if (base_field.ends_with(".y")) { single_axis = 1; base_field.resize(base_field.size() - 2); }
    if (base_field == "tiling" || base_field == "offset" || base_field == "detail_tiling" || base_field == "detail_offset" ||
        (base_field.starts_with("textures.") && (base_field.ends_with(".tiling") || base_field.ends_with(".offset")))) {
        const bool is_offset = base_field == "offset" || base_field == "detail_offset" || base_field.ends_with(".offset");
        std::string st_prop = "_BaseMap_ST";
        if (base_field == "detail_tiling" || base_field == "detail_offset" || base_field.starts_with("textures._Detail")) st_prop = "_DetailAlbedoMap_ST";
        else if (base_field.starts_with("textures.")) {
            const std::size_t dot = base_field.rfind('.');
            const std::string slot = base_field.substr(9, dot - 9);
            const std::string cand = slot + "_ST";
            for (const schema::Field& sf : type.fields) if (sf.name == cand) { st_prop = cand; break; }
        }
        bool has_st = false;
        for (const schema::Field& sf : type.fields) if (sf.name == st_prop) has_st = true;
        if (!has_st) { error = std::string(type.name) + " has no tiling/offset property " + st_prop; return false; }
        Value props = doc.find("properties") != nullptr ? *doc.find("properties") : Value(Object{});
        Array st_val = {Value(1.0), Value(1.0), Value(0.0), Value(0.0)};
        if (const Value* cur = props.find(st_prop); cur != nullptr && cur->type() == core::json::Type::Array && cur->as_array().size() == 4) st_val = cur->as_array();
        else {
            Value defaults = schema::to_json(type, type.defaults);
            if (const Value* d = defaults.find(st_prop); d != nullptr && d->type() == core::json::Type::Array && d->as_array().size() == 4) st_val = d->as_array();
        }
        if (single_axis >= 0) {
            if (!value.is_number() || !std::isfinite(value.as_double())) { error = field + " takes a finite number"; return false; }
            st_val[static_cast<std::size_t>((is_offset ? 2 : 0) + single_axis)] = value;
        } else {
            if (value.type() != core::json::Type::Array || value.as_array().size() != 2 || !value.as_array()[0].is_number() || !value.as_array()[1].is_number() ||
                !std::isfinite(value.as_array()[0].as_double()) || !std::isfinite(value.as_array()[1].as_double())) {
                error = field + " takes a 2-number array [x, y]";
                return false;
            }
            if (is_offset) { st_val[2] = value.as_array()[0]; st_val[3] = value.as_array()[1]; }
            else { st_val[0] = value.as_array()[0]; st_val[1] = value.as_array()[1]; }
        }
        props.set(st_prop, Value(std::move(st_val)));
        doc.set("properties", props);
        return true;
    }
    // Keywords toggle: accepts only keywords declared by the built-in shader or ShaderGraph schema.
    if (field.starts_with("keywords.")) {
        const std::string kw = field.substr(9);
        if (kw.empty()) { error = "keyword name is required"; return false; }
        if (value.type() != core::json::Type::Bool) { error = "keywords." + kw + " takes true or false"; return false; }
        const bool on = value.as_bool();
        const std::string shader = doc.find("shader") != nullptr && doc.find("shader")->type() == core::json::Type::String ? doc.find("shader")->as_string() : std::string();
        if (kw == "_ALPHATEST_ON") return apply_material_edit_to_doc(s, path, doc, type, "_AlphaClip", Value(on), error);
        if (kw == "_CLEARCOAT" && shader == "ComplexLit") return apply_material_edit_to_doc(s, path, doc, type, "_ClearCoat", Value(on), error);
        if (kw == "_RECEIVE_SHADOWS_OFF") return apply_material_edit_to_doc(s, path, doc, type, "_ReceiveShadows", Value(!on), error);
        if (kw == "_ALPHAPREMULTIPLY_ON" && (shader == "Lit" || shader == "ComplexLit" || shader == "SimpleLit"))
            return apply_material_edit_to_doc(s, path, doc, type, "_BlendModePreserveSpecular", Value(on), error);
        if (kw == "_SPECULAR_SETUP" && (shader == "Lit" || shader == "ComplexLit"))
            return apply_material_edit_to_doc(s, path, doc, type, "_WorkflowMode", Value(on ? "specular" : "metallic"), error);
        if (kw == "_TERRAIN_BLEND_HEIGHT") return apply_material_edit_to_doc(s, path, doc, type, "_EnableHeightBlend", Value(on), error);
        if (kw == "_TERRAIN_INSTANCED_PERPIXEL_NORMAL") return apply_material_edit_to_doc(s, path, doc, type, "_EnableInstancedPerPixelNormal", Value(on), error);
        for (const schema::Field& sf : type.fields)
            if (sf.name == kw && sf.kind == schema::Kind::Bool) return apply_material_edit_to_doc(s, path, doc, type, kw, Value(on), error);
        error = "unknown material keyword \"" + kw + "\" for shader " + (shader.empty() ? std::string(type.name) : shader);
        return false;
    }
    // a texture slot holds a texture's id or path; "" empties it
    if (field.starts_with("textures.")) {
        const std::string slot = field.substr(9);
        const std::vector<std::string> slots = material_texture_slots(s, doc);
        if (slot.empty() || std::find(slots.begin(), slots.end(), slot) == slots.end()) { error = path + " has no texture slot " + slot; return false; }
        if (value.type() != core::json::Type::String) { error = "a texture slot takes a texture's asset id or path"; return false; }
        std::string texture = value.as_string();
        if (assets::Database* db = s.assets(); db != nullptr && !texture.empty()) {
            const assets::AssetId id = assets::AssetId::parse(texture);
            const auto record = id.valid() ? db->find(id) : db->find_path(texture);
            if (record == nullptr || record->kind != assets::Kind::Texture) { error = texture + " is no texture of the project"; return false; }
            texture = record->id.str();
        }
        Value textures = doc.find("textures") != nullptr && doc.find("textures")->type() == core::json::Type::Object ? *doc.find("textures") : Value(Object{});
        if (texture.empty()) (void)textures.erase(slot); else textures.set(slot, Value(texture));
        doc.set("textures", textures);
        return true;
    }
    // the temporal method's two keys and the lying snow's stand beside the properties; a default leaves the file
    if (field == "temporal_response") {
        renderer::TemporalResponse response = renderer::TemporalResponse::Auto;
        if (value.type() != core::json::Type::String || !renderer::parse_temporal_response(value.as_string(), response)) { error = "temporal_response takes auto, surface, reactive, none or surface_reactive"; return false; }
        if (response == renderer::TemporalResponse::Auto) (void)doc.erase("temporal_response"); else doc.set("temporal_response", Value(std::string(renderer::temporal_response_name(response))));
        return true;
    }
    if (field == "reactive_scale") {
        if (!value.is_number() || !std::isfinite(value.as_double()) || value.as_double() < 0.0 || value.as_double() > 1.0) { error = "reactive_scale takes 0 to 1"; return false; }
        if (value.as_double() == 1.0) (void)doc.erase("reactive_scale"); else doc.set("reactive_scale", value);
        return true;
    }
    if (field == "lying_snow") {
        if (value.type() != core::json::Type::Bool) { error = "lying_snow takes true or false"; return false; }
        if (value.as_bool()) (void)doc.erase("lying_snow"); else doc.set("lying_snow", value);
        return true;
    }
    if (field == "rain_wetness") {
        const std::optional<renderer::RainWetness> w = value.type() == core::json::Type::String ? renderer::rain_wetness_from_name(value.as_string()) : std::nullopt;
        if (!w) { error = "rain_wetness takes full, film or none"; return false; }
        if (*w == renderer::RainWetness::Full) (void)doc.erase("rain_wetness"); else doc.set("rain_wetness", value);
        return true;
    }
    Value props = doc.find("properties") != nullptr ? *doc.find("properties") : Value(Object{});
    // a field the schema type does not have is refused before anything is written
    const std::string top = field.substr(0, field.find('.'));
    bool known = false;
    for (const schema::Field& f : type.fields) if (f.name == top) known = true;
    if (!known) { error = std::string(type.name) + " has no property " + top; return false; }
    if (props.find(top) == nullptr) {
        // the schema's default for a property the file does not list yet
        Value defaults = schema::to_json(type, type.defaults);
        if (const Value* d = defaults.find(top)) props.set(top, *d);
    }
    if (!set_dotted(props, field, value)) { error = "no property at " + field; return false; }
    // the edited block must read back through the schema (types, ranges, enum names)
    if (!validate_material_properties(type, props, field, error)) return false;
    doc.set("properties", props);
    return true;
}

CommandResult material_set(Session& s, const CommandArgs& a) {
    const Value* value = a.get("value");
    if (value == nullptr) return CommandResult::fail("value missing");
    const std::vector<std::string> paths = material_paths_arg(a);
    if (paths.empty()) return CommandResult::fail("path is required");
    // a value is compared with the file once the step before it has written it
    if (s.saves_beside() && !s.files_running().empty()) return in_turn(s, "material.set", a);
    const std::string field = a.str("field");
    const bool merge = a.flag("merge");
    std::string mark_key;
    for (const std::string& p : paths) { if (!mark_key.empty()) mark_key += "|"; mark_key += p; }
    FilePlan plan("Set " + field + " of " + (paths.size() == 1 ? paths.front() : std::to_string(paths.size()) + " materials"));
    std::size_t total_changes = 0;
    for (const std::string& path : paths) {
        Value doc;
        const schema::Type* type = nullptr;
        std::string error;
        if (!read_material(s, path, doc, type, error)) return CommandResult::fail(error);
        const Value original = doc;
        if (!apply_material_edit_to_doc(s, path, doc, *type, field, *value, error)) return CommandResult::fail(error);
        std::vector<ValueChange> changes;
        material_changes(original, doc, "", 0, changes);
        if (!changes.empty()) {
            total_changes += changes.size();
            plan.change("assets/" + path, std::move(changes));
        }
    }
    Array out_paths;
    for (const std::string& p : paths) out_paths.emplace_back(p);
    Object o;
    o.emplace_back("path", Value(paths.front()));
    if (paths.size() > 1) o.emplace_back("paths", Value(std::move(out_paths)));
    o.emplace_back("field", Value(field));
    o.emplace_back("value", *value);
    if (total_changes == 0) { o.emplace_back("undoable", Value(false)); return CommandResult::success(Value(std::move(o))); }
    const bool follows = merge && !s.playing() && s.active() != nullptr && s.active()->undo->redo_count() == 0;
    return files_first(s, "material.set", a, std::move(plan), [o = std::move(o), follows, mark_key, field, first = paths.front()](Session& to, const scene::Result& r) {
        if (!r.ok) return CommandResult::fail(r.reason.empty() ? "cannot write " + first : r.reason);
        to.touch("assets");
        const OpenDocument* const d = to.playing() ? nullptr : to.active();
        const std::size_t steps = to.undo_mark();
        MaterialStepMark& mark = material_step_mark();
        // the values of one drag are one step, unless another edit came between
        if (d != nullptr && steps > 0) {
            const bool join = follows && mark.doc == d->doc.get() && mark.path == mark_key && mark.field == field && mark.steps + 1 == steps;
            const std::size_t at = join ? mark.mark : steps - 1;
            if (join) to.join_undo(at);
            mark = MaterialStepMark{d->doc.get(), mark_key, field, at, to.undo_mark()};
        }
        Object out(o);
        out.emplace_back("undoable", Value(d != nullptr && steps > 0));
        return CommandResult::success(Value(std::move(out)));
    });
}
// Diffusion profile assets (profiles/<name>.diffusion.json): create, inspect and edit validated against DiffusionProfile.
CommandResult diffusion_new(Session& s, const CommandArgs& a) {
    renderer::link_skin_types();
    const std::string path = a.str("path");
    if (path.empty() || !path.ends_with(".diffusion.json") || path.find("..") != std::string::npos)
        return CommandResult::fail("path must name a .diffusion.json file below assets");
    renderer::DiffusionProfile prof;
    Value doc = prof.to_json();
    for (const char* k : {"scatter_color", "scatter_distance", "transmission_tint", "thickness_remap"}) {
        if (const Value* v = a.get(k); v != nullptr && !v->is_null()) doc.set(k, *v);
    }
    std::string error;
    if (!prof.from_json(doc, error)) return CommandResult::fail(error);
    EditStep step(s, "New Diffusion Profile");
    if (!step.write_new("assets/" + path, prof.to_canonical_json(), error) || !step.done(error))
        return CommandResult::fail(error.empty() ? "cannot write " + path : error);
    s.touch("assets");
    Object o;
    o.emplace_back("path", Value(path));
    o.emplace_back("schema", Value("DiffusionProfile"));
    o.emplace_back("properties", prof.to_json());
    return CommandResult::success(Value(std::move(o)));
}
CommandResult diffusion_get(Session& s, const CommandArgs& a) {
    renderer::link_skin_types();
    const std::string path = a.str("path");
    std::string text, error;
    std::optional<core::ContentHash> read_as;
    core::json::ParseError perr;
    Value doc;
    if (path.empty() || !read_guarded_file(s, "assets/" + path, text, read_as, error) || !read_as.has_value()) return CommandResult::fail("cannot read diffusion profile " + path);
    if (!core::json::parse(text, doc, perr)) return CommandResult::fail("diffusion profile " + path + " is not JSON");
    renderer::DiffusionProfile prof;
    if (!prof.from_json(doc, error)) return CommandResult::fail(error);
    const schema::Type* type = schema::find_type("DiffusionProfile");
    Object o;
    o.emplace_back("path", Value(path));
    o.emplace_back("schema", Value("DiffusionProfile"));
    o.emplace_back("properties", type != nullptr ? schema::to_json(*type, &prof) : prof.to_json());
    return CommandResult::success(Value(std::move(o)));
}
CommandResult diffusion_set(Session& s, const CommandArgs& a) {
    renderer::link_skin_types();
    const Value* value = a.get("value");
    if (value == nullptr) return CommandResult::fail("value missing");
    const std::string path = a.str("path"), field = a.str("field");
    std::string text, error;
    std::optional<core::ContentHash> read_as;
    core::json::ParseError perr;
    Value doc;
    if (path.empty() || !read_guarded_file(s, "assets/" + path, text, read_as, error) || !read_as.has_value()) return CommandResult::fail("cannot read diffusion profile " + path);
    if (!core::json::parse(text, doc, perr)) return CommandResult::fail("diffusion profile " + path + " is not JSON");
    renderer::DiffusionProfile prof;
    if (!prof.from_json(doc, error)) return CommandResult::fail(error);
    const schema::Type* type = schema::find_type("DiffusionProfile");
    if (type == nullptr) return CommandResult::fail("DiffusionProfile schema type is not registered");
    const std::string top = field.substr(0, field.find('.'));
    bool known = false;
    for (const schema::Field& f : type->fields) if (f.name == top) known = true;
    if (!known) return CommandResult::fail("DiffusionProfile has no field " + top);
    Value props = schema::to_json(*type, &prof);
    if (!set_dotted(props, field, *value)) return CommandResult::fail("no property at " + field);
    renderer::DiffusionProfile next;
    std::vector<schema::Issue> issues;
    const bool ok = schema::from_json(*type, props, &next, issues);
    for (const schema::Issue& i : issues) if (i.error) return CommandResult::fail(field + ": " + i.message);
    if (!ok) return CommandResult::fail(field + ": not accepted by DiffusionProfile");
    if (!next.validate(error)) return CommandResult::fail(field + ": " + error);
    EditStep step(s, "Set " + field + " of " + path, "diffusion " + path + " " + field);
    if (!step.write("assets/" + path, next.to_canonical_json(), read_as, error) || !step.done(error))
        return CommandResult::fail(error.empty() ? "cannot write " + path : error);
    const auto update = [&](renderer::Renderer* view) {
        if (view == nullptr || view->materials().known_diffusion_profile(path) == nullptr) return false;
        view->materials().bind_diffusion_profile(path, next, &view->textures());
        return true;
    };
    if (update(scene_view(s).renderer())) scene_view(s).redraw();
    if (player::Host* host = game_view(s).host(); host != nullptr && update(host->renderer())) game_view(s).redraw();
    s.touch("assets");
    Object o;
    o.emplace_back("path", Value(path));
    o.emplace_back("field", Value(field));
    o.emplace_back("value", *value);
    o.emplace_back("properties", schema::to_json(*type, &next));
    return CommandResult::success(Value(std::move(o)));
}
// What the import decided for each take of a model and why, from the intermediate.
Value model_takes(const assets::AssetRecord& r) {
    Array takes;
    std::vector<std::uint8_t> bytes;
    assets::Model m;
    if (r.imported && !r.intermediate_files.empty() && platform::read_file(platform::join(r.intermediate_dir, r.intermediate_files[0]), bytes) && assets::deserialize_model(bytes, m))
        for (const assets::ClipData& c : m.clips) {
            const auto sampling = animation::take_sampling(c);
            takes.emplace_back(Object{{"name", Value(c.name)}, {"loop", Value(c.settings.loop)}, {"cycle", Value(assets::take_is_cycle(m, c))}, {"decision", Value(c.decision.reason)},
                                      {"sample_rate", Value(static_cast<double>(sampling.rate))}, {"sample_rate_source", Value(animation::sample_rate_source_name(sampling.source))},
                                      {"root_travel", Value(c.settings.root_motion ? "root_motion" : "in_place")},
                                      {"travel_m", Value(Array{Value(static_cast<double>(c.decision.travel.x)), Value(static_cast<double>(c.decision.travel.y)), Value(static_cast<double>(c.decision.travel.z))})},
                                      {"travel_removed", Value(c.decision.travel_removed)}});
        }
    return Value(std::move(takes));
}
// asset.settings and asset.settings.set: the import settings of a manifest entry, checked by the importer's parser
CommandResult asset_settings(Session& s, const CommandArgs& a) {
    assets::Database* db = s.assets();
    if (db == nullptr) return CommandResult::fail("no asset database");
    const auto hold = s.asset_lock();
    const std::string path = a.str("path");
    const auto r = db->find_path(path);
    const auto manifest = db->manifest_snapshot();
    const assets::ManifestEntry* me = r != nullptr ? manifest->find(r->id) : nullptr;
    if (me == nullptr) return CommandResult::fail("no asset at " + path);
    Object o;
    o.emplace_back("path", Value(path));
    o.emplace_back("kind", Value(std::string(assets::kind_name(r->kind))));
    o.emplace_back("settings", me->settings.type() == core::json::Type::Object ? me->settings : Value(Object{}));
    if (r->kind == assets::Kind::Model) {
        // the model's effective settings (folder model.settings.json defaults plus the entry's own)
        assets::ModelImportSettings ms;
        std::string error;
        Object eff;
        if (assets::resolve_model_import_settings(db->assets_dir(), r->path, &me->settings, ms, nullptr, error)) assets::write_model_import_settings(ms, eff);
        o.emplace_back("model", Value(std::move(eff)));
        // the import's rig check of a skinned model (manual 32, "Rig check")
        const Value* const rig = r->metadata.find("rig");
        return answer_beside(s, a, "Read " + std::string(platform::file_name(path)), [r, o = std::move(o), rig = rig != nullptr && rig->type() == core::json::Type::Object ? *rig : Value()]() mutable {
            o.emplace_back("takes", model_takes(*r));
            if (!rig.is_null()) o.emplace_back("rig", std::move(rig));
            return CommandResult::success(Value(std::move(o)));
        });
    } else if (r->kind == assets::Kind::Texture) {
        // the texture's effective settings: the defaults with the entry's keys over them
        const Value set = assets::texture_effective_settings(&me->settings);
        assets::TextureFormatSettings format;
        std::string error;
        (void)assets::parse_format_settings(set, format, error);
        Object eff;
        const Value* image = r->metadata.find("format");
        const bool floating = image && image->type() == core::json::Type::String && image->as_string() == "rgba32f";
        const auto colour = assets::texture_colour(r->path, set, floating);
        eff.emplace_back("role", Value(assets::role_name(colour.role)));
        eff.emplace_back("srgb", Value(colour.srgb));
        eff.emplace_back("sprite_mode", Value(assets::sprite_mode_name(assets::sprite_mode_of(&set))));
        eff.emplace_back("alpha_source", set.find("alpha_source") ? *set.find("alpha_source") : Value("input"));
        eff.emplace_back("alpha_map", set.find("alpha_map") ? *set.find("alpha_map") : Value(""));
        if (colour.role == assets::TextureRole::Normal) eff.emplace_back("normal_green", set.find("normal_green") ? *set.find("normal_green") : Value("up"));
        eff.emplace_back("platforms", set.find("platforms") ? *set.find("platforms") : Value(Object{}));
        eff.emplace_back("cube_mapping", set.find("cube_mapping") != nullptr ? *set.find("cube_mapping") : Value("none"));
        eff.emplace_back("max_size", Value(static_cast<std::int64_t>(format.all.max_size)));
        eff.emplace_back("compression", Value(std::string(assets::texture_compression_name(format.all.compression))));
        assets::SamplerSettings ss;
        assets::MipSettings mips;
        if (assets::parse_sampler_settings(set, ss, error)) assets::write_sampler_settings(ss, eff, true);
        if (assets::parse_mip_settings(set, mips, error)) assets::write_mip_settings(mips, eff, true);
        o.emplace_back("texture", Value(std::move(eff)));
    }
    return CommandResult::success(Value(std::move(o)));
}

// The report and settings come from the same completed import.
CommandResult asset_report(Session& s, const CommandArgs& a) {
    assets::Database* db = s.assets();
    if (db == nullptr) return CommandResult::fail("no asset database");
    const auto hold = s.asset_lock();
    const std::string path = a.str("path", s.asset_selection);
    const auto r = db->find_path(path);
    if (r == nullptr) return CommandResult::fail("no asset at " + path);
    Array issues;
    for (const assets::Issue& i : db->issues()) if (i.id == r->id) issues.emplace_back(i.reason);
    const auto answer = [r, issues = std::move(issues)](const Value* report) {
        Object o;
        o.emplace_back("path", Value(r->path));
        o.emplace_back("kind", Value(std::string(assets::kind_name(r->kind))));
        o.emplace_back("imported", Value(r->imported));
        if (report != nullptr) {
            for (const auto& [key, value] : report->as_object()) o.emplace_back(key, value);
            for (const char* key : {"declared", "applied", "textures", "reversed_meshes"})
                if (const Value* value = r->metadata.find(key)) o.emplace_back(key, *value);
        }
        o.emplace_back("issues", Value(issues));
        return CommandResult::success(Value(std::move(o)));
    };
    if (r->kind != assets::Kind::Model || !r->imported) return answer(nullptr);
    if (const Value* report = r->metadata.find("report")) return answer(report);
    // Voxel models and older packages carry the intermediate alone.
    return answer_beside(s, a, "Read " + std::string(platform::file_name(path)), [r, path, answer] {
        assets::Model model;
        std::vector<std::uint8_t> bytes;
        if (r->intermediate_files.empty() || !platform::read_file(platform::join(r->intermediate_dir, r->intermediate_files[0]), bytes) ||
            !assets::deserialize_model(bytes, model)) return CommandResult::fail("cannot read the imported model at " + path);
        const Value computed = assets::model_report(model);
        return answer(&computed);
    });
}
CommandResult asset_settings_set(Session& s, const CommandArgs& a) {
    const Value* value = a.get("value");
    if (value == nullptr) return CommandResult::fail("value missing");
    assets::Database* db = s.assets();
    if (db == nullptr) return CommandResult::fail("no asset database");
    if (a.str("field") == "impostor") {
        // the setting goes with the prefabs made from the model
        const std::string to = value->type() == core::json::Type::String ? value->as_string() : std::string();
        if (to != "off" && to != "whole") return CommandResult::fail("impostor: off or whole");
        const auto model = db->find_path(a.str("path"));
        if (model == nullptr || model->kind != assets::Kind::Model) return CommandResult::fail("no model at " + a.str("path"));
        return switch_impostors(s, ImpostorPlace{model->path, {}}, to == "whole", std::nullopt);
    }
    const auto hold = s.asset_lock();
    const std::string path = a.str("path"), field = a.str("field");
    const auto r = db->find_path(path);
    const auto manifest = db->manifest_snapshot();
    const assets::ManifestEntry* me = r != nullptr && manifest ? manifest->find(r->id) : nullptr;
    if (me == nullptr) return CommandResult::fail("no asset at " + path);
    if (field.empty()) return CommandResult::fail("field missing");
    Value next = me->settings.type() == core::json::Type::Object ? me->settings : Value(Object{});
    std::string key = field;
    if (r->kind == assets::Kind::Model && field.starts_with("clips.") && field.size() > 6) {
        // one take: its keys merged into that take's settings, a null takes one away, the other takes kept
        if (value->type() != core::json::Type::Object) return CommandResult::fail(field + ": the value is an object of the take's settings");
        Value clips = next.find("clips") != nullptr && next.find("clips")->type() == core::json::Type::Object ? *next.find("clips") : Value(Object{});
        const std::string take = field.substr(6);
        Value one = clips.find(take) != nullptr && clips.find(take)->type() == core::json::Type::Object ? *clips.find(take) : Value(Object{});
        for (const auto& [k, v] : value->as_object()) if (v.type() == core::json::Type::Null) (void)one.erase(k); else one.set(k, v);
        clips.set(take, one);
        next.set("clips", clips);
        key = "clips";
    } else next.set(field, *value);
    std::string error;
    bool ok = false;
    if (r->kind == assets::Kind::Model) {
        static constexpr std::string_view kKeys[] = {"generate_lods", "faces", "normals", "normal_weighting", "smoothing", "smoothing_angle", "tangents", "scale_factor", "unit", "axes", "rig", "contacts", "sample_rate", "textures", "texture_remap", "clips"};
        assets::ModelImportSettings ms;
        ok = std::ranges::find(kKeys, std::string_view(key)) != std::end(kKeys) ? assets::parse_model_import_settings(next, ms, error) : (error = "a model has no import setting " + field, false);
    } else if (r->kind == assets::Kind::Texture) {
        ok = assets::validate_texture_setting(*db, *r, field, next, error);
    } else if (r->kind == assets::Kind::Audio) {
        // the role (none or impulse_response) and an impulse response's derive settings
        if (key == "role") {
            const bool none = value->type() == core::json::Type::Null || (value->type() == core::json::Type::String && value->as_string() == "none");
            if (none) (void)next.erase("role");
            ok = none || (value->type() == core::json::Type::String && value->as_string() == "impulse_response");
            if (!ok) error = "an audio asset's role is none or impulse_response";
        } else if (key == "length_seconds") {
            ok = value->is_number() && std::isfinite(value->as_double()) && value->as_double() >= 0 && value->as_double() <= 60;
            if (!ok) error = "length_seconds is 0 (the whole file) to 60";
        } else if (key == "trim" || key == "normalize" || key == "keep_in_memory") {
            ok = value->type() == core::json::Type::Bool;
            if (!ok) error = key + " is true or false";
        } else error = "an audio asset has no import setting " + field + " this command sets (role, length_seconds, trim, normalize, keep_in_memory)";
    } else error = std::string(assets::kind_name(r->kind)) + " assets have no import settings this command sets";
    if (!ok) return CommandResult::fail(field + ": " + error);
    EditStep step(s, "Set " + field + " of " + path, "import " + path + " " + field);
    if (!step.import_settings(r->id, error)) return CommandResult::fail(error);
    if (!db->set_entry_settings(r->id, std::move(next))) return CommandResult::fail("no asset at " + path);
    if (!step.done(error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("path", Value(path));
    o.emplace_back("field", Value(field));
    o.emplace_back("value", *value);
    return import_again(s, {path}, CommandResult::success(Value(std::move(o))), [path, texture = r->kind == assets::Kind::Texture](Session& in, CommandResult& out) {
        if (!texture || in.assets() == nullptr) return;
        if (const auto current = in.assets()->find_path(path); current != nullptr && !current->error.empty()) out.value.set("issue", Value(current->error));
    });
}
CommandResult asset_why(Session& s, const CommandArgs& a) {
    assets::Database* db = s.assets();
    if (db == nullptr) return CommandResult::fail("no asset database");
    const assets::AssetId id = assets::AssetId::parse(a.str("id"));
    if (!id.valid()) return CommandResult::fail("invalid asset id (expected 16 hex digits)");
    const auto hold = s.asset_lock();
    const std::vector<assets::AssetReference> refs = assets::find_asset_references(*db, id);
    Array list;
    for (const assets::AssetReference& r : refs) {
        Object entry;
        entry.emplace_back("kind", Value(r.kind));
        entry.emplace_back("file", Value(r.file));
        entry.emplace_back("location", Value(r.location));
        list.emplace_back(Value(std::move(entry)));
    }
    Object o;
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("count", Value(static_cast<std::int64_t>(refs.size())));
    o.emplace_back("references", Value(std::move(list)));
    return CommandResult::success(Value(std::move(o)));
}
// What cache.clear takes: the derived data, the Project window's pictures and what the builds keep for the next one.
struct CacheClear {
    std::string derived, pictures, builds;
    assets::DerivationCache::Cleared cleared;
};
void clear_caches(CacheClear& c) {
    const std::string beside[] = {c.pictures, c.builds};
    c.cleared = assets::DerivationCache(c.derived, std::string_view{}, 0).clear(beside);  // a handle of its own: the session's stays free for the frame
}
CommandResult cleared_answer(const CacheClear& c) {
    if (c.cleared.held) return CommandResult::fail("a build or a running game holds the project's derived data: clear the cache when it has ended");
    return CommandResult::success(Value(Object{{"files", Value(c.cleared.entries)}, {"bytes", Value(c.cleared.bytes)}, {"left", Value(c.cleared.left)}}));
}
CommandResult cache_clear(Session& s, const CommandArgs&) {
    if (s.clearing_cache()) return CommandResult::fail("the project cache is being cleared already");
    if (std::string why = play_blocked(s); !why.empty()) return CommandResult::fail(s.playing() ? std::string("play mode uses the derived data: play.stop first") : std::move(why));
    std::string error;
    if (std::string target; s.project()->cache_outside(target)) return CommandResult::fail("the project's cache folder is a link to " + target + ", outside the project: clear it there");
    const auto c = std::make_shared<CacheClear>();
    if (!s.cache_file("derived", c->derived, error) || !s.cache_file("thumbnails", c->pictures, error) || !s.cache_file("build", c->builds, error)) return CommandResult::fail(error);
    if (s.ask_clear_cache && !s.asks_nobody() && !s.ask_clear_cache("This deletes the project's derived data (cache/derived), the pictures of the Project window (cache/thumbnails) and what builds keep for the next one (cache/build). There is no undo.\n\nScenes, assets and settings stay. All of it is made again when it is needed, so the next opening of the project, the next Play and the next build take longer once."))
        return CommandResult::fail("cancelled, nothing was deleted");
    const auto tell = [](Session& to, const CacheClear& done) {
        char text[160];
        std::snprintf(text, sizeof text, "project cache cleared: %llu files, %.1f MB; what is needed again is made again", static_cast<unsigned long long>(done.cleared.entries), static_cast<double>(done.cleared.bytes) / (1024.0 * 1024.0));
        const CommandResult r = cleared_answer(done);
        to.log(r.ok ? core::Severity::Info : core::Severity::Warning, "assets", r.ok ? std::string(text) : "the project cache stays: " + r.error);
    };
    if (!s.frame_loop) {
        clear_caches(*c);
        tell(s, *c);
        return cleared_answer(*c);
    }
    const auto ended = std::make_shared<bool>(false);
    if (!s.start_cache_clear([c] { clear_caches(*c); }, [c, ended, tell](Session& to) { tell(to, *c); *ended = true; }, error)) return CommandResult::fail(error);
    CommandResult r = CommandResult::success(Value(Object{{"clearing", Value(true)}}));
    r.later = [c, ended](Session&, CommandResult& out) {
        if (!*ended) return false;
        out = cleared_answer(*c);
        return true;
    };
    return r;
}
// How many imports have failed and can run again: asset.scan with `failed` says it before the walk reads them.
std::size_t failed_imports(Session& s) {
    const auto hold = s.asset_lock();
    std::size_t failed = 0;
    for (const assets::AssetRecord& r : s.assets()->records()) if (!r.imported && !r.in_flight && !r.error.empty() && assets::importer_for(r.path) != nullptr) ++failed;
    s.log(core::Severity::Info, "assets", failed == 0 ? std::string("no import has failed: reading the folder") : "importing again after a failure: " + std::to_string(failed));
    return failed;
}
// asset.scan lists new sources into the session's database and saves the manifest: the Assets panel's Rescan, and with `failed` the Console's retry
CommandResult asset_scan(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    if (!s.files_running().empty()) return s.saves_beside() ? in_turn(s, "asset.scan", a) : CommandResult::fail(s.files_refusal(": scan when it is done"));
    const auto answer_of = [](const Session::AssetScan& r) {
        if (!r.error.empty()) return CommandResult::fail(r.error);
        if (!r.unreadable.empty()) {
            std::string names;
            for (const std::string& u : r.unreadable) names += (names.empty() ? "" : ", ") + u;
            return CommandResult::fail("the scan could not read " + names + "; the readable sources are listed (" + std::to_string(r.after - r.before) + " new) and the manifest is saved: run it again, make them readable or name them in assets/.ignore");
        }
        Object o;
        o.emplace_back("assets", Value(static_cast<std::int64_t>(r.records)));
        o.emplace_back("listed", Value(static_cast<std::int64_t>(r.after - r.before)));
        o.emplace_back("manifest_entries", Value(static_cast<std::int64_t>(r.after)));
        // references to an id a record gave up for its manifest entry's, as jage assets scan names them
        Array issues;
        for (const std::string& text : r.stale) issues.emplace_back(text);
        o.emplace_back("stale_references", Value(std::move(issues)));
        return CommandResult::success(Value(std::move(o)));
    };
    const bool failed = a.flag("failed") && failed_imports(s) != 0;
    // in a window the retry asks on the scan's own jobs, for the person as for a client
    if (s.rescans_beside()) {
        const auto answer = std::make_shared<std::optional<CommandResult>>();
        s.scan_beside([answer, answer_of, tell = !s.unattended()](Session& to, const Session::AssetScan& r) {
            *answer = answer_of(r);
            if (tell && !(*answer)->ok) to.log(core::Severity::Warning, "assets", (*answer)->error);
        }, failed);
        CommandResult r = CommandResult::success(Value(Object{{"scanning", Value(true)}}));
        r.later = [answer](Session&, CommandResult& out) {
            if (!answer->has_value()) return false;
            out = **answer;
            return true;
        };
        return r;
    }
    Session::AssetScan r;
    {
        assets::Database* db = s.assets();
        const auto hold = s.asset_lock();
        const bool started = jobs::started();
        if (!started) jobs::start();
        r.before = db->manifest_snapshot()->entries().size();
        if (failed) {
            std::vector<assets::AssetId> again;
            for (const assets::AssetRecord& x : db->records()) if (!x.imported && !x.in_flight && !x.error.empty() && assets::importer_for(x.path) != nullptr) again.push_back(x.id);
            for (const assets::AssetId id : again) db->retry(id);
        }
        db->scan();
        for (const assets::StaleReference& stale : assets::stale_references(*db)) r.stale.push_back(assets::stale_reference_text(stale));
        r.after = db->manifest_snapshot()->entries().size();
        r.records = db->records().size();
        r.unreadable = db->unlisted_sources();
        if (!db->save()) r.error = "cannot write the asset manifest";
        if (!started) jobs::stop();
    }
    s.take_asset_events();  // no pass of a watcher comes for them here
    if (r.error.empty()) s.touch("assets");
    return answer_of(r);
}
// The sources another process wrote are listed and saved, beside the frames where a window has them.
void rescan_sources(Session& s) {
    if (s.assets() == nullptr) return;
    if (s.rescans_beside()) {
        s.scan_beside([](Session& to, const Session::AssetScan& r) { if (!r.error.empty()) to.log(core::Severity::Warning, "assets", r.error); });
        return;
    }
    const auto hold = s.asset_lock();
    s.assets()->scan();
    (void)s.assets()->save();
}
// A bake with a frame loop runs as a child beside it: the status bar shows its progress, its Cancel stops it at its next safe point.
bool bakes_beside_the_frame(Session& s, const CommandArgs& a, const std::string& title, std::vector<std::string> args, CommandResult& out, bool writes_sources = false) {
    if (!s.frame_loop || a.flag("wait")) return false;
    std::string program, error;
    if (!s.tool_program(program, error)) return false;
    platform::OperationStop stop;
    stop.close_records = true;
    out = start_operation(s, platform::OperationDesc{title, platform::ProgramClass::Engine, std::move(program), std::move(args), "bake"}, false, [title, project = s.project_folder(), writes_sources](Session& session, const platform::OperationState& o) {
        if (writes_sources && session.project_folder() == project) rescan_sources(session);  // a cancelled one has written some
        if (o.stage == platform::OperationState::Stage::Succeeded) { session.log(core::Severity::Info, "bake", title + ": done in " + std::to_string(core::saturate_cast<int>(std::floor(std::max(0.0, o.seconds) + 0.5))) + " s"); session.touch("assets"); }
        else if (o.cancel_asked) session.log(core::Severity::Info, "bake", title + ": cancelled");
        else session.log(core::Severity::Error, "bake", title + ": " + o.error);
    }, stop);
    return true;
}
// The same tool with its report as the answer: a child in a window, where the answer comes when it ended, else in this process.
CommandResult cli_answer(Session& s, const CommandArgs& a, const std::string& title, std::string_view command, std::vector<std::string> args, std::function<CommandResult(Session&, int)> read) {
    std::string program, error;
    if (!s.saves_beside() || !s.tool_program(program, error)) {
        const std::vector<std::string_view> views(args.begin(), args.end());
        return read(s, core::find_command(command)->fn(views));
    }
    args.insert(args.begin(), std::string(command));
    struct Child { bool started = false, over = false; int code = -1; std::string error; };
    const auto child = std::make_shared<Child>();
    return in_steps(s, a, [child, title, program, args = std::move(args), read = std::move(read)](Session& to) -> std::optional<CommandResult> {
        if (!std::exchange(child->started, true)) {
            platform::OperationStop stop;
            stop.close_records = true;
            const CommandResult r = start_operation(to, platform::OperationDesc{title, platform::ProgramClass::Engine, program, args, "bake"}, false, [child](Session&, const platform::OperationState& o) {
                child->over = true;
                child->code = o.exit_code;
                if (o.cancel_asked) child->error = "cancelled";
            }, stop);
            if (!r.ok) return r;
        }
        if (!child->over) return std::nullopt;
        return child->error.empty() ? read(to, child->code) : CommandResult::fail(title + ": " + child->error);
    });
}
// What a bake reads must be in the manifest, on disk as well; then `rest`.
CommandResult listed_first(Session& s, const CommandArgs& a, std::function<CommandResult(Session&)> rest) {
    return saved_first(s, a.command, a, {}, true, [a, rest = std::move(rest)](Session& saved) {
        return answer_beside(saved, a, "Look for files the project does not list", [db = saved.assets()] {
            const std::string refusal = db != nullptr ? assets::unlisted_refusal(*db) : std::string();
            return refusal.empty() ? CommandResult::success() : CommandResult::fail(refusal);
        }, [rest](Session& to, CommandResult r) { return r.ok ? rest(to) : r; });
    });
}
// The bakes read the saved scene: unsaved edits are refused, those a running save writes once it has not.
CommandResult scene_listed_first(Session& s, const CommandArgs& a, const std::string& scene, std::function<CommandResult(Session&)> rest) {
    const auto refusal = [scene](Session& at) {
        const OpenDocument* const d = at.document(scene);
        return d != nullptr && d->dirty && !at.saving(scene) ? "scene " + scene + " has unsaved changes; the bake reads the saved scene (scene.save first)" : std::string();
    };
    if (std::string why = refusal(s); !why.empty()) return CommandResult::fail(std::move(why));
    return listed_first(s, a, [refusal, rest = std::move(rest)](Session& to) {
        std::string why = refusal(to);
        return why.empty() ? rest(to) : CommandResult::fail(std::move(why));
    });
}
enum class ImpostorMode { Bake, Inspect, Capture };
CommandResult impostor_tool(Session& s, const CommandArgs& a, ImpostorMode mode, const std::string& scene) {
    const std::string project = s.project_folder();
    const bool inspect = mode == ImpostorMode::Inspect;
    const bool capture = mode == ImpostorMode::Capture;
    const char* sub = inspect ? "inspect" : capture ? "capture" : "bake";
    std::string report, out, error;
    if (!s.cache_file("impostors/" + scene + "." + sub + ".json", report, error) || !s.cache_file("impostors/" + scene, out, error)) return CommandResult::fail(error);
    if (inspect) {
        if (const std::string given = a.str("out"); !given.empty()) {
            std::string resolve_error;
            if (!project_file(s, given, out, resolve_error)) return CommandResult::fail(resolve_error);
        }
    }
    const bool write_capture = capture && a.flag("write", true);
    std::vector<std::string> args = {sub, project, scene, "--report", report};
    if (inspect) { args.emplace_back("--out"); args.push_back(out); }
    if (write_capture) args.emplace_back("--write");
    if (!a.str("profile").empty()) { args.emplace_back("--profile"); args.push_back(a.str("profile")); }
    if (!a.str("entity").empty()) { args.emplace_back("--entity"); args.push_back(a.str("entity")); }
    (void)platform::remove_file(report);
    std::vector<std::string> child{"impostor"};
    child.insert(child.end(), args.begin(), args.end());
    const char* const verb = inspect ? "Inspect" : capture ? "Capture" : "Bake";
    if (CommandResult beside = CommandResult::success(); bakes_beside_the_frame(s, a, verb + (" impostors of " + scene), std::move(child), beside, write_capture)) {
        if (inspect && beside.ok) beside.value.set("out", Value(out));
        return beside;
    }
    const std::string title = (inspect ? "Inspect impostors of " : capture ? "Capture impostors of " : "Bake impostors of ") + scene;
    return cli_answer(s, a, title, "impostor", args, [report, sub = std::string(sub), inspect, out, write_capture](Session& to, int code) {
        std::string text;
        Value entries;
        core::json::ParseError perr;
        if (!platform::read_text(report, text) || !core::json::parse(text, entries, perr)) return CommandResult::fail("jage impostor " + sub + " exited with " + std::to_string(code) + " and wrote no report");
        Object o;
        o.emplace_back("exit_code", Value(static_cast<std::int64_t>(code)));
        o.emplace_back("impostors", entries);
        if (inspect) o.emplace_back("out", Value(out));
        if (code != 0) return CommandResult::fail("jage impostor " + sub + " exited with " + std::to_string(code) + ": " + core::json::write(Value(std::move(o))));
        if (write_capture) rescan_sources(to);
        to.touch("assets");
        return CommandResult::success(Value(std::move(o)));
    });
}
// impostor.bake, .inspect and .capture run `jage impostor` on the saved scene; unsaved edits are refused.
CommandResult impostor_run(Session& s, const CommandArgs& a, ImpostorMode mode) {
    const core::Command* cli = core::find_command("impostor");
    if (cli == nullptr) return CommandResult::fail("the impostor command is not part of this binary (the renderer registers it)");
    std::string scene = a.str("scene");
    if (scene.empty() && s.active() != nullptr) scene = s.active()->name;
    if (scene.empty()) return CommandResult::fail("no scene: name one or open it");
    return scene_listed_first(s, a, scene, [a, mode, scene](Session& to) { return impostor_tool(to, a, mode, scene); });
}
CommandResult hlod_tool(Session& s, const CommandArgs& a, const std::string& scene) {
    const std::string project = s.project_folder();
    std::string report, error;
    if (!s.cache_file("hlod/" + scene + ".bake.json", report, error)) return CommandResult::fail(error);
    std::vector<std::string> args = {"bake", project, scene, "--report", report};
    if (!a.str("profile").empty()) { args.emplace_back("--profile"); args.push_back(a.str("profile")); }
    (void)platform::remove_file(report);
    std::vector<std::string> child{"hlod"};
    child.insert(child.end(), args.begin(), args.end());
    if (CommandResult beside = CommandResult::success(); bakes_beside_the_frame(s, a, "Bake far-field proxies of " + scene, std::move(child), beside)) return beside;
    return cli_answer(s, a, "Bake far-field proxies of " + scene, "hlod", args, [report](Session& to, int code) {
        std::string text;
        Value bake;
        core::json::ParseError perr;
        if (!platform::read_text(report, text) || !core::json::parse(text, bake, perr)) return CommandResult::fail("jage hlod bake exited with " + std::to_string(code) + " and wrote no report");
        if (code != 0) return CommandResult::fail("jage hlod bake exited with " + std::to_string(code) + ": " + core::json::write(bake));
        to.touch("assets");
        return CommandResult::success(std::move(bake));
    });
}
// hlod.bake runs `jage hlod bake` on the saved scene: the far-field proxies of its static renderers, cells whose inputs changed
CommandResult hlod_bake(Session& s, const CommandArgs& a) {
    const core::Command* cli = core::find_command("hlod");
    if (cli == nullptr) return CommandResult::fail("the hlod command is not part of this binary (the renderer registers it)");
    std::string scene = a.str("scene");
    if (scene.empty() && s.active() != nullptr) scene = s.active()->name;
    if (scene.empty()) return CommandResult::fail("no scene: name one or open it");
    return scene_listed_first(s, a, scene, [a, scene](Session& to) { return hlod_tool(to, a, scene); });
}
CommandResult impostor_bake(Session& s, const CommandArgs& a) { return impostor_run(s, a, ImpostorMode::Bake); }
CommandResult impostor_inspect(Session& s, const CommandArgs& a) { return impostor_run(s, a, ImpostorMode::Inspect); }
CommandResult impostor_capture(Session& s, const CommandArgs& a) { return impostor_run(s, a, ImpostorMode::Capture); }
CommandResult texture_formats(Session&, const CommandArgs&) {
    return CommandResult::success(Value(Object{{"formats", renderer::texture_formats_json()}}));
}
CommandResult texture_inspect(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path", s.asset_selection);
    if ((!path.ends_with(".rendertexture.json") && !path.ends_with(".texture")) || !s.assets()) return CommandResult::fail("select a 2D texture or render texture asset");
    Value info;
    std::string error;
    if (!renderer::render_texture_info(s.assets()->checked_file(path), info, error)) return CommandResult::fail(error);
    s.clear_selection();
    s.inspected_material.clear();
    s.inspected_materials.clear();
    s.inspected_volume.clear();
    s.graph_choice.shown = false;
    s.inspected_content.clear();
    s.asset_selection = s.inspected_texture = path;
    s.inspected_texture_summary = info.find("summary")->as_string();
    s.touch("selection");
    return CommandResult::success(std::move(info));
}
CommandResult texture_draw_api(Session&, const CommandArgs&) { return CommandResult::success(renderer::texture_draw_api_json()); }
CommandResult texture_material_api(Session&, const CommandArgs&) { return CommandResult::success(renderer::material_draw_api_json()); }
}  // namespace

bool entities_copied(Session& s) { return clipboard(s) != nullptr; }
void link_splash_editor_commands() noexcept;  // splash_panel.cpp: splash.get, splash.set, splash.preview
void link_build_editor_commands() noexcept;  // build_panel.cpp: build.layout, build.run, build.estimate, build.ship
void link_shader_globals_commands() noexcept;  // shader_globals_commands.cpp: shader_globals.*
void link_localisation_editor_commands() noexcept;  // localisation_panel.cpp: loc.*
void link_audio_editor_commands() noexcept;   // audio_panel.cpp: audio.*
void link_blender_commands() noexcept;   // blender_commands.cpp: blender.open
void link_vegetation_editor_commands() noexcept;  // vegetation_editor_commands.cpp: vegetation.*, viewport.vegetation
void link_layout_commands() noexcept;    // layout_commands.cpp: layout.*, panel.maximise
void link_reflections_editor_commands() noexcept;  // reflections_editor_commands.cpp: viewport.reflections
void link_decal_editor_commands() noexcept;   // decal_commands.cpp: decal.scale, decal.crop, decal.pivot
void link_sprite_editor_commands() noexcept;  // sprite_commands.cpp: sprite.slice, sprite.rename, sprite.reset_size, sorting_layers.*
void link_sprite_atlas_editor_commands() noexcept;  // sprite_atlas_commands.cpp: sprite.atlas.create, sprite.atlas.include, sprite.pack
void link_csg_editor_commands() noexcept;     // csg_editor_commands.cpp: csg.*
void link_physics_editor_commands() noexcept; // physics_editor_commands.cpp: physics.*
void link_terrain_tool_commands() noexcept;  // terrain_tool_commands.cpp: tool.terrain, terrain.brush, terrain.cursor, terrain.drag
void link_terrain_editor_commands() noexcept;  // terrain_editor_commands.cpp: terrain.*
void link_terrain_copy_commands() noexcept;  // terrain_copy_commands.cpp: terrain.copy, .mode, .apply
void link_spline_editor_commands() noexcept;  // spline_editor_commands.cpp: spline.*
void link_scene_tool_commands() noexcept;  // scene_tool_commands.cpp: tool.scene, tool.stroke, tool.recipe, tool.preset
void link_object_brush_commands() noexcept;  // object_brush_commands.cpp: tool.paint, paint.*
void link_ar_editor_commands() noexcept;      // ar_editor_commands.cpp: ar.station.*, ar.stations
void link_water_editor_commands() noexcept;   // water_editor_commands.cpp: ocean.*, water.*, buoyant.*, weather.*, sky.*
void link_world_editor_commands() noexcept;   // world_commands.cpp: world.hash, world.determinism, world.snapshot, world.restore, world.fork
void link_project_setting_commands() noexcept;  // project_setting_commands.cpp: project.settings, project.set
void link_sim_editor_commands() noexcept;     // sim_editor_commands.cpp: sim.status, sim.configure, sim.step, sim.run, sim.pause, sim.speed
void link_geo_editor_commands() noexcept;     // geo_editor_commands.cpp: geo.convert, geo.inverse, geo.direct, geo.horizon, geo.los, geo.tile, geo.place, geo.origin
void link_run_editor_commands() noexcept;
void link_shadergraph_editor_commands() noexcept;  // shadergraph_panel.cpp: shadergraph.*
void link_animation_editor_commands() noexcept;  // animation_panels.cpp: anim.*
void link_net_editor_commands() noexcept;     // net_editor_commands.cpp: net.play, net.status, net.view, net.simulate, net.client, net.inspect
void link_animation_editor_commands() noexcept;  // animation_panels.cpp: anim.*
void link_script_editor_commands() noexcept;  // script_editor_commands.cpp: script.build, script.load, script.reload, script.unload, script.units
void link_tool_editor_commands() noexcept;  // tool_editor_commands.cpp: tools.list, tools.run, tools.menu
void link_debug_editor_commands() noexcept;   // debug_editor_commands.cpp: debug.targets
void link_helpers_commands() noexcept;       // helpers.cpp: view.helpers
void link_scene_2d_commands() noexcept;      // scene_2d_overlay.cpp: rect.size
void link_tile_palette_commands() noexcept;  // tile_palette.cpp: tile.*
void link_view_look_commands() noexcept;     // view_look.cpp: view.effects, view.brightness
void link_edit_marks_commands() noexcept;    // edit_marks.cpp: view.hide, view.lock and their kin
void link_game_view_commands() noexcept;     // game_view.cpp: game.*
void link_vfx_editor_commands() noexcept;     // vfx_panel.cpp: vfx.effects, vfx.add, vfx.module, vfx.preview, vfx.save, vfx.stats
void link_impostor_editor_commands() noexcept;  // impostor_commands.cpp: impostor.switch, impostor.preview
void link_model_editor_commands() noexcept;   // model_commands.cpp: model.place
void link_operation_editor_commands() noexcept;  // operation_commands.cpp: operation.*
void link_package_editor_commands() noexcept;  // packages_panel.cpp: package.*
void link_engine_part_commands() noexcept;  // engine_parts.cpp: engine.part.*
void link_device_editor_commands() noexcept;  // device_commands.cpp: device.list, build.and-run
void link_annotate_editor_commands() noexcept;  // annotate_commands.cpp: annotate.*
void link_navigation_editor_commands() noexcept;  // navigation_editor_commands.cpp: nav.*
void link_arrange_editor_commands() noexcept;   // arrange_commands.cpp: transform.align, transform.distribute, transform.align_to_view, view.to_selection
void link_aa_editor_commands() noexcept;
void link_sequence_render_commands() noexcept;
void link_sequence_editor_commands() noexcept;
void link_builtin_editor_commands() noexcept { link_scene_tool_commands(); link_object_brush_commands(); link_project_setting_commands(); platform::link_output_commands(); link_aa_editor_commands(); link_sequence_editor_commands(); link_sequence_render_commands(); link_helpers_commands(); link_scene_2d_commands(); link_tile_palette_commands(); link_view_look_commands(); link_annotate_editor_commands(); link_arrange_editor_commands(); link_terrain_editor_commands(); link_terrain_copy_commands(); link_terrain_tool_commands(); link_vegetation_editor_commands(); link_splash_editor_commands(); link_build_editor_commands(); link_shader_globals_commands(); link_localisation_editor_commands(); link_audio_editor_commands(); link_decal_editor_commands(); link_reflections_editor_commands(); link_sprite_editor_commands(); link_sprite_atlas_editor_commands(); link_blender_commands(); link_layout_commands(); link_csg_editor_commands(); link_physics_editor_commands(); link_navigation_editor_commands(); link_spline_editor_commands(); link_ar_editor_commands(); link_water_editor_commands(); link_world_editor_commands(); link_sim_editor_commands(); link_geo_editor_commands(); link_run_editor_commands(); link_shadergraph_editor_commands(); link_net_editor_commands(); link_vfx_editor_commands(); link_animation_editor_commands(); link_script_editor_commands(); link_tool_editor_commands(); link_debug_editor_commands(); link_game_view_commands(); link_edit_marks_commands(); link_model_editor_commands(); link_impostor_editor_commands(); link_operation_editor_commands(); link_package_editor_commands(); link_device_editor_commands(); link_engine_part_commands(); }
}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("project.open", "Open Project", "File", "Cmd+O", "opens a project folder; packages_left_out holds the reader's sentence when it opened without its packages; unsaved changes of the open project are asked about, without a window refused", kProjectOpen, &project_open, false, false, true, None);
JAGE_EDITOR_COMMAND("project.new", "New Project", "File", "Cmd+Shift+N", "creates a named project from a listed template or a template folder and opens it", kNewProject, &project_new, false, false, true, None);
JAGE_EDITOR_COMMAND("project.close", "Close Project", "File", "", "closes the project after saving the preferences; unsaved changes are asked about, without a window refused", kProjectCloses, &project_close, false, false, true, None);
JAGE_EDITOR_COMMAND("scene.new", "New Scene", "File", "Cmd+N", "creates and opens a scene (with a camera and a directional light unless camera_and_light is false) or an empty prefab", kNewScene, &scene_new, true, false, true, None);
JAGE_EDITOR_COMMAND("scene.open", "Open Scene", "File", "", "opens a scene document of the project", kSceneName, &scene_open, true, false, true, None);
JAGE_EDITOR_COMMAND("scene.save", "Save Scene", "File", "Cmd+S", "saves the active (or named) scene; refused when another program changed its files", kSceneSave, &scene_save, true, true, true, None);
JAGE_EDITOR_COMMAND("scene.save-all", "Save All", "File", "Cmd+Shift+S", "saves every dirty scene; refused when another program changed the files of one", kSaveAll, &scene_save_all, true, false, true, None);
JAGE_EDITOR_COMMAND("scene.empty_dead_names", "Empty Names of Deleted Objects", "Tools", "", "empties the fields of the open world, closed chunks included, that name an object nobody has, and in the open scene and the project's other scenes and prefabs the names of what this session deleted, once the scene of the delete is saved, in one undo step, right after a delete in the delete's own; a window lists them first and asks. What is in doubt stays and is counted with its reasons: a prefab that is missing, in a merge conflict or open with unsaved changes, a file that does not read. left lists the other files that stay as they are with the reason, among them each sequence with tracks on a binding without an object. A file that changes meanwhile, or an edit that may bring an object back, ends it without a change", kEmptyDeadNames, &scene_empty_dead_names, true, true, true, None);
JAGE_EDITOR_COMMAND("scene.close", "Close Scene", "File", "Cmd+W", "closes the active (or named) scene; unsaved changes are asked about, without a window refused", kSceneGoes, &scene_close, true, false, true, None);
JAGE_EDITOR_COMMAND("scene.reload", "Reload Scene", "File", "", "reads the active (or named) scene from its files again; an unsaved move to or from another open one is kept", kSceneReload, &scene_reload, true, true, true, None);
JAGE_EDITOR_COMMAND("project.recover", "Recover Unsaved Work", "File", "", "lists, brings back or sets aside the unsaved work of sessions that ended without saving, and opens a version that was kept when another replaced it", kRecover, &project_recover, true, false, false, None);
JAGE_EDITOR_COMMAND("scene.activate", "Activate Scene", "File", "", "makes an open scene the active one", kSceneName, &scene_activate, true, false, true, None);
JAGE_EDITOR_COMMAND("memory.show", "Editor Memory", "View", "", "the memory the editor holds in bytes, its peak, and the parts the engine names, largest first", kNone, &memory_show, false, false, false, None);
JAGE_EDITOR_COMMAND("scene.list", "List Scenes", "File", "", "lists the project's documents", kNone, &scene_list, true, false, false, None);
JAGE_EDITOR_COMMAND("scene.tree", "Scene Tree", "File", "", "the active scene's entities with components and hierarchy", kNone, &scene_tree, true, true, false, None);
JAGE_EDITOR_COMMAND("scene.validate", "Validate Scene", "File", "", "checks the active scene against the schema and registered validators, returning issues and details with their source", kNone, &scene_validate, true, true, false, None);
JAGE_EDITOR_COMMAND("scene.diff", "Diff Scene", "File", "", "semantic diff of the active scene against its saved file or a git ref", kDiff, &scene_diff, true, true, false, None);
JAGE_EDITOR_COMMAND("entity.create", "Create Entity", "Entity", "", "creates a bare entity without a Transform (pass transform=true to add one, or use object.create) and selects it", kCreate, &entity_create, true, true, true, None);
JAGE_EDITOR_COMMAND("entity.delete", "Delete", "Entity", "Delete", "deletes the given or selected entities with their subtrees; fields that named one of them are emptied in the same undo step, chunks of the open world that are not open included, and listed as emptied; not_reached lists chunks that did not open, not_whole documents that did not read whole, not_searched names a world open without its stream, whose closed chunks are left to scene.empty_dead_names, and hint says so. elsewhere lists what the project's other scenes and prefabs name of it (fields, which scene.empty_dead_names empties once the scene is saved) and what is left alone with the reason, among it each sequence with the tracks that lost their object; finished: false says that not every file was looked at", kEntities, &entity_delete, true, true, true, None);
JAGE_EDITOR_COMMAND("entity.rename", "Rename Entity", "Entity", "F2", "renames an entity", kRename, &entity_rename, true, true, true, None);
JAGE_EDITOR_COMMAND("entity.reparent", "Reparent Entity", "Entity", "", "moves an entity under a new parent, keeping its world pose unless keep_local", kReparent, &entity_reparent, true, true, true, None);
JAGE_EDITOR_COMMAND("entity.duplicate", "Duplicate", "Entity", "Cmd+D", "duplicates the selected (or given) entities' subtrees with fresh ids, remapping internal entity references to the copies, and selects the copies", kCopies, &entity_duplicate, true, true, true, None);
JAGE_EDITOR_COMMAND("entity.copy", "Copy", "Entity", "Cmd+C", "copies the selected (or given) entities' subtrees for entity.paste", kEntities, &entity_copy, true, true, false, None);
JAGE_EDITOR_COMMAND("entity.cut", "Cut", "Entity", "Cmd+X", "copies the selected (or given) entities' subtrees for entity.paste and deletes them as one undo step; answers as entity.delete does", kEntities, &entity_cut, true, true, true, None);
JAGE_EDITOR_COMMAND("entity.group", "Group", "Entity", "Cmd+G", "puts the selected (or given) entities under a new parent at the middle of what they draw, as one undo step; world positions and their order stay", kGroup, &entity_group, true, true, true, None);
JAGE_EDITOR_COMMAND("entity.to_scene", "Move to Scene", "Entity", "", "moves entities with their subtrees from one open scene into another as one undo step of the second; world positions stay (a row dragged into another scene)", kToScene, &entity_to_scene, true, true, true, None);
JAGE_EDITOR_COMMAND("entity.paste", "Paste", "Entity", "Cmd+V", "pastes the copied entities with fresh ids, remapping internal entity references to the copies, and selects them", kPaste, &entity_paste, true, true, true, None);
JAGE_EDITOR_COMMAND("entity.show", "Show Entity", "Entity", "", "the entity's components as JSON", kEntity, &entity_show, true, true, false, None);
JAGE_EDITOR_COMMAND("component.add", "Add Component", "Entity", "", "adds or replaces a component with schema defaults for missing fields", kComponent, &component_add, true, true, true, None);
JAGE_EDITOR_COMMAND("character.add", "Add Third-Person Character", "Character", "", "installs a capsule motor, input and locomotion modifiers on a character root", kCharacter, &add_character, true, true, true, None);
JAGE_EDITOR_COMMAND("character.volume", "Add Crouch or Climb Volume", "Character", "", "makes the entity a box that crouches a third-person character or lets it climb, or changes the fields given", kCharacterVolume, &character_volume, true, true, true, None);
JAGE_EDITOR_COMMAND("camera.rig", "Add Camera Rig", "Camera", "", "adds a virtual camera rig and optional camera modifiers as one undoable edit", kCameraRig, &camera_rig, true, true, true, None);
JAGE_EDITOR_COMMAND("material.get", "Material Properties", "Asset", "", "a material asset's shader, schema type, properties, textures, temporal response, reactive scale, whether the lying snow lies on it, and as issues the names its shader does not know", kMaterial, &material_get, true, false, false, None);
JAGE_EDITOR_COMMAND("material.inspect", "Inspect Material", "Asset", "", "shows one or more material assets in the Inspector with their properties and texture slots (the entity selection is cleared)", kMaterialInspect, &material_inspect, true, false, false, None);
JAGE_EDITOR_COMMAND("material.shaders", "Material Shaders", "Asset", "", "lists built-in material shaders and project shader graphs available to materials", kNone, &material_shaders, true, false, false, None);
JAGE_EDITOR_COMMAND("material.preview", "Preview Material", "Asset", "", "renders a studio-lit preview of a material on a sphere, cube or plane and optionally writes it as PNG", kMaterialPreview, &material_preview, true, false, false, None);
JAGE_EDITOR_COMMAND("material.set", "Set Material Property", "Asset", "", "sets a shader, tiling or offset (pair or .x/.y), declared keyword, texture slot, temporal_response, reactive_scale, lying_snow, rain_wetness or schema property on one material (path) or several (paths) as one undo step", kMaterialSet, &material_set, true, false, true, None);
JAGE_EDITOR_COMMAND("diffusion.new", "New Diffusion Profile", "Asset", "", "creates a diffusion profile asset (profiles/<name>.diffusion.json) with validated Burley defaults", kDiffusionNew, &diffusion_new, true, false, true, None);
JAGE_EDITOR_COMMAND("diffusion.get", "Diffusion Profile Properties", "Asset", "", "reads a diffusion profile asset and its schema properties", kDiffusionGet, &diffusion_get, true, false, false, None);
JAGE_EDITOR_COMMAND("diffusion.set", "Set Diffusion Profile Property", "Asset", "", "sets one property of a diffusion profile asset (checked against DiffusionProfile) and writes canonical JSON", kDiffusionSet, &diffusion_set, true, false, true, None);
JAGE_EDITOR_COMMAND("asset.settings", "Import Settings", "Asset", "", "an asset's import settings in the manifest (effective model or texture settings with defaults, plus a model's takes with sample_rate and sample_rate_source, and its rig check)", kAssetSettings, &asset_settings, true, false, false, None);
JAGE_EDITOR_COMMAND("asset.report", "Import Report", "Asset", "", "what a model's import made of the file: meshes with triangles, skins with bone counts, clips with length and key rate, world bounds in metres, the unit, axes and frame rate the file declared, the settings applied, each texture's resolved file or searched paths, and the asset's issues", kAssetReport, &asset_report, true, false, false, None);
JAGE_EDITOR_COMMAND("asset.settings.set", "Set Import Setting", "Asset", "", "sets one import setting of a model, texture or audio asset (checked by its importer), writes the manifest and imports the asset again", kAssetSettingsSet, &asset_settings_set, true, false, true, None);
JAGE_EDITOR_COMMAND("cache.clear", "Clear Project Cache", "Asset", "", "removes what the project derives and makes again by itself: the derived data, the Project window's pictures and what builds keep for the next one; imports, compiled C#, recovered work and pictures taken stay, as does every file outside cache/; refused in play mode and while a build or a game runs on the project", kNone, &cache_clear, true, false, false, None);
JAGE_EDITOR_COMMAND("asset.scan", "Rescan Assets", "Asset", "", "lists the sources new to the manifest with new ids, imports what changed and saves the manifest (jage assets scan, on the session's database)", kAssetScan, &asset_scan, true, false, true, None);
JAGE_EDITOR_COMMAND("asset.show", "Show Asset", "Asset", "", "shows an asset (a sub-asset's file) in the Project panel: opens its folder and selects it", kAssetShow, &asset_show, true, false, false, None);
JAGE_EDITOR_COMMAND("inspector.pickers", "List Field Picker Candidates", "Entity", "", "lists the valid typed picker candidates for an Inspector reference field", kInspectorPickers, &inspector_pickers, true, false, false, None);
JAGE_EDITOR_COMMAND("inspector.select_reference", "Select Referenced Object", "Entity", "", "selects the entity or reveals the asset referenced by an entity's field", kInspectorSelectRef, &inspector_select_reference, true, false, false, None);
JAGE_EDITOR_COMMAND("asset.why", "Asset References", "Asset", "", "lists every known reference to an asset id across the manifest, scenes, prefabs, JSON assets and binary or derived files", kAssetWhy, &asset_why, true, false, false, None);
JAGE_EDITOR_COMMAND("hlod.bake", "Bake Far-Field Proxies", "Asset", "", "bakes the far-field proxies of the scene's static renderers into scenes/<scene>/hlod, rebaking only cells whose inputs changed (jage hlod bake)", kHlod, &hlod_bake, true, false, false, None);
JAGE_EDITOR_COMMAND("impostor.bake", "Bake Impostors", "Asset", "", "derives the octahedral impostors of the scene's Impostor components through the derivation cache and reports their atlases (jage impostor bake)", kImpostor, &impostor_bake, true, false, false, None);
JAGE_EDITOR_COMMAND("impostor.capture", "Capture Impostors", "Asset", "", "captures shader-graph Impostor components on the GPU and writes assets/impostors/<bake key>.impcap (jage impostor capture)", kImpostorCapture, &impostor_capture, true, false, false, None);
JAGE_EDITOR_COMMAND("impostor.inspect", "Inspect Impostors", "Asset", "", "writes the impostors' albedo, normal, depth, surface and emission atlases as PNG with their metadata (jage impostor inspect)", kImpostor, &impostor_inspect, true, false, false, None);
JAGE_EDITOR_COMMAND("texture.formats", "Texture Formats", "View", "", "list runtime texture formats, channels and packed bytes per texel", kNone, &texture_formats, false, false, false, None);
JAGE_EDITOR_COMMAND("texture.inspect", "Inspect Render Texture", "Asset", "", "show the selected render texture size, format and target bytes in the Inspector", kAssetReport, &texture_inspect, true, false, false, None);
JAGE_EDITOR_COMMAND("texture.draw.api", "Texture Draw API", "View", "", "lists the draw-into-texture operations, blend modes, mask channels, ABI functions and C# surface", kNone, &texture_draw_api, false, false, false, None);
JAGE_EDITOR_COMMAND("texture.material.api", "Material Draw API", "View", "", "lists the material draws into textures (Blit with a material, a mesh into a texture), the main texture names, ABI functions and C# surface", kNone, &texture_material_api, false, false, false, None);
JAGE_EDITOR_COMMAND("component.remove", "Remove Component", "Entity", "", "removes a component", kRemoveComponent, &component_remove, true, true, true, None);
JAGE_EDITOR_COMMAND("component.types", "Component Types", "Entity", "", "lists the registered component types", kNone, &component_types, false, false, false, None);
JAGE_EDITOR_COMMAND("system.list", "System List", "Entity", "", "lists the declared systems with group, rate, order and the component types they read and write", kNone, &system_list, false, false, false, None);
JAGE_EDITOR_COMMAND("event.list", "Event List", "Entity", "", "lists the declared events with version, route and fields", kNone, &event_list, false, false, false, None);
JAGE_EDITOR_COMMAND("environment.get", "Get Scene Environment", "Scene", "", "reads the active scene or world environment with schema defaults", kNone, &environment_get, true, true, false, None);
JAGE_EDITOR_COMMAND("environment.set", "Set Scene Environment Field", "Scene", "", "sets one ambient, sky, reflection, fog or dynamic GI field of the active scene or world", kEnvironmentField, &environment_set, true, true, true, None);
JAGE_EDITOR_COMMAND("property.set", "Set Property", "Entity", "", "sets one field of a component (type checked)", kProperty, &property_set, true, true, true, None);
JAGE_EDITOR_COMMAND("selection.set", "Select", "Edit", "", "sets the selection", kSelect, &selection_set, true, true, true, None);
JAGE_EDITOR_COMMAND("selection.clear", "Deselect All", "Edit", "Escape", "clears the selection", kNone, &selection_clear, true, true, true, None);
JAGE_EDITOR_COMMAND("selection.all", "Select All", "Edit", "Cmd+A", "selects every entity", kNone, &selection_all, true, true, true, None);
JAGE_EDITOR_COMMAND("selection.get", "Selection", "Edit", "", "the current selection", kNone, &selection_get, true, true, false, None);
JAGE_EDITOR_COMMAND("edit.undo", "Undo", "Edit", "Cmd+Z", "undoes your last edit of the active scene, past later edits of others that touch nothing it touches; a file step made while no scene was open once the scene has none, or none is open", kAnySide, &edit_undo, true, false, true, None);
JAGE_EDITOR_COMMAND("edit.redo", "Redo", "Edit", "Cmd+Shift+Z", "redoes your last undone edit", kAnySide, &edit_redo, true, false, true, None);
JAGE_EDITOR_COMMAND("edit.undo_limit", "Undo Memory", "Edit", "", "what the undo steps may keep in memory and what they hold; over the limit the oldest go and the console says how many, the newest 100 always stay", kUndoLimit, &edit_undo_limit, false, false, false, None);
JAGE_EDITOR_COMMAND("prefab.instantiate", "Instantiate Prefab", "Entity", "", "places a prefab instance", kPrefab, &prefab_instantiate, true, true, true, None);
JAGE_EDITOR_COMMAND("profiler.recording", "Profiler Recording", "Window", "", "control recording and select, export or compare profiler intervals", kProfileRecording, &profile_recording, true, false, false, None);
JAGE_EDITOR_COMMAND("play.start", "Play", "Play", "Cmd+P", "starts play mode from the active scene; a project with C# below source/ compiles it first as an operation (unchanged code starts no compiler), and a compile error refuses Play with the compiler's lines; while the views' shaders are still compiled, in a window until unsaved edits are written, and in a project with C# while a debugger is attached, Play waits beside the frames", kPlayStart, &play_start, true, true, true, Runs);
JAGE_EDITOR_COMMAND("play.from_view", "Play From Scene View", "Play", "F5", "starts play mode as play.start does, with the main camera at the Scene view's camera, or the character it belongs to on the ground below it; with a position at that point; a game that places its player itself reads Application.StartPose; Stop gives the edited world back", kPlayFrom, &play_from_view, true, true, true, Runs);
JAGE_EDITOR_COMMAND("play.scene", "Play Scene", "Play", "", "opens a scene of the project, makes it the active one and starts play mode in it as play.start does; the scenes that are open stay open", kPlayScene, &play_scene, true, false, true, Runs);
JAGE_EDITOR_COMMAND("play.stop", "Stop", "Play", "Cmd+Shift+P", "stops play mode: the edits made in it (discarded says how many) go, the values marked by play.keep go into the scene as one undo step (kept says how many, not_kept which not and why); a Play that has not started yet is taken back", kNone, &play_stop, true, false, true, None);
JAGE_EDITOR_COMMAND("play.start_anyway", "Start Anyway", "Play", "", "a Play or a world shown by net.view whose ground does not load goes on without it: a character may fall", kNone, &play_start_anyway, true, false, true, Runs);
JAGE_EDITOR_COMMAND("play.pause", "Pause", "Play", "Cmd+Shift+Space", "pauses or resumes play mode (the clock stops stepping, presentation goes on)", kPlayPause, &play_pause, true, false, true, None);
JAGE_EDITOR_COMMAND("play.step", "Step", "Play", "Cmd+Alt+P", "pauses and advances the play-mode clock by one base step; while Play starts or ground still loads, waits_for says what the step waits for, and it is taken after that", kNone, &play_step, true, false, true, Runs);
JAGE_EDITOR_COMMAND("play.debug_code", "Debug Code", "Play", "", "toggles or sets whether Play, and the compiles for the Inspector, make Debug code of the project's C#: a debugger's breakpoints and local variables then work, and the game runs slower; off starts Release code; kept per project for this user, and a built game never holds Debug code", kDebugCode, &play_debug_code, true, false, false, Runs);
JAGE_EDITOR_COMMAND("play.status", "Play Status", "Play", "", "play mode state with the code Play starts (debug or release); while a Play waits for its compile the operation as compiling, while it waits for the shaders their count as preparing, while its edits are written saving as true, in a window the step of its start as starting, which also names a debugger that has to be detached first, and after a refused Play its refusal", kNone, &play_status, false, false, false, None);
JAGE_EDITOR_COMMAND("script.new", "New Script", "Script", "", "creates a C++ module, C# script or graph from a template", kScript, &script_new, true, false, true, None);
JAGE_EDITOR_COMMAND("script.open", "Open in Code Editor", "Script", "", "opens a file at a line, or a component's source, with the project in the user's code editor, detached", kOpen, &script_open, false, false, false, None);
JAGE_EDITOR_COMMAND("script.ide", "Code Editor", "Script", "", "the user's code editor, what it opens and the code editors installed; `ide` stores the choice", kIde, &script_ide, false, false, false, None);
JAGE_EDITOR_COMMAND("session.replay", "Replay Command Log", "Session", "", "replays a recorded command log", kReplay, &session_replay, false, false, false, None);
JAGE_EDITOR_COMMAND("session.log", "Record Commands", "Session", "", "starts or stops recording commands to a file", kLog, &session_log, false, false, false, None);
JAGE_EDITOR_COMMAND("session.status", "Session Status", "Session", "", "project, active scene, edits, dirty state, play mode", kNone, &session_status, false, false, false, None);
JAGE_EDITOR_COMMAND("view.pivot", "Toggle Tool Handle Position", "View", "Z", "the gizmo at the primary's pivot or the selection's centre", kPivot, &view_pivot, false, false, false, None);
JAGE_EDITOR_COMMAND("view.space", "Toggle Tool Handle Rotation", "View", "X", "gizmo axes and the rotate tool in world (global) or the primary's local space", kSpace, &view_space, false, false, false, None);
JAGE_EDITOR_COMMAND("tool.hand", "Hand Tool", "View", "Q", "a left drag in the viewport pans the camera; clicks do not select", kNone, &tool_hand, false, false, false, None);
JAGE_EDITOR_COMMAND("tool.select", "Select Tool", "View", "", "a left click selects, a drag does not change the scene", kNone, &tool_select, false, false, false, None);
JAGE_EDITOR_COMMAND("tool.move", "Move Tool", "View", "W", "the move gizmo: axis arrows, plane squares and the view-plane square at the handle position (gizmo.drag)", kNone, &tool_move, false, false, false, None);
JAGE_EDITOR_COMMAND("tool.rotate", "Rotate Tool", "View", "E", "the rotate gizmo: a ring per axis, the view ring and free rotation inside them (gizmo.drag)", kNone, &tool_rotate, false, false, false, None);
JAGE_EDITOR_COMMAND("tool.scale", "Scale Tool", "View", "R", "the scale gizmo: an axis handle each and uniform scale at the centre (gizmo.drag)", kNone, &tool_scale, false, false, false, None);
JAGE_EDITOR_COMMAND("tool.rect", "Rect Tool", "View", "T", "the rect gizmo: the selection's bounds in the axis plane facing the camera, edges and corners resize, inside moves, outside a corner rotates", kNone, &tool_rect, false, false, false, None);
JAGE_EDITOR_COMMAND("tool.transform", "Transform Tool", "View", "Y", "move arrows and planes, rotate rings and uniform scale in one gizmo", kNone, &tool_transform, false, false, false, None);
JAGE_EDITOR_COMMAND("view.snap", "Snapping", "View", "", "gizmo snapping: on or off, move (m), rotate (degrees), scale steps, and 2D pixel, cell and neighbour snapping; Command (Ctrl) during a drag inverts it", kSnap, &view_snap, false, false, false, None);
JAGE_EDITOR_COMMAND("view.overlays", "Overlays", "View", "", "the scene view's overlays on or off, or one overlay kind (tiles, lights_2d, occluders_2d, camera_2d, colliders_2d); off, a frame shows only what the game's renderer draws", kOverlays, &view_overlays, false, false, false, None);
JAGE_EDITOR_COMMAND("view.draw_mode", "Draw Mode", "View", "", "sets or queries the scene view draw mode (shaded, wireframe, shaded-wireframe, unlit, lighting, overdraw, normals, roughness, metallic, ao, motion, lod, mip, texel-density, shadow-cascades); does not change the game view", kDrawMode, &view_draw_mode, false, false, false, None);
JAGE_EDITOR_COMMAND("tool.get", "Scene Tools", "View", "", "the active tool, the handle position and the handle space", kNone, &tool_get, false, false, false, None);
JAGE_EDITOR_COMMAND("inspector.fold", "Fold Component", "View", "", "collapses or opens a component's foldout in the inspector", kFold, &inspector_fold, false, false, false, None);
JAGE_EDITOR_COMMAND("window.show", "Show Panel", "Window", "", "shows a panel (docks it when closed)", kPanel, &window_show, false, false, false, None);
JAGE_EDITOR_COMMAND("window.menu", "Open Menu", "Window", "", "opens a menu of the menu bar, or a submenu, over the layout", kMenu, &window_menu, false, false, false, None);
JAGE_EDITOR_COMMAND("window.undock", "Undock Panel", "Window", "", "moves a panel into its own window", kPanel, &window_undock, false, false, false, None);
JAGE_EDITOR_COMMAND("window.close", "Close Panel", "Window", "", "closes a panel", kPanel, &window_close, false, false, false, None);
JAGE_EDITOR_COMMAND("window.reset-layout", "Reset Layout", "Window", "", "restores the default layout", kNone, &window_reset, false, false, false, None);
JAGE_EDITOR_COMMAND("window.layout", "Layout", "Window", "", "the current dock layout as JSON", kNone, &window_layout, false, false, false, None);
JAGE_EDITOR_COMMAND("window.quit", "Quit", "Window", "Cmd+Q", "closes the editor as its window's close does: a windowed editor asks about unsaved changes, play mode stops first; an attached agent ends the editor it drives, refused with unsaved changes unless discard is set", kProjectCloses, &window_quit, false, false, false, None);
JAGE_EDITOR_COMMAND("help.commands", "All Commands", "Help", "", "lists every editor command with its shortcut and, for one that changes something, whether Undo takes it back and what comes back or why not", kNone, &help_commands, false, false, false, None);
