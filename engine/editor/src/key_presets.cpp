#include "graph_inspector.hpp"
#include "key_presets.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "edit_step.hpp"
#include "held_prefabs.hpp"
#include "vfx_graph_canvas.hpp"
#include "vfx_graph_preview.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/migrate.hpp"
#include "jage/vfx/particle_graph.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace jage::editor {
namespace vg = vfx::graph;
using core::json::Array;
using core::json::Object;
using core::json::Value;

KeyLibrary& key_library(Session& s) {
    auto& slot = s.command_state("keys.library");
    if (!slot) slot = std::make_unique<KeyLibrary>();
    auto& state = static_cast<KeyLibrary&>(*slot);
    if (state.personal_root.empty()) state.personal_root = platform::engine_data_directory();
    return state;
}

bool decode_keys(const Value& input, vg::PortValue& out, std::string& error) {
    if (!vg::port_value_from_json(input, out, error)) return false;
    if (out.form != vg::ValueForm::Curve && out.form != vg::ValueForm::Gradient) {
        error = "Expected a curve or gradient";
        return false;
    }
    const auto finite = [](auto... x) { return (std::isfinite(x) && ...); };
    if (std::any_of(out.curve.begin(), out.curve.end(), [&](const auto& k) { return !finite(k.time, k.value, k.in_tangent, k.out_tangent); }) ||
        std::any_of(out.gradient.colors.begin(), out.gradient.colors.end(), [&](const auto& k) { return !finite(k.color.r, k.color.g, k.color.b); }) ||
        std::any_of(out.gradient.alphas.begin(), out.gradient.alphas.end(), [&](const auto& k) { return !finite(k.alpha); })) {
        error = "Key outside the numeric range";
        return false;
    }
    return true;
}

namespace {
using core::json::Type;
constexpr std::string_view kProject = "editor/key-presets.json", kPersonal = "key-presets.json";
constexpr std::size_t kLimit = 4194304;
const Value& member(const Value& obj, std::string_view k) {
    static const Value empty;
    const auto* v = obj.find(k);
    return v ? *v : empty;
}
std::string str(const Value& v, std::string_view key) { return member(v, key).as_string(); }
bool valid(std::string_view name) {
    return name.size() <= 96 && name.find_first_not_of(' ') != std::string_view::npos &&
        std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; });
}
Value document(const std::string& name, const std::string& category, const Value& value) {
    return Value(Object{{"format", Value("jage-key-preset")}, {"version", Value(1)}, {"name", Value(name)},
                        {"category", Value(category)}, {"value", value}});
}
bool unpack(const Value& doc, vg::PortValue& keys, std::string& error) {
    if (core::newer_format(doc, "jage-key-preset", error)) return false;
    if (str(doc, "format") != "jage-key-preset" || member(doc, "version").as_double() != 1 ||
        !valid(str(doc, "name")) || !valid(str(doc, "category"))) {
        error = "Invalid preset name, category or format version";
        return false;
    }
    return decode_keys(member(doc, "value"), keys, error);
}
Array builtins() {
    Array result;
    const auto add = [&](const char* name, const char* group, const char* text) {
        Value value;
        core::json::ParseError error;
        if (core::json::parse(text, value, error)) result.push_back(document(name, group, value));
    };
    add("Linear", "Animation", R"({"curve":[[0,0,1,1],[1,1,1,1]]})");
    add("Ease in out", "Animation", R"({"curve":[[0,0,0,0],[1,1,0,0]]})");
    add("Pulse", "Gameplay", R"({"curve":[[0,0,0,0],[0.5,1,0,0],[1,0,0,0]]})");
    add("Fade out", "VFX", R"({"curve":[[0,1,0,0],[1,0,0,0]]})");
    add("Embers", "VFX", R"({"gradient":{"colors":[[0,4,1,0.2],[0.6,1,0.08,0],[1,0.1,0,0]],"alphas":[[0,1],[1,0]],"stepped":false}})");
    add("Twilight", "Lighting", R"({"gradient":{"colors":[[0,0.05,0.08,0.2],[1,1,0.45,0.1]],"alphas":[[0,1],[1,1]],"stepped":false}})");
    return result;
}

