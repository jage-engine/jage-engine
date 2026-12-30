// The Particle System panel and the vfx.* editor commands (manual 31, "CLI, editor and MCP").
#include "edit_step.hpp"
#include "inspector_attributes.hpp"
#include "open_pickers.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>

#include "jage/assets/image.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"
#include "jage/vfx/preview.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

// the modules in the inspector's order, with the names the panel shows
constexpr std::pair<const char*, const char*> kModules[] = {
    {"ParticleEmitter", "Main and Emission"}, {"ParticleShape", "Shape"}, {"ParticleVelocity", "Velocity over Lifetime"}, {"ParticleLimitVelocity", "Limit Velocity over Lifetime"},
    {"ParticleInheritVelocity", "Inherit Velocity"}, {"ParticleForce", "Force over Lifetime"}, {"ParticleColorOverLifetime", "Color over Lifetime"},
    {"ParticleColorBySpeed", "Color by Speed"}, {"ParticleSizeOverLifetime", "Size over Lifetime"}, {"ParticleSizeBySpeed", "Size by Speed"},
    {"ParticleRotationOverLifetime", "Rotation over Lifetime"}, {"ParticleRotationBySpeed", "Rotation by Speed"}, {"ParticleNoise", "Noise"},
    {"ParticleCollision", "Collision"}, {"ParticleCollisionDecal", "Collision Decals"}, {"ParticleSubEmitters", "Sub Emitters"}, {"ParticleTextureSheet", "Texture Sheet Animation"}, {"ParticleTrails", "Trails"},
    {"ParticleRenderer", "Renderer"}, {"ParticleLod", "Level of Detail"}};

Value obj(std::initializer_list<std::pair<const char*, Value>> kv) { Object o; for (const auto& [k, v] : kv) o.emplace_back(k, v); return Value(std::move(o)); }

scene::LocalId target_id(Session& s, const CommandArgs& a) {
    const std::string id = a.str("id");
    return id.empty() || id == "primary" ? s.primary() : scene::LocalId::parse(id);
}

// the emitter subtree of the active document as a particle asset (the preview and vfx.save)
bool subtree_asset(Session& s, scene::LocalId root, vfx::ParticleAsset& out, std::string& error) {
    if (s.active() == nullptr) { error = "no active scene"; return false; }
    const scene::Document& doc = *s.active()->doc;
    const scene::Entity* e = doc.find(root);
    if (e == nullptr) { error = "no entity " + root.str(); return false; }
    std::vector<scene::LocalId> ids{root};
    std::vector<std::int32_t> parents{-1};
    for (std::size_t i = 0; i < ids.size(); ++i)
        if (const scene::Entity* n = doc.find(ids[i])) for (const scene::LocalId c : n->children) { ids.push_back(c); parents.push_back(static_cast<std::int32_t>(i)); }
    std::vector<std::string> names;
    std::vector<Value> comps;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const scene::Entity* n = doc.find(ids[i]);
        names.push_back(ids[i].str());
        Object o;
        if (n != nullptr) for (const auto& [type, value] : n->components) if (type.rfind("Particle", 0) == 0 || type == "TrailRenderer") o.emplace_back(type, value);
        comps.emplace_back(std::move(o));
    }
    out = vfx::asset_from_document_nodes(e->name.empty() ? std::string("effect") : e->name, names, parents, comps);
    for (std::size_t i = 1; i < ids.size(); ++i) {
        const scene::Entity* n = doc.find(ids[i]);
        if (n == nullptr) continue;
        if (const auto t = n->components.find("Transform"); t != n->components.end()) out.nodes[i].transform = t->second;
        if (!n->name.empty()) out.nodes[i].name = n->name;
    }
    return true;
}

// the subtree played from the start for `seconds` in a world of its own
struct Preview { ecs::World world; std::uint32_t particles = 0, emitters = 0, trail_points = 0; };
bool simulate_preview(Session& s, scene::LocalId root, double seconds, Preview& out, std::string& error) {
    vfx::ParticleAsset asset;
    if (!subtree_asset(s, root, asset, error)) return false;
    std::vector<std::string> issues;
    (void)vfx::instantiate_asset(out.world, asset, ecs::kNullEntity, issues);
    vfx::System& sys = vfx::system_for(out.world);
    scene::TransformSystem transforms;
    const float dt = 1.0f / 60.0f;
    for (double t = 0; t < seconds; t += static_cast<double>(dt)) { (void)transforms.update(out.world); sys.update(dt, 1); }
    out.particles = sys.stats().particles;
    out.emitters = sys.stats().emitters;
    out.trail_points = sys.stats().trail_points;
    vfx::release_system(out.world);
    return true;
}

