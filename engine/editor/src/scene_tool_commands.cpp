// tool.scene, tool.stroke, tool.recipe and tool.preset: the project's scene tools by command (manual 14, "Scene tools").
#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "scene_tool.hpp"
#include "scene_tool_presets.hpp"
#include "view_tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using scene::SceneToolPoint;

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
double wide(float v) { return static_cast<double>(v); }
Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }

bool read_vec(const Value* v, schema::Vec3& out) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 3) return false;
    float* const to[3] = {&out.x, &out.y, &out.z};
    for (std::size_t i = 0; i < 3; ++i) {
        const Value& n = v->as_array()[i];
        if (!n.is_number() || !std::isfinite(n.as_double()) || std::fabs(n.as_double()) > 1e7) return false;
        *to[i] = static_cast<float>(n.as_double());
    }
    return true;
}
bool in_range(double v, double low, double high) { return std::isfinite(v) && v >= low && v <= high; }

Value state_of(Session& s) {
    SceneTools& tools = scene_tools(s);
    const SceneTools::Tool* active = tools.active();
    Array list;
    for (const SceneTools::Tool& t : tools.list()) {
        Array presets;
        for (const std::string& name : scene_tool_presets(s, t.info.type)) presets.emplace_back(name);
        list.push_back(obj({{"tool", Value(t.info.type)}, {"title", Value(t.info.title)}, {"version", whole(t.info.version)}, {"problem", Value(t.info.problem)}, {"presets", Value(std::move(presets))}, {"settings", t.info.problem.empty() ? tools.settings(t) : Value(Object{})}}));
    }
    Array libraries;
    for (const ViewTool& t : view_tool_registry.all()) libraries.push_back(obj({{"tool", Value(std::string(t.id))}, {"title", Value(std::string(t.title))}}));
    const ViewTool* const library = view_tools(s).active();
    return obj({{"tools", Value(std::move(list))}, {"libraries", Value(std::move(libraries))}, {"active", Value(active != nullptr ? active->info.type : library != nullptr ? std::string(library->id) : std::string())}, {"radius", Value(wide(tools.brush.radius))}, {"density", Value(wide(tools.brush.density))},
                {"seed", whole(tools.brush.seed)}, {"erase", Value(tools.brush.erase)}, {"status", Value(tools.status())}, {"outdated", Value(tools.outdated())}});
}

CommandResult no_tools(Session& s) {
    return CommandResult::fail(s.edit_schemas().empty() ? "no scene tools: the project's scripts are not loaded (script.build)" : "the project's scripts hold no [SceneTool] class");
}

CommandResult tool_scene(Session& s, const CommandArgs& a) {
    SceneTools& tools = scene_tools(s);
    if (a.flag("list")) return CommandResult::success(state_of(s));
    if (const ViewTool* const library = tools.find(a.str("tool")) == nullptr ? ViewTools::find(a.str("tool")) : nullptr; library != nullptr) {
        view_tools(s).choose(*library);
        return CommandResult::success(state_of(s));
    }
    if (tools.list().empty()) return no_tools(s);
    SceneToolBrush next = tools.brush;
    const double radius = a.num("radius", wide(next.radius)), density = a.num("density", wide(next.density));
    if (!in_range(radius, 0.01, 64)) return CommandResult::fail("radius: 0.01 to 64 metres");
    if (!in_range(density, 0, 4)) return CommandResult::fail("density: 0 to 4");
    std::uint64_t seed = next.seed;
    std::string error;
    if (!a.whole("seed", next.seed, 0, 0xFFFFFFFFull, seed, error)) return CommandResult::fail(error);
    next.radius = static_cast<float>(radius);
    next.density = static_cast<float>(density);
    next.seed = static_cast<std::uint32_t>(seed);
    next.erase = a.flag("erase", next.erase);
    std::string name = a.str("tool");
    if (name.empty()) {
        if (const SceneTools::Tool* active = tools.active(); active != nullptr) name = active->info.type;
        else for (const SceneTools::Tool& t : tools.list()) if (t.info.problem.empty()) { name = t.info.type; break; }
        if (name.empty()) return CommandResult::fail(tools.list().front().info.title + " does not run: " + tools.list().front().info.problem);
    }
    if (!tools.choose(name, error)) return CommandResult::fail(error);
    tools.brush = next;
    return CommandResult::success(state_of(s));
}