struct Store {
    std::string root, path;
    std::optional<core::ContentHash> hash;
    Value data{Object{{"version", Value(1)}, {"presets", Value(Array{})}, {"links", Value(Array{})}, {"favorites", Value(Array{})}}};
    Array& rows(std::string_view key) { return data.find(key)->as_array(); }
    bool read(Session& s, bool personal, std::string& error) {
        root = platform::resolved_path(personal ? key_library(s).personal_root : s.project_folder());
        if (personal && root.empty()) root = key_library(s).personal_root;  // the first preset makes it
        path = personal ? kPersonal : kProject;
        if (root.empty()) { error = "No preset folder"; return false; }
        const platform::EngineRootAccess own_folder(platform::EngineRoot::EditorState, personal ? platform::join(root, path) : std::string(), platform::EngineFolderOnly{});
        if (!platform::exists(platform::join(root, path))) return true;
        std::vector<std::uint8_t> bytes;
        core::json::ParseError parse;
        error = "Cannot read preset library " + path;
        if (!platform::read_file_below(root, path, kLimit, bytes) || bytes.empty() ||
            !core::json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, data, parse) ||
            member(data, "version").as_double() != 1) return false;
        for (auto k : {"presets", "links", "favorites"}) if (member(data, k).type() != Type::Array) return false;
        std::set<std::string> names;
        for (const auto& doc : rows("presets")) {
            vg::PortValue value;
            if (!unpack(doc, value, error) || !names.insert(str(doc, "name")).second) return false;
        }
        for (const auto& link : rows("links"))
            if (!names.contains(str(link, "name")) || member(link, "target").type() != Type::Object) return false;
        hash = core::content_hash(bytes);
        error.clear();
        return true;
    }
    bool persist(FilePlan& plan, std::string& error) const {
        const auto text = core::json::write(data) + "\n";
        if (text.size() > kLimit) { error = "Preset library exceeds 4 MiB"; return false; }
        const platform::EngineRootAccess own_folder(platform::EngineRoot::EditorState, path == kProject ? std::string() : platform::join(root, path), platform::EngineFolderOnly{});
        if (path == kProject) plan.write(path, text, hash);
        else {
            const bool made = platform::create_directories(root);
            const std::string real = made ? platform::resolved_path(root) : std::string();
            if (!made || !platform::write_file_below(real.empty() ? root : real, path,
                {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}, error, true)) {
                if (error.empty()) error = "Cannot save personal library";
                return false;
            }
        }
        return true;
    }
};

bool same(const Value& a, const Value& b) {
    for (auto key : {"path", "property", "node", "port", "scene", "id", "component", "field"})
        if (str(a, key) != str(b, key)) return false;
    return member(a, "lower").as_bool() == member(b, "lower").as_bool();
}
std::string lookup(const Value& data, const Value& target) {
    if (!target.find("path") && !target.find("scene")) return {};
    const auto& links = member(data, "links").as_array();
    for (const auto& link : links)
        if (same(member(link, "target"), target)) return str(link, "name");
    return {};
}
struct GraphEdit {
    vg::Graph graph;
    core::ContentHash hash{};
};
vfx::ParticleGradientKeys gradient_of(const vg::PortValue& keys) {
    vfx::ParticleGradientKeys out;
    out.color_count = static_cast<std::uint8_t>(keys.gradient.colors.size());
    out.alpha_count = static_cast<std::uint8_t>(keys.gradient.alphas.size());
    out.stepped = keys.gradient.stepped;
    std::copy(keys.gradient.colors.begin(), keys.gradient.colors.end(), out.colors);
    std::copy(keys.gradient.alphas.begin(), keys.gradient.alphas.end(), out.alphas);
    return out;
}
void set_curve(vfx::ParticleCurve& c, const vg::PortValue& keys, bool lower) {
    (lower ? c.count_min : c.count) = static_cast<std::uint8_t>(keys.curve.size());
    std::copy(keys.curve.begin(), keys.curve.end(), lower ? c.keys_min : c.keys);
}
bool module_keys(Value& component, const Value& target, const vg::PortValue& keys) {
    const auto* type = schema::find_type(str(target, "component"));
    const auto field = str(target, "field");
    std::string_view path(field);
    auto* value = &component;
    while (type && !path.empty()) {
        const auto dot = path.find('.');
        const auto part = path.substr(0, dot);
        const auto f = std::find_if(type->fields.begin(), type->fields.end(), [&](const auto& entry) { return entry.name == part; });
        if (f == type->fields.end() || f->kind != schema::Kind::Struct || f->count != 1 || f->read_only) return false;
        type = schema::find_type(f->type);
        value = value->find(part);
        if (!value) return false;
        if (dot == path.npos) break;
        path.remove_prefix(dot + 1);
    }
    if (!type || !type->trivial || path.empty()) return false;
    const bool lower = member(target, "lower").as_bool();
    std::vector<schema::Issue> issues;
    if (keys.form == vg::ValueForm::Curve && type->widget == schema::WidgetKind::Curve) {
        vfx::ParticleCurve c;
        using M = vfx::ParticleCurveMode;
        if (type->size != sizeof(c) || !schema::from_json(*type, *value, &c, issues) ||
            (c.mode != M::TwoCurves && (lower || c.mode != M::Curve))) return false;
        set_curve(c, keys, lower);
        *value = schema::to_json(*type, &c);
        return true;
    }
    if (keys.form == vg::ValueForm::Gradient && type->widget == schema::WidgetKind::Gradient) {
        vfx::ParticleGradient g;
        using M = vfx::ParticleGradientMode;
        if (type->size != sizeof(g) || !schema::from_json(*type, *value, &g, issues) ||
            (g.mode != M::TwoGradients && (lower || g.mode == M::Color || g.mode == M::TwoColors))) return false;
        (lower ? g.gradient_min : g.gradient) = gradient_of(keys);
        *value = schema::to_json(*type, &g);
        return true;
    }
    return false;
}