CommandResult vfx_effects(Session&, const CommandArgs&) {
    Array list;
    for (const std::string& e : vfx::builtin_effects()) list.emplace_back(e);
    return CommandResult::success(obj({{"effects", Value(std::move(list))}}));
}

// an asset's references between its nodes ("node:<index>") as the ids of the entities the nodes become
void node_ids(Value& v, const std::vector<scene::LocalId>& ids) {
    if (v.type() == Type::Object) { for (auto& [key, member] : v.as_object()) node_ids(member, ids); return; }
    if (v.type() == Type::Array) { for (Value& item : v.as_array()) node_ids(item, ids); return; }
    if (v.type() != Type::String || !v.as_string().starts_with("node:")) return;
    const std::size_t k = static_cast<std::size_t>(std::strtoull(v.as_string().c_str() + 5, nullptr, 10));
    v = Value(k < ids.size() ? ids[k].str() : std::string());
}

// a built-in effect onto the entity (a new entity when none is given or selected): its components, and a child per further emitter
CommandResult vfx_add(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no active scene");
    vfx::ParticleAsset asset;
    if (!vfx::builtin_effect(a.str("effect", "smoke"), asset)) return CommandResult::fail("no built-in effect " + a.str("effect"));
    const scene::Document& doc = *s.active()->doc;
    // a replay names the new entities and leaves id out for an effect that made its own
    const auto listed = [&](const char* key) { const Value* v = a.get(key); return v != nullptr && v->type() == Type::Array ? v->as_array() : Array{}; };
    const Array new_ids = listed("new_ids"), new_stables = listed("stables");
    const scene::LocalId target = target_id(s, a);
    const bool fresh = a.str("id").empty() && (doc.find(target) == nullptr || new_ids.size() == asset.nodes.size());
    if (!fresh && doc.find(target) == nullptr) return CommandResult::fail("no entity " + target.str());
    const std::size_t first = fresh ? 0 : 1;
    if ((!new_ids.empty() && new_ids.size() != asset.nodes.size() - first) || (!new_stables.empty() && new_stables.size() != asset.nodes.size() - first))
        return CommandResult::fail("new_ids and stables name each new entity: " + std::to_string(asset.nodes.size() - first) + " for " + asset.name);
    // every node's entity is known before the edit: the target or a new root, then a new child per further emitter
    std::vector<scene::LocalId> ids(asset.nodes.size());
    ids[0] = fresh ? doc.next_id() : target;
    for (std::size_t k = 1; k < ids.size(); ++k) ids[k] = k == 1 && !fresh ? doc.next_id() : doc.free_id(ids[k - 1]);
    for (std::size_t k = 0; k < new_ids.size(); ++k) {
        ids[first + k] = new_ids[k].type() == Type::String ? scene::LocalId::parse(new_ids[k].as_string()) : scene::LocalId{};
        if (!ids[first + k].valid()) return CommandResult::fail("new_ids: local ids of entities that are not there yet");
    }
    Array made_ids, stables;
    std::vector<scene::Command> edits;
    const auto create = [&](const std::string& name, scene::LocalId parent, scene::LocalId id) {
        scene::Command c = scene::cmd_create(name, parent, 0xFFFFFFFFu, id);
        const Value logged = new_stables.empty() ? Value() : new_stables[stables.size()];
        if (logged.type() != Type::String || !scene::parse_stable_ref(logged.as_string(), c.stable)) c.stable = scene::random_stable_id();
        made_ids.emplace_back(id.str());
        stables.emplace_back(scene::stable_ref_text(c.stable));
        edits.push_back(std::move(c));
    };
    if (fresh) {
        create(asset.name, scene::LocalId{}, ids[0]);
        edits.push_back(scene::cmd_set_component(ids[0], "Transform", obj({{"position", Value(Array{Value(0.0), Value(0.0), Value(0.0)})}})));
    } else if (const scene::Entity* existing = doc.find(ids[0]); existing != nullptr && existing->components.count("Transform") == 0) {
        edits.push_back(scene::cmd_set_component(ids[0], "Transform", obj({{"position", Value(Array{Value(0.0), Value(0.0), Value(0.0)})}})));
    }
    for (std::size_t k = 0; k < asset.nodes.size(); ++k) {
        const vfx::ParticleAsset::Node& node = asset.nodes[k];
        if (k > 0) {
            create(node.name, ids[static_cast<std::size_t>(node.parent)], ids[k]);
            edits.push_back(scene::cmd_set_component(ids[k], "Transform", node.transform.type() == Type::Object ? node.transform : Value(Object{})));
        }
        if (node.components.type() == Type::Object)
            for (const auto& [type, value] : node.components.as_object()) { Value v = value; node_ids(v, ids); edits.push_back(scene::cmd_set_component(ids[k], type, std::move(v))); }
    }
    // one batch: the effect is whole or the scene is as it was
    const scene::Result r = s.apply(scene::cmd_batch(std::move(edits)));
    if (!r.ok) return CommandResult::fail(r.reason);
    Array made;
    for (const scene::LocalId id : ids) made.emplace_back(s.landed(id).id.str());
    CommandResult out = CommandResult::success(obj({{"id", made.front()}, {"effect", Value(asset.name)}, {"emitters", Value(std::move(made))}}));
    Object log{{"effect", Value(asset.name)}};
    if (!fresh) log.emplace_back("id", Value(ids[0].str()));
    if (!made_ids.empty()) { log.emplace_back("new_ids", Value(std::move(made_ids))); log.emplace_back("stables", Value(std::move(stables))); }
    out.resolved = Value(std::move(log));
    return out;
}