// The tool a command names, else the one of the object, else the chosen one.
const SceneTools::Tool* tool_of(Session& s, const CommandArgs& a, scene::LocalId id, std::string& error) {
    SceneTools& tools = scene_tools(s);
    const std::string name = a.str("tool");
    const SceneTools::Tool* t = nullptr;
    if (!name.empty()) {
        t = tools.find(name);
        if (t == nullptr) { error = tools.list().empty() ? no_tools(s).error : "no scene tool " + name; return nullptr; }
    } else if (id.valid()) {
        const SceneTools::Made* m = tools.made(id);
        if (m == nullptr) { error = id.str() + " is no object a scene tool of the project made"; return nullptr; }
        t = m->tool;
    } else t = tools.active();
    if (t == nullptr) error = tools.list().empty() ? no_tools(s).error : "tool: which scene tool; tool.scene lists them";
    else if (!t->info.problem.empty()) { error = t->info.title + " does not run: " + t->info.problem; return nullptr; }
    return t;
}

CommandResult tool_stroke(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("Play runs: a stroke is an edit of the scene, stop it first");
    if (s.active() == nullptr) return CommandResult::fail("no open scene in edit mode");
    SceneTools& tools = scene_tools(s);
    std::string error;
    SceneTools::Request request;
    if (const std::string id = a.str("id"); !id.empty()) request.id = id == "primary" ? s.primary() : scene::LocalId::parse(id);
    const SceneTools::Tool* tool = tool_of(s, a, request.id, error);
    if (tool == nullptr) return CommandResult::fail(error);
    const double radius = a.num("radius", wide(tools.brush.radius)), density = a.num("density", wide(tools.brush.density));
    if (!in_range(radius, 0.01, 64)) return CommandResult::fail("radius: 0.01 to 64 metres");
    if (!in_range(density, 0, 4)) return CommandResult::fail("density: 0 to 4");
    constexpr std::string_view kForm = "points: [[x, y, z], ...] in metres of the world, or {position, normal, radius, density, stroke, erase} each";
    if (const Value* points = a.get("points"); points != nullptr && !points->is_null()) {
        if (points->type() != core::json::Type::Array || points->as_array().size() > 65536) return CommandResult::fail(std::string(kForm));
        for (const Value& v : points->as_array()) {
            SceneToolPoint p;
            p.normal = {0, 0, 0};
            p.radius = static_cast<float>(radius);
            p.density = static_cast<float>(density);
            p.erase = a.flag("erase");
            const bool full = v.type() == core::json::Type::Object;
            if (!read_vec(full ? v.find("position") : &v, p.position)) return CommandResult::fail(std::string(kForm));
            if (full) {
                CommandArgs of;
                of.params = v;
                if (of.get("normal") != nullptr && !read_vec(of.get("normal"), p.normal)) return CommandResult::fail(std::string(kForm));
                const double r = of.num("radius", radius), n = of.num("density", density);
                std::uint64_t stroke = 0;
                if (!in_range(r, 0.01, 64) || !in_range(n, 0, 4) || !of.whole("stroke", 0, 0, 65535, stroke, error)) return CommandResult::fail(std::string(kForm));
                p.radius = static_cast<float>(r);
                p.density = static_cast<float>(n);
                p.stroke = static_cast<std::uint32_t>(stroke);
                p.erase = of.flag("erase", p.erase);
            }
            request.points.push_back(p);
        }
    }
    request.replace = a.flag("replace");
    request.join = a.flag("join");
    if (const std::string parent = a.str("parent"); !parent.empty()) request.parent = scene::LocalId::parse(parent);
    if (!a.str("stable").empty() && !scene::parse_stable_ref(a.str("stable"), request.stable)) return CommandResult::fail("stable: 16 hex digits");
    if (const std::string asset = a.str("asset"); !asset.empty() && !(request.asset = assets::AssetId::parse(asset)).valid()) return CommandResult::fail("asset: 16 hex digits");
    if (!request.id.valid() && request.points.empty()) return CommandResult::fail("a new object needs points");
    if (request.replace && request.points.empty()) return CommandResult::fail("replace needs the new points");
    if (a.get("seed") != nullptr) {
        std::uint64_t seed = 0;
        if (!a.whole("seed", 0, 0, 0xFFFFFFFFull, seed, error)) return CommandResult::fail(error);
        request.seed = static_cast<std::uint32_t>(seed);
    }
    request.limit_seconds = a.num("timeout", request.limit_seconds);
    if (!in_range(request.limit_seconds, 1, 86400)) return CommandResult::fail("timeout: 1 to 86400 seconds");
    Object settings;
    if (const std::string preset = a.str("preset"); !preset.empty()) {
        SceneToolPreset p;
        if (!load_scene_tool_preset(s, tool->info.type, preset, p, error)) return CommandResult::fail(error);
        if (p.settings.type() == core::json::Type::Object) settings = p.settings.as_object();
    }
    if (const Value* given = a.get("settings"); given != nullptr && !given->is_null()) {
        if (given->type() != core::json::Type::Object) return CommandResult::fail("settings: {field: value}");
        const schema::Type* type = schema::find_type(tool->info.settings);
        for (const auto& [k, v] : given->as_object()) {
            if (type == nullptr || std::none_of(type->fields.begin(), type->fields.end(), [&](const schema::Field& f) { return f.name == k; })) return CommandResult::fail("settings: " + tool->info.title + " has no " + k);
            std::erase_if(settings, [&](const auto& f) { return f.first == k; });
            settings.emplace_back(k, v);
        }
    }
    if (!settings.empty()) request.settings = Value(std::move(settings));
    return tools.stroke(*tool, request);
}