bool override_keys(Session& s, const Value& graph, Value& component, Value& target, const vg::PortValue& keys, std::string& error) {
    const auto* pg = schema::find_type("ParticleGraph");
    const auto* type = schema::find_type("ParticleGraphCurves");
    vfx::ParticleGraph source;
    vfx::ParticleGraphCurves overrides;
    std::vector<schema::Issue> issues;
    if (!s.assets() || !pg || !type || !schema::from_json(*pg, graph, &source, issues, scene::scene_ref_codec()) ||
        (!component.is_null() && !schema::from_json(*type, component, &overrides, issues, scene::scene_ref_codec())) ||
        !hold_graph(s, source.asset.id, false, error)) return false;
    const auto binding = vfx::bound_graph(source.asset.id);
    const auto* p = binding && binding->ok ? binding->graph.find_property(str(target, "property")) : nullptr;
    if (!p || !p->exposed || p->value.form != keys.form) return false;
    target.set("property", Value(p->id));
    const auto name = schema::intern(p->id);
    if (keys.form == vg::ValueForm::Curve) {
        vfx::ParticleCurve curve;
        curve.mode = vfx::ParticleCurveMode::Curve;
        set_curve(curve, keys, false);
        auto& rows = overrides.curves;
        auto found = std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.property == name; });
        if (found == rows.end()) rows.push_back(vfx::ParticleGraphCurveOverride{name, curve});
        else found->curve = curve;
    } else {
        auto& rows = overrides.gradients;
        auto found = std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.property == name; });
        if (found == rows.end()) rows.push_back(vfx::ParticleGraphGradientOverride{name, gradient_of(keys)});
        else found->gradient = gradient_of(keys);
    }
    component = schema::to_json(*type, &overrides, scene::scene_ref_codec());
    return true;
}

class LinkedScene final : public FileParticipant {
    Session& s_;
    std::string name_;
public:
    LinkedScene(Session& s, std::string name) : s_(s), name_(std::move(name)) {}
    std::optional<FileProblem> refuse(bool) const override {
        const auto* open = s_.document(name_);
        if (open && open->dirty) return FileProblem{name_, "Save changes to this linked scene first", false};
        return std::nullopt;
    }
    bool turn(bool, OnChange, std::string& error) override {
        if (s_.saves_beside()) { s_.reload_later(name_); return true; }
        return !s_.document(name_) || s_.reload_scene(name_, error);
    }
};

struct SceneEdits {
    using Components = std::map<std::string, Value>;
    std::map<scene::LocalId, Components> active;
    struct File {
        Value root;
        core::ContentHash hash{};
    };
    std::map<std::string, File> files;
    std::set<std::string> scenes;