// a module on or off: the component is added with its defaults when the entity has none
CommandResult vfx_module(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no active scene");
    const scene::LocalId id = target_id(s, a);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + id.str());
    const std::string module = a.str("module");
    const bool known = std::any_of(std::begin(kModules), std::end(kModules), [&](const auto& m) { return module == m.first; });
    if (!known) return CommandResult::fail("module: one of the Particle* components");
    const bool on = a.flag("enabled", true);
    std::vector<scene::Command> edits;
    if (e->components.find(module) == e->components.end()) {
        const schema::Type* t = schema::find_type(module);
        if (t == nullptr) return CommandResult::fail("no schema type " + module);
        edits.push_back(scene::cmd_set_component(id, module, schema::to_json(*t, t->defaults)));
    }
    const schema::Type* t = schema::find_type(module);
    const bool has_enabled = t != nullptr && std::any_of(t->fields.begin(), t->fields.end(), [](const schema::Field& f) { return f.name == "enabled"; });
    if (has_enabled) edits.push_back(scene::cmd_set_property(id, module, "enabled", Value(on)));
    else if (!on) edits.push_back(scene::cmd_remove_component(id, module));
    const scene::Result r = s.apply(scene::cmd_batch(std::move(edits)));
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(obj({{"id", Value(id.str())}, {"module", Value(module)}, {"enabled", Value(on)}}));
}