CommandResult tool_recipe(Session& s, const CommandArgs& a) {
    const std::string name = a.str("id");
    const scene::LocalId id = name.empty() || name == "primary" ? s.primary() : scene::LocalId::parse(name);
    const SceneTools::Made* m = scene_tools(s).made(id);
    if (m == nullptr) return CommandResult::fail(id.valid() ? id.str() + " is no object a scene tool of the project made" : "nothing is selected");
    Array points = scene_tool_points({m->recipe.points.data(), m->recipe.points.size()}, document_matrix(s, *s.active()->doc, id));
    return CommandResult::success(obj({{"id", Value(id.str())}, {"tool", Value(m->tool->info.type)}, {"version", whole(m->recipe.version)}, {"seed", whole(m->recipe.seed)}, {"current", Value(m->hash == m->recipe.made && m->recipe.version == m->tool->info.version)}, {"settings", m->settings}, {"points", Value(std::move(points))}}));
}

CommandResult tool_preset(Session& s, const CommandArgs& a) {
    std::string error;
    SceneTools& tools = scene_tools(s);
    const SceneTools::Made* on = tools.made(s.primary());
    const SceneTools::Tool* tool = a.str("tool").empty() && tools.active() == nullptr && on != nullptr ? on->tool : tool_of(s, a, {}, error);
    if (tool == nullptr) return CommandResult::fail(error);
    if (on != nullptr && on->tool != tool) on = nullptr;
    const std::string name = a.str("name");
    const auto names = [tool](Session& s) { Array list; for (const std::string& n : scene_tool_presets(s, tool->info.type)) list.emplace_back(n); return obj({{"tool", Value(tool->info.type)}, {"presets", Value(std::move(list))}}); };
    if (!name.empty() && s.playing()) return CommandResult::fail("Play runs: stop it first, a preset changes the project or an object of the scene");
    if (name.empty()) return a.flag("save") || a.flag("remove") ? CommandResult::fail("name: how the preset is called") : CommandResult::success(names(s));
    if (a.flag("remove") || a.flag("save")) {
        SceneToolPreset p{on != nullptr ? on->settings : tools.settings(*tool), tools.brush.radius, tools.brush.density};
        FilePlan plan((a.flag("remove") ? "Remove Preset " : "Save Preset ") + name);
        if (!plan_scene_tool_preset(s, tool->info.type, name, a.flag("remove") ? nullptr : &p, plan, error)) return CommandResult::fail(error);
        return files_first(s, "tool.preset", a, std::move(plan), [names](Session& to, const scene::Result& r) {
            if (!r.ok) return CommandResult::fail(r.reason);
            to.touch("tool");
            return CommandResult::success(names(to));
        });
    }
    SceneToolPreset p;
    if (!load_scene_tool_preset(s, tool->info.type, name, p, error)) return CommandResult::fail(error);
    Value settings = tools.settings(*tool);
    if (p.settings.type() == core::json::Type::Object) for (const auto& [k, v] : p.settings.as_object()) settings.set(k, v);
    if (on != nullptr) {
        const scene::LocalId id = on->id;
        if (const scene::Result r = s.apply(scene::cmd_set_component(id, schema::find_type(tool->info.settings)->name, settings)); !r.ok) return CommandResult::fail(r.reason);
    }
    tools.settings(*tool) = std::move(settings);
    tools.brush.radius = p.radius;
    tools.brush.density = p.density;
    s.touch("tool");
    return CommandResult::success(names(s));
}