    bool stage(Session& s, Value& target, const Value& value, std::string& error) {
        vg::PortValue keys;
        if (!decode_keys(value, keys, error)) return false;
        if (keys.curve.size() > vfx::kCurveKeys) { error = "An entity curve holds at most six keys"; return false; }
        const auto name = str(target, "scene");
        const auto id = scene::LocalId::parse(str(target, "id"));
        error = "Missing linked entity in " + name;
        if (!id.valid() || name.empty() || !s.project()) return false;
        const bool instance = target.find("property") != nullptr;
        const auto component = instance ? "ParticleGraphCurves" : str(target, "component");
        Value normalized(Object{{"scene", Value(name)}, {"id", Value(id.str())}});
        if (instance) normalized.set("property", member(target, "property"));
        else {
            normalized.set("component", Value(component));
            normalized.set("field", member(target, "field"));
            normalized.set("lower", Value(member(target, "lower").as_bool()));
        }
        auto root = str(target, "root");
        auto stable = str(target, "stable");
        const auto edit = [&](const Value& graph, Value& part) {
            error = "Incompatible linked field in " + name + " / " + id.str();
            if (instance ? !override_keys(s, graph, part, normalized, keys, error) : !module_keys(part, normalized, keys)) return false;
            normalized.set("root", Value(root));
            normalized.set("stable", Value(stable));
            target = std::move(normalized);
            error.clear();
            return true;
        };
        if (s.active() && s.active()->name == name) {
            auto& doc = *s.active()->doc;
            const auto* entity = doc.find(id);
            if (!entity) return false;
            const auto current = str(doc.entity_json(id), "stable");
            if (!stable.empty() && stable != current) return false;
            stable = current;
            auto* top = entity;
            while (top->parent.valid()) {
                top = doc.find(top->parent);
                if (!top) return false;
            }
            root = top->id.str();
            auto& updates = active[id];
            if (!updates.contains(component) && entity->components.contains(component)) updates[component] = entity->components.at(component);
            const auto pg = entity->components.find("ParticleGraph");
            return edit(pg != entity->components.end() ? pg->second : Value{}, updates[component]);
        }
        if (root.empty() || stable.empty() || root != scene::LocalId::parse(root).str() || !s.project()->document(name)) {
            error = "Open the target scene before linking";
            return false;
        }
        std::string relative;
        if (!s.project()->scene_relative(name, relative, error)) return false;
        relative += "/objects/" + root + ".json";
        auto [it, fresh] = files.try_emplace(relative);
        auto& file = it->second;
        if (fresh) {
            std::vector<std::uint8_t> bytes;
            core::json::ParseError parse;
            if (!platform::read_file_below(platform::resolved_path(s.project_folder()), relative, 16777216, bytes) || bytes.empty() ||
                !core::json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, file.root, parse)) return false;
            file.hash = core::content_hash(bytes);
            scenes.insert(name);
        }
        std::vector<Value*> pending{&file.root};
        while (!pending.empty()) {
            auto* item = pending.back();
            pending.pop_back();
            if (str(*item, "id") == id.str() && str(*item, "stable") == stable) {
                auto* components = item->find("components");
                if (!components || components->type() != Type::Object) return false;
                const Value before = member(*components, component);
                Value part = before;
                if (!edit(member(*components, "ParticleGraph"), part)) return false;
                // set-component does the same in an open scene
                if (const auto* type = schema::find_type(component)) {
                    schema::migrate_in_place(*type, part);
                    for (const auto& lost : schema::carry_unknown(*type, before, part))
                        core::emit(core::Severity::Warning, "editor", relative + ": the value of the unknown field " + component + "/" + lost + " goes with its element of the list");
                }
                components->set(component, std::move(part));
                return true;
            }
            if (auto* children = item->find("children"); children && children->type() == Type::Array)
                for (auto& child : children->as_array()) pending.push_back(&child);
        }
        return false;
    }
    std::optional<scene::Command> finish(Session& s, FilePlan& plan) const {
        for (const auto& [path, file] : files) plan.write(path, core::json::write(file.root) + "\n", file.hash);
        for (const auto& name : scenes) plan.with(std::make_shared<LinkedScene>(s, name));
        std::vector<scene::Command> commands;
        for (const auto& [id, components] : active)
            for (const auto& [type, value] : components) commands.push_back(scene::cmd_set_component(id, type, value));
        if (commands.empty()) return {};
        return scene::cmd_batch(std::move(commands));
    }
};