CommandResult vfx_preview(Session& s, const CommandArgs& a) {
    const scene::LocalId id = target_id(s, a);
    Preview p;
    std::string error;
    if (!simulate_preview(s, id, a.num("time", 1.5), p, error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("emitters", Value(static_cast<std::int64_t>(p.emitters)));
    o.emplace_back("particles", Value(static_cast<std::int64_t>(p.particles)));
    o.emplace_back("trail_points", Value(static_cast<std::int64_t>(p.trail_points)));
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(vfx::state_hash(p.world)));
    o.emplace_back("hash", Value(std::string(hex)));
    const std::string given = a.str("out");
    if (!given.empty()) {
        std::string out;
        if (!caller_path(s, "out", given, Reach::Write, out, error)) return CommandResult::fail(error);
        assets::Image img;
        img.width = static_cast<std::uint32_t>(a.num("width", 320));
        img.height = static_cast<std::uint32_t>(a.num("height", 180));
        (void)vfx::preview_image(p.world, img.width, img.height, img.pixels);
        std::string written;
        if (!write_guarded_output(s, "Write VFX Preview", out, assets::encode_png(img), written, error, true)) return CommandResult::fail("cannot write " + out + ": " + error);
        o.emplace_back("out", Value(written));
    }
    return CommandResult::success(Value(std::move(o)));
}

CommandResult vfx_save(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    if (path.empty()) return CommandResult::fail("path: the vfx/<name>.particles.json file below the project's assets");
    vfx::ParticleAsset asset;
    std::string error;
    if (!subtree_asset(s, target_id(s, a), asset, error)) return CommandResult::fail(error);
    const std::string text = core::json::write(vfx::asset_to_json(asset)) + "\n";
    std::string full, prev;
    std::optional<core::ContentHash> read_as;
    if (!project_path(s, "path", path, full, error) || !read_guarded_file(s, path, prev, read_as, error)) return CommandResult::fail(error);
    if (read_as.has_value()) {
        Value existing;
        core::json::ParseError pe;
        if (!core::json::parse(prev, existing, pe) || existing.type() != Type::Object)
            return CommandResult::fail(path + " already exists and is not valid JSON: not written over");
    }
    EditStep step(s, "Save " + std::string(platform::file_name(path)));
    if (!step.write(path, text, read_as, error) || !step.done(error)) return CommandResult::fail(error);
    return CommandResult::success(obj({{"path", Value(full)}, {"emitters", Value(static_cast<std::int64_t>(asset.nodes.size()))}}));
}

// the play world's particle systems: what the profiler counters show, per frame
CommandResult vfx_stats(Session& s, const CommandArgs&) {
    ecs::World* w = s.world();
    if (w == nullptr) return CommandResult::fail("not playing");
    const vfx::System* sys = vfx::system_of(*w);
    if (sys == nullptr) return CommandResult::fail("the play world has no VFX system");
    const vfx::Stats& st = sys->stats();
    Object o;
    for (const auto& [k, v] : {std::pair{"emitters", st.emitters}, std::pair{"simulated", st.simulated}, std::pair{"paused", st.paused}, std::pair{"culled", st.culled}, std::pair{"gpu_emitters", st.gpu_emitters},
                               std::pair{"particles", st.particles}, std::pair{"gpu_particles", st.gpu_particles}, std::pair{"emitted", st.emitted}, std::pair{"trail_points", st.trail_points}, std::pair{"budget_limited", st.budget_limited}})
        o.emplace_back(k, Value(static_cast<std::int64_t>(v)));
    o.emplace_back("simulate_ns", Value(st.simulate_ns));
    o.emplace_back("decals", Value(static_cast<std::int64_t>(st.decals)));
    o.emplace_back("budget", vfx::budget_to_json(sys->budget()));
    return CommandResult::success(Value(std::move(o)));
}

// the play world's collision decals: the run-time switch, clearing, and the pool's state
CommandResult vfx_decals(Session& s, const CommandArgs& a) {
    ecs::World* w = s.world();
    if (w == nullptr) return CommandResult::fail("not playing");
    vfx::System* sys = vfx::system_of(*w);
    if (sys == nullptr) return CommandResult::fail("the play world has no VFX system");
    if (a.get("enabled") != nullptr) sys->set_decals(a.flag("enabled", true));
    if (a.flag("clear", false)) sys->clear_decals();
    return CommandResult::success(obj({{"enabled", Value(sys->decals_enabled())}, {"decals", Value(static_cast<std::int64_t>(sys->decal_count()))},
                                       {"max_decals", Value(static_cast<std::int64_t>(sys->budget().max_decals))}, {"placed", Value(static_cast<std::int64_t>(sys->decals_placed()))}}));
}

constexpr CommandParam kId[] = {{"id", "string", "local id of the emitter entity (default: the primary selection)", false}};
constexpr CommandParam kAdd[] = {{"id", "string", "the entity that takes the effect's components (default: the primary selection, else a new entity)", false}, {"effect", "string", "a built-in effect (vfx.effects); one with several emitters makes a child entity for each further one", true},
                                 {"new_ids", "array", "the new entities' local ids, without id the first one's too (the command log records them)", false}, {"stables", "array", "their stable ids, 16 hex digits each (the command log records them)", false}};
constexpr CommandParam kModule[] = {{"id", "string", "local id of the emitter entity (default: the primary selection)", false}, {"module", "string", "the module's component (ParticleNoise, ParticleTrails, ...)", true}, {"enabled", "bool", "on (default) or off", false}};
constexpr CommandParam kPreview[] = {{"id", "string", "local id of the emitter entity (default: the primary selection)", false}, {"time", "number", "seconds played from the start (default 1.5)", false}, {"out", "string", "PNG of the preview", false}, {"width", "number", "preview width (default 320)", false}, {"height", "number", "preview height (default 180)", false}};
constexpr CommandParam kDecals[] = {{"enabled", "bool", "collision decals on or off at run time (off empties the pool); leave out to keep the state", false}, {"clear", "bool", "empties the pool", false}};
constexpr CommandParam kSave[] = {{"id", "string", "local id of the emitter entity (default: the primary selection)", false}, {"path", "string", "the particle asset to write, relative to the project (an absolute path or one that leaves the project is refused)", true}};

// the panel: modules with toggles and inspectors, the preview with play, pause, restart and a time slider
class ParticlePanel : public Panel {
public:
    std::string_view id() const noexcept override { return "particles"; }
    void build(Session& s, ui::Element& root) override {
        built_schema_revision_ = schema::registration_revision();
        bind_pickers(&s);
        PickerScope pickers(*this, s, s.primary().str());
        if (s.active() == nullptr) { add_child(root, "Label", "", "jage-hint", "No scene"); return; }
        const scene::LocalId id = s.primary();
        const scene::Entity* e = s.active()->doc->find(id);
        if (e == nullptr || e->components.find("ParticleEmitter") == e->components.end()) {
            add_child(root, "Label", "", "jage-hint", "Select an entity with a ParticleEmitter, or add an effect:");
            ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
            for (const std::string& fx : vfx::builtin_effects()) {
                ui::Element& b = add_child(bar, "Button", "vfx-add-" + fx, "", fx);
                b.on_click = [&s, fx](ui::Element&) { (void)s.run("vfx.add", obj({{"effect", Value(fx)}})); };
            }
            return;
        }
        if (id.str() != last_id_) { last_id_ = id.str(); time_ = 0; playing_ = true; }
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        ui::Element& play = add_child(bar, "Button", "vfx-play", "", playing_ ? "Pause" : "Play");
        play.on_click = [this](ui::Element&) { playing_ = !playing_; dirty = true; };
        ui::Element& restart = add_child(bar, "Button", "vfx-restart", "", "Restart");
        restart.on_click = [this](ui::Element&) { time_ = 0; playing_ = true; dirty = true; };
        ui::Element& slider = add_child(bar, "Slider", "vfx-time", "jage-grow");
        slider.set_attribute("low", "0");
        slider.set_attribute("high", "10");
        slider.set_value(time_);
        slider.on_change = [this](ui::Element& el) { time_ = std::clamp(el.value(), 0.0, 10.0); playing_ = false; dirty = true; };
        char label[32];
        std::snprintf(label, sizeof label, "%.2f s", time_);
        add_child(bar, "Label", "vfx-time-label", "jage-dim", label);
        ui::Element& view = add_child(root, "Image", "vfx-preview", "jage-game-view jage-game-view--landscape");
        char src[96];
        std::snprintf(src, sizeof src, "vfx:%s:%.3f:480x270", id.str().c_str(), time_);
        view.set_attribute("src", src);
        // the modules: a toggle each, the inspector of the enabled ones
        const std::string sid = id.str();
        for (const auto& [type, title] : kModules) {
            const auto it = e->components.find(type);
            const Value* enabled = it != e->components.end() ? it->second.find("enabled") : nullptr;
            const bool on = it != e->components.end() && (enabled == nullptr || enabled->as_bool());
            ui::Element& head = add_child(root, "VisualElement", "", "jage-toolbar");
            ui::Element& t = add_child(head, "Toggle", std::string("vfx-module-") + type, "", title);
            t.set_checked(on);
            const std::string tname = type;
            t.on_change = [&s, sid, tname](ui::Element& el) { (void)s.run("vfx.module", obj({{"id", Value(sid)}, {"module", Value(tname)}, {"enabled", Value(el.checked())}})); };
            if (!on || it == e->components.end()) continue;
            const schema::Type* st = schema::find_type(type);
            if (st == nullptr) continue;
            const std::uint64_t type_rev = st->revision;
            const FieldCommit commit = [&s, sid, tname, type_rev](const FieldRef& f, const Value& v, bool merge) {
                const schema::Type* cur = schema::find_type(tname);
                if (cur == nullptr || cur->revision != type_rev) return;
                (void)s.run("property.set", obj({{"id", Value(sid)}, {"type", Value(tname)}, {"field", Value(f.path)}, {"value", v}, {"merge", Value(merge)}}));
            };
            ui::Element& body = add_child(root, "VisualElement", std::string("vfx-inspector-") + type, "jage-inspector");
            const InspectorTargetScope target(InspectorTarget{sid, {}});
            build_component_widgets(body, *st, type, it->second, nullptr, commit);
        }
    }
    void tick(Session&, ui::Element&, float dt) override {
        if (schema::registration_revision() != built_schema_revision_) dirty = true;
        if (!playing_) return;
        time_ += static_cast<double>(dt);
        if (time_ > 10) time_ = 0;
        dirty = true;
    }
private:
    double time_ = 0;
    bool playing_ = true;
    std::string last_id_;
    std::uint64_t built_schema_revision_ = 0;
};

}  // namespace