constexpr CommandParam kScene[] = {{"tool", "string", "the tool by its title, type or, for one of a library, id (default: the chosen one, else the first)", false}, {"radius", "number", "the brush's radius in metres, 0.01 to 64", false},
                                   {"density", "number", "how much grows, 0 to 4 (1)", false}, {"seed", "number", "another number, another result; 0 takes one from where the stroke begins", false},
                                   {"erase", "bool", "strokes erase in the selected object", false}, {"list", "bool", "answers the tools and the brush and changes nothing", false}};
constexpr CommandParam kStroke[] = {{"tool", "string", "the tool by its title or type (default: the object's, else the chosen one)", false}, {"id", "string", "the object to change, or primary; without it a new object is made", false},
                                    {"points", "array", "[[x, y, z], ...] in metres of the world, or objects as tool.recipe answers them; none with an id grows it again", false},
                                    {"radius", "number", "metres (the brush's)", false}, {"density", "number", "0 to 4 (the brush's)", false}, {"erase", "bool", "the points erase", false},
                                    {"replace", "bool", "the points take the place of the object's", false}, {"seed", "number", "0 to 4294967295", false},
                                    {"settings", "object", "fields of the tool's settings", false}, {"preset", "string", "a preset's settings, before `settings`", false},
                                    {"parent", "string", "the moving object a new one grows on", false}, {"join", "bool", "one undo step with the change of the object before it", false},
                                    {"stable", "string", "the stable id of a new object, 16 hex digits (random)", false}, {"asset", "string", "the asset id of its model, 16 hex digits (random)", false},
                                    {"timeout", "number", "seconds to wait at most, 1 to 86400 (120); past it the stroke is given up and the error names the tool", false}};
constexpr CommandParam kRecipe[] = {{"id", "string", "the object (default: the primary)", false}};
constexpr CommandParam kPreset[] = {{"tool", "string", "the tool (default: the chosen one, else the selected object's)", false}, {"name", "string", "the preset; without it the answer lists them", false},
                                    {"save", "bool", "writes the selected object's settings, else the next object's, and the brush under the name", false}, {"remove", "bool", "removes the preset's file", false}};
}  // namespace

void link_scene_tool_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("tool.scene", "Scene Tool", "View", "", "a brush of the project: strokes over the scene's surfaces make objects of its [SceneTool] class; or a tool a library brought (manual 14)", kScene, &tool_scene, true, false, false, None);
JAGE_EDITOR_COMMAND("tool.stroke", "Scene Tool Stroke", "Entity", "", "a stroke of a scene tool from points: a new object, or a change of one by its id; one undo step", kStroke, &tool_stroke, true, true, true, Runs);
JAGE_EDITOR_COMMAND("tool.recipe", "Scene Tool Recipe", "Entity", "", "what a scene tool made an object from: its points, seed and settings", kRecipe, &tool_recipe, true, true, false, None);
JAGE_EDITOR_COMMAND("tool.preset", "Scene Tool Preset", "View", "", "takes, saves, removes or lists a scene tool's presets, one file each below presets/", kPreset, &tool_preset, true, false, true, None);