struct Changes {
    SceneEdits scenes;
    FilePlan plan{"Edit key presets"};
    std::map<std::string, GraphEdit> effects;
    bool step = true;  // a favorite is a mark and no step
    bool stage(Session& s, Value& target, const Value* value, std::string& error) {
        if (target.find("scene")) {
            if (!value) { error = "No link here. Use the property id for an instance"; return false; }
            return scenes.stage(s, target, *value, error);
        }
        const auto path = str(target, "path");
        auto* db = s.assets();
        std::string folded;
        if (!db || !path.starts_with("vfx/") || !path.ends_with(".vfxgraph.json") || !stays_below(path) ||
            !platform::fold_relative(path, folded, error) || folded != path || db->checked_file(path).empty() || db->package_asset(path)) {
            error = "Expected a project VFX graph";
            return false;
        }
        auto [it, fresh] = effects.try_emplace(path);
        auto& [graph, hash] = it->second;
        if (fresh) {
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file_below(platform::resolved_path(db->assets_dir()), path, 16777216, bytes) || bytes.empty()) {
                error = "Cannot open " + path;
                return false;
            }
            hash = core::content_hash(bytes);
            if (!vg::read_graph({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, graph, error)) return false;
        }
        if (target.find("property")) {
            const auto* p = graph.find_property(str(target, "property"));
            if (!p) { error = "Missing property in " + path; return false; }
            const auto key = p->id;
            target = Value(Object{{"path", Value(path)}, {"property", Value(key)}});
            return !value || vg::set_property(graph, key, "value", *value, error);
        }
        const auto node = str(target, "node"), port = str(target, "port");
        target = Value(Object{{"path", Value(path)}, {"node", Value(node)}, {"port", Value(port)}});
        const auto resolve = vfx_panel::resolver(*db, path);
        return !value || vg::set_input(graph, node, port, *value, error, &resolve);
    }
    CommandResult finish(Session& s, const CommandArgs& a, Store* store, const Value& result) {
        std::string error;
        if (s.saves_beside() && !s.files_running().empty()) return in_turn(s, a.command, a);  // before the library is written
        const bool own = store && store->path == kPersonal;
        std::string before, after;
        const std::string file = own ? platform::join(store->root, store->path) : std::string();
        const bool had = own && platform::read_text(file, before);
        if (store && !store->persist(plan, error)) return CommandResult::fail(error);
        if (own && step && platform::read_text(file, after) && after != before)
            step_by(s, "Edit Personal Key Presets", [file, had, before, after](Session& on, bool redo) {
                // a favorite is a mark and no step: the file is compared without the marks, and the ones of now stay
                const auto marks = [](const std::string& text, const Value* put) {
                    Value v;
                    core::json::ParseError broken;
                    if (!core::json::parse(text, v, broken) || v.type() != Type::Object) return text;
                    v.set("favorites", put != nullptr ? *put : Value(Array{}));
                    return core::json::write(v) + "\n";
                };
                std::string now;
                Value read, stars{Array{}};
                core::json::ParseError broken;
                const bool is = platform::read_text(file, now);
                if (is && core::json::parse(now, read, broken) && read.find("favorites") != nullptr) stars = *read.find("favorites");
                const bool wanted = redo || had;
                const std::string empty = core::json::write(Value(Object{{"version", Value(1)}, {"presets", Value(Array{})}, {"links", Value(Array{})}, {"favorites", Value(Array{})}})) + "\n";
                const std::string was = redo ? (had ? before : empty) : after, to = redo ? after : had ? before : empty;
                if (marks(is ? now : empty, nullptr) != marks(was, nullptr)) on.log(core::Severity::Warning, "editor", "the personal key presets keep their later change");
                else if (!(wanted || !stars.as_array().empty() ? platform::write_text(file, marks(to, &stars)) : platform::remove_file(file))) on.log(core::Severity::Warning, "editor", "cannot write " + file);
                key_library(on).revision = 0;
            });
        for (const auto& [path, edit] : effects)
            plan.write("assets/" + path, edit.graph.write(), edit.hash);
        const auto scene_command = scenes.finish(s, plan);
        const bool changes = plan.weight() || scene_command;
        const auto ended = [result, changes](Session& to, const scene::Result& r) {
            if (!r.ok) return CommandResult::fail(r.reason);
            if (changes) graph_preview(to).invalid = true;
            key_library(to).revision = 0;
            to.touch();
            return CommandResult::success(result);
        };
        if (!plan.weight()) {
            scene::Result r;
            r.ok = true;
            if (scene_command) r = s.apply(*scene_command);
            return ended(s, r);
        }
        std::function<std::optional<scene::Command>(const scene::Document&)> make;
        if (scene_command) make = [command = *scene_command](const scene::Document&) { return std::optional<scene::Command>(command); };
        return files_first(s, a.command, a, std::move(plan), ended, std::move(make));
    }
};