std::unique_ptr<Panel> make_particle_panel() { return std::make_unique<ParticlePanel>(); }

// "vfx:<id>:<time>:<W>x<H>": the preview image of the particle panel
bool render_vfx_preview(Session& session, std::string_view source, std::uint64_t& key, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    if (!source.starts_with("vfx:")) return false;
    const std::string rest(source.substr(4));
    const std::size_t a = rest.find(':'), b = a == std::string::npos ? std::string::npos : rest.find(':', a + 1);
    if (b == std::string::npos) return false;
    const std::string size = rest.substr(b + 1);
    const std::size_t x = size.find('x');
    if (x == std::string::npos) return false;
    width = static_cast<std::uint32_t>(std::strtoul(size.c_str(), nullptr, 10));
    height = static_cast<std::uint32_t>(std::strtoul(size.c_str() + x + 1, nullptr, 10));
    if (width == 0 || height == 0 || width > 4096 || height > 4096) return false;
    Preview p;
    std::string error;
    if (!simulate_preview(session, scene::LocalId::parse(rest.substr(0, a)), std::strtod(rest.substr(a + 1, b - a - 1).c_str(), nullptr), p, error)) return false;
    (void)vfx::preview_image(p.world, width, height, rgba);
    key = core::fnv1a64("vfx-preview") | 1u;
    return true;
}