CommandResult execute(Session& s, const CommandArgs& args, std::string_view op) {
    std::string error;
    if (op == "open") {
        auto& state = key_library(s);
        state.open = args.str("field");
        state.message.clear();
        s.touch();
        return CommandResult::success();
    }
    const auto scope = args.str("scope", "project");
    if (scope != "engine" && scope != "project" && scope != "personal") return CommandResult::fail("Unknown library scope");
    Store project, personal;
    if ((op == "list" || scope == "project" || args.get("target")) && !project.read(s, false, error)) return CommandResult::fail(error);
    if ((op == "list" || scope == "personal" || op == "favorite") && !personal.read(s, true, error)) return CommandResult::fail(error);
    static const auto engine = builtins();
    auto& links = project.rows("links");
    auto& favorites = personal.rows("favorites");
    const auto mark = [&](const std::string& group, const std::string& name) {
        return Value(Array{Value(group), Value(group == "project" ? s.project_folder() : ""), Value(name)});
    };
    const auto marked = [&](const Value& favorite) {
        return std::find_if(favorites.begin(), favorites.end(), [&](const Value& v) {
            return core::json::write_line(v) == core::json::write_line(favorite);
        });
    };
    if (op == "list") {
        std::set<std::string> marks;
        for (const auto& favorite : favorites) marks.insert(core::json::write_line(favorite));
        Array items;
        const auto append = [&](const std::string& group, const Array& docs) {
            for (auto row : docs) {
                row.set("scope", Value(group));
                row.set("favorite", Value(marks.contains(core::json::write_line(mark(group, str(row, "name"))))));
                items.push_back(std::move(row));
            }
        };
        append("project", project.rows("presets"));
        append("personal", personal.rows("presets"));
        append("engine", engine);
        return CommandResult::success(Value(Object{{"items", Value(std::move(items))}, {"links", Value(links)}}));
    }
    auto& store = scope == "personal" ? personal : project;
    auto& rows = store.rows("presets");
    const Array& docs = scope == "engine" ? engine : rows;
    const auto name = args.str("name");
    auto it = std::find_if(docs.begin(), docs.end(), [&](const Value& v) { return str(v, "name") == name; });
    Changes changes;
    if (op == "save" || op == "import") {
        if (scope == "engine") return CommandResult::fail("Engine presets are read-only");
        vg::PortValue keys;
        const auto& input = member(args.params, "document");
        if (op == "import" && !unpack(input, keys, error)) return CommandResult::fail(error);
        const auto actual = args.str("name", str(input, "name"));
        it = std::find_if(docs.begin(), docs.end(), [&](const Value& v) { return str(v, "name") == actual; });
        if (it != docs.end() && !args.flag("replace")) return CommandResult::fail("Name already in use");
        const auto category = args.str("category", op == "import" ? str(input, "category") :
            it != docs.end() ? str(*it, "category") : "General");
        if (!valid(actual) || !valid(category)) return CommandResult::fail("Enter a name and category of 1 to 96 bytes");
        if (op == "save" && !decode_keys(member(args.params, "value"), keys, error)) return CommandResult::fail(error);
        const auto value = vg::port_value_json(keys);
        const auto doc = document(actual, category, value);
        if (it == docs.end()) rows.push_back(doc);
        else {
            if ((member(*it, "value").find("curve") != nullptr) != (keys.form == vg::ValueForm::Curve))
                return CommandResult::fail("Cannot change a preset's kind");
            rows[static_cast<std::size_t>(it - docs.begin())] = doc;
            if (scope == "project") for (auto& link : links) if (str(link, "name") == actual) {
                if (!changes.stage(s, *link.find("target"), &value, error)) return CommandResult::fail(error);
            }
        }
        return changes.finish(s, args, &store, doc);
    }
    if (op == "apply" || op == "detach") {
        Value target = member(args.params, "target");
        const bool detach = op == "detach", link = args.flag("link");
        if (link && (scope != "project" || args.get("value"))) return CommandResult::fail("Link a project preset by name");
        Value value;
        if (detach) {
            if (lookup(project.data, target).empty()) {
                if (!changes.stage(s, target, nullptr, error)) return CommandResult::fail(error);
                changes.effects.clear();
            }
            if (lookup(project.data, target).empty()) return CommandResult::fail("No link here");
        } else {
            if (!args.get("value") && it == docs.end()) return CommandResult::fail("Unknown preset");
            vg::PortValue keys;
            if (!decode_keys(args.get("value") ? *args.get("value") : member(*it, "value"), keys, error)) return CommandResult::fail(error);
            value = vg::port_value_json(keys);
            if (!changes.stage(s, target, &value, error)) return CommandResult::fail(error);
        }
        const auto removed = std::erase_if(links, [&](const Value& row) { return same(member(row, "target"), target); });
        if (link) links.emplace_back(Object{{"target", target}, {"name", Value(name)}});
        return changes.finish(s, args, removed || link ? &project : nullptr, target);
    }
    if (it == docs.end()) return CommandResult::fail("Unknown preset");
    if (op == "export") return CommandResult::success(*it);
    const auto favorite = mark(scope, name);
    const auto entry = marked(favorite);
    if (args.flag("enabled", true)) {
        if (entry == favorites.end()) favorites.push_back(favorite);
    } else if (entry != favorites.end()) favorites.erase(entry);
    changes.step = false;
    return changes.finish(s, args, &personal, favorite);
}

constexpr CommandParam kScope{"scope", "string", "project (default), personal or engine"};
constexpr CommandParam kName{"name", "string", "Preset name", true};
constexpr CommandParam kCategory{"category", "string", "Library category"};
constexpr CommandParam kReplace{"replace", "bool", "Replace a preset and refresh its linked targets"};
constexpr CommandParam kTarget{"target", "object", "Graph path and property or node and port, or scene and id with property or component and field", true};
constexpr CommandParam kOpen[] = {{"field", "string", "Visible key field id, empty closes the library"}};
constexpr CommandParam kSave[] = {kScope, kName, kCategory, kReplace, {"value", "object", "Curve or gradient", true}};
constexpr CommandParam kImport[] = {kScope, {"name", "string", "New name"}, kCategory, kReplace, {"document", "object", "Exported key preset", true}};
constexpr CommandParam kExport[] = {kScope, kName};
constexpr CommandParam kFavorite[] = {kScope, kName, {"enabled", "bool", "Mark as favorite, default true"}};
constexpr CommandParam kApply[] = {kTarget, kScope, {"name", "string", "Preset to use"}, {"value", "object", "Paste an inline curve or gradient"},
    {"link", "bool", "Keep a project reference instead of copying"}};
constexpr CommandParam kDetach[] = {kTarget};

#define JAGE_KEYS(op, title, doc, fields, record) \
    JAGE_EDITOR_COMMAND("keys." op, title, "Key Presets", "", doc, fields, \
        [](Session& s, const CommandArgs& args) { return after_graphs(s, "keys." op, args, execute(s, args, op)); }, true, false, record, None)
JAGE_KEYS("open", "Open Key Presets", "Shows the library on a visible key field", kOpen, false);
JAGE_KEYS("list", "List Key Presets", "Lists libraries, favorites and links", {}, false);
JAGE_KEYS("save", "Save Key Preset", "Stores a curve or gradient with all keys", kSave, true);
JAGE_KEYS("import", "Import Key Preset", "Imports a portable preset", kImport, true);
JAGE_KEYS("export", "Export Key Preset", "Returns a portable document for a file or clipboard", kExport, false);
JAGE_KEYS("favorite", "Favorite Key Preset", "Sets a personal favorite", kFavorite, false);
JAGE_KEYS("apply", "Apply Key Preset", "Copies or links keys to a field", kApply, true);
JAGE_KEYS("detach", "Detach Key Preset", "Keeps the current keys as a local copy", kDetach, true);
#undef JAGE_KEYS
}  // namespace

std::string linked_preset(Session& s, const Value& target) {
    auto& state = key_library(s);
    if (state.revision != s.version()) {
        Store project;
        std::string error;
        state.project = project.read(s, false, error) ? std::move(project.data) : Value{};
        state.revision = s.version();
    }
    return lookup(state.project, target);
}
}  // namespace jage::editor