void link_vfx_graph_commands() noexcept;
void link_vfx_editor_commands() noexcept { link_vfx_graph_commands(); }

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("vfx.effects", "Particle Effects", "Entity", "", "the built-in particle effects vfx.add places", std::span<const CommandParam>{}, &vfx_effects, false, false, false, None);
JAGE_EDITOR_COMMAND("vfx.add", "Add Particle Effect", "Entity", "", "a built-in effect onto the selected entity or a new one, as one edit: its components, and a child entity per further emitter", kAdd, &vfx_add, true, true, true, None);
JAGE_EDITOR_COMMAND("vfx.module", "Particle Module", "Entity", "", "a particle module of the emitter on or off (the component added with its defaults when missing)", kModule, &vfx_module, true, true, true, None);
JAGE_EDITOR_COMMAND("vfx.preview", "Preview Particles", "Entity", "", "plays the emitter's subtree from the start for a time: its emitters, particles, trail points and state hash, optionally the preview image", kPreview, &vfx_preview, true, true, false, None);
JAGE_EDITOR_COMMAND("vfx.save", "Save Particle Asset", "Entity", "", "writes the emitter's subtree as a particle asset (vfx/<name>.particles.json)", kSave, &vfx_save, true, true, false, None);
JAGE_EDITOR_COMMAND("vfx.decals", "Collision Decals", "Play", "", "the play world's collision decals: on or off at run time, clear them, and how many are placed against the profile's max_decals", kDecals, &vfx_decals, true, false, false, None);
JAGE_EDITOR_COMMAND("vfx.stats", "Particle Statistics", "Play", "", "the play world's VFX system: emitters, particles, GPU slots, trail points, simulation time and the profile's budget", kId, &vfx_stats, true, false, false, None);
