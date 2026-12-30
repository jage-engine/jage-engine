#include "graph_inspector.hpp"
#include <algorithm>
#include <map>
#include <set>
#include <vector>
#include "held_prefabs.hpp"
#include "key_presets.hpp"
#include "open_pickers.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "jage/vfx/particle_graph.hpp"

namespace jage::editor {
namespace {
namespace vg = vfx::graph;
using core::json::Object;
using core::json::Value;
using T = vg::PropertyType;
using K = schema::Kind;

// Convert the base colour only. The picker carries the HDR scale separately in stops.
void convert_graph_rgb(std::span<double> rgba, float (*convert)(float)) {
    if (rgba.size() < 3) return;
    const double scale = std::max({1.0, rgba[0], rgba[1], rgba[2]});
    for (double& channel : rgba.first(3))
        if (channel > 0 && channel < scale) channel = scale * static_cast<double>(convert(static_cast<float>(channel / scale)));
}

constexpr std::string_view kGraphReads = "vfxgraph.read";

// What was read beside the frames, for one state of the asset index.
struct GraphReads final : CommandState {
    struct Read {
        std::uint64_t serial = 0, assets = 0;
        bool ended = false;
        std::string error;
    };
    std::map<std::uint64_t, Read> graphs;
    std::set<std::uint64_t> lacked;  // a command or the preview had to go without
    std::uint64_t project = 0, serial = 0, index = ~std::uint64_t{0};
    bool waits = false;
};

struct Instance {
    vfx::ParticleGraph graph;
    vfx::ParticleGraphCurves keys;
    std::shared_ptr<const vfx::BoundGraph> binding;
    bool had_keys = false;

    bool load(Session& s, scene::LocalId id, bool drawn, std::string& error) {
        const auto* entity = s.active() ? s.active()->doc->find(id) : nullptr;
        if (!entity || !s.assets() || !entity->components.contains("ParticleGraph")) { error = "Select a ParticleGraph entity"; return false; }
        std::vector<schema::Issue> issues;
        auto decode = [&](const std::string& type, void* out) {
            const auto* st = schema::find_type(type);
            if (st && schema::from_json(*st, entity->components.at(type), out, issues, scene::scene_ref_codec())) return true;
            error = "Cannot read " + type;
            for (const auto& issue : issues) if (issue.error) { error += " " + issue.field + " " + issue.message; break; }
            return false;
        };
        had_keys = entity->components.contains("ParticleGraphCurves");
        if (!decode("ParticleGraph", &graph) || (had_keys && !decode("ParticleGraphCurves", &keys))) {
            return false;
        }
        if (!graph.asset.id) { error = "Choose a VFX graph asset"; return false; }
        if (!s.playing() && !hold_graph(s, graph.asset.id, drawn, error)) return false;
        binding = vfx::bound_graph(graph.asset.id);
        if (!binding || !binding->ok) { error = binding ? binding->error : "Graph could not be bound"; return false; }
        return true;
    }

    bool current(const vg::Property& p, vg::PortValue& out) const {
        const auto id = schema::intern(p.id);
        out = p.value;
        if (p.type == T::Curve) {
            for (const auto& k : keys.curves) if (k.property == id) {
                out.curve.assign(k.curve.keys, k.curve.keys + std::min<std::size_t>(k.curve.count, std::size(k.curve.keys)));
                return true;
            }
        } else if (p.type == T::Gradient) {
            for (const auto& k : keys.gradients) if (k.property == id) {
                const auto& g = k.gradient;
                out.gradient.colors.assign(g.colors, g.colors + std::min<std::size_t>(g.color_count, std::size(g.colors)));
                out.gradient.alphas.assign(g.alphas, g.alphas + std::min<std::size_t>(g.alpha_count, std::size(g.alphas)));
                out.gradient.stepped = g.stepped;
                return true;
            }
        } else for (const auto& o : graph.overrides) if (o.property == id) {
            if (out.form == vg::ValueForm::Asset) {
                const auto asset = p.type == T::Mesh ? o.mesh.id : p.type == T::PointCache ? o.point_cache.id : o.texture.id;
                out.asset = assets::AssetId{asset}.str();
            } else {
                const double v[] = {static_cast<double>(o.value.x), static_cast<double>(o.value.y), static_cast<double>(o.value.z), static_cast<double>(o.value.w)};
                out.numbers.assign(v, v + std::min<std::size_t>(4, vg::component_count(vg::property_port_type(p.type))));
            }
            return true;
        }
        for (const auto& ref : binding->references) if (out.form == vg::ValueForm::Asset && ref.first == out.asset)
            out.asset = assets::AssetId{ref.second}.str();
        return false;
    }
};

// All exposed numbers share one scene field, so the undo stack cannot distinguish their scrubs.
struct OverrideStep final : CommandState {
    std::string document, property;
    std::uint64_t edit = 0, sequence = 0;
};

CommandResult set_override(Session& s, const CommandArgs& args) {
    const auto id = args.get("id") ? scene::LocalId::parse(args.str("id")) : s.primary();
    Instance data;
    std::string error;
    if (!data.load(s, id, false, error)) return CommandResult::fail(error);
    const auto* property = data.binding->graph.find_property(args.str("property"));
    if (!property || !property->exposed) return CommandResult::fail("Unknown or private graph property");
    if ((property->type == T::Curve || property->type == T::Gradient) &&
        !linked_preset(s, Value(Object{{"scene", Value(s.active()->name)}, {"id", Value(id.str())}, {"property", Value(property->id)}})).empty())
        return CommandResult::fail("Detach the project preset before overriding this field");
    const bool reset = args.flag("reset");
    if (reset == (args.get("value") != nullptr)) return CommandResult::fail("Give a value or reset the override");
    ecs::World world;
    const auto e = world.create<vfx::ParticleGraph>();
    *world.get<vfx::ParticleGraph>(e) = data.graph;
    if (data.had_keys) {
        if (!world.add(e, ecs::type_id<vfx::ParticleGraphCurves>())) return CommandResult::fail("Cannot load curve overrides");
        *world.get<vfx::ParticleGraphCurves>(e) = data.keys;
    }
    const auto& key = property->id;
    if (reset) {
        if (!vfx::clear_graph_property(world, e, key)) return CommandResult::fail("No override to reset");
    } else {
        auto check = data.binding->graph;
        if (!vg::set_property(check, key, "value", *args.get("value"), error)) return CommandResult::fail(error);
        const auto& v = check.find_property(key)->value;
        bool ok = false;
        if (v.form == vg::ValueForm::Numbers) {
            if (property->has_range)
                for (double n : v.numbers) if (n < property->range_min || n > property->range_max) return CommandResult::fail("Value outside the property's range");
            ok = vfx::set_graph_property(world, e, key, v.numbers, &error);
        } else if (v.form == vg::ValueForm::Asset) {
            const auto asset = assets::AssetId::parse(v.asset);
            if (!asset.valid() && !v.asset.empty() && v.asset != "0000000000000000") return CommandResult::fail("Expected a 16-hex asset id");
            ok = vfx::set_graph_asset(world, e, key, asset.value, &error);
        } else if (v.form == vg::ValueForm::Curve) {
            vfx::ParticleCurve c;
            if (v.curve.size() > std::size(c.keys)) return CommandResult::fail("An entity curve holds at most six keys");
            c.mode = vfx::ParticleCurveMode::Curve;
            c.count = static_cast<std::uint8_t>(v.curve.size());
            std::copy(v.curve.begin(), v.curve.end(), c.keys);
            ok = vfx::set_graph_curve(world, e, key, c, &error);
        } else {
            vfx::ParticleGradientKeys g;
            if (v.gradient.colors.size() > std::size(g.colors) || v.gradient.alphas.size() > std::size(g.alphas)) return CommandResult::fail("Too many gradient keys");
            g.color_count = static_cast<std::uint8_t>(v.gradient.colors.size());
            g.alpha_count = static_cast<std::uint8_t>(v.gradient.alphas.size());
            g.stepped = v.gradient.stepped;
            std::copy(v.gradient.colors.begin(), v.gradient.colors.end(), g.colors);
            std::copy(v.gradient.alphas.begin(), v.gradient.alphas.end(), g.alphas);
            ok = vfx::set_graph_gradient(world, e, key, g, &error);
        }
        if (!ok) return CommandResult::fail(error);
    }
    const bool keyed = property->type == T::Curve || property->type == T::Gradient;
    const auto* keys = world.get_read<vfx::ParticleGraphCurves>(e);
    const auto* pg = world.get_read<vfx::ParticleGraph>(e);
    const auto command = [&] {
        if (!keyed) {
            const auto encoded = schema::to_json(*schema::find_type("ParticleGraph"), pg, scene::scene_ref_codec());
            return scene::cmd_set_property(id, "ParticleGraph", "overrides", *encoded.find("overrides"));
        }
        if (!keys || (keys->curves.empty() && keys->gradients.empty())) return scene::cmd_remove_component(id, "ParticleGraphCurves");
        return scene::cmd_set_component(id, "ParticleGraphCurves", schema::to_json(*schema::find_type("ParticleGraphCurves"), keys, scene::scene_ref_codec()));
    }();
    auto& slot = s.command_state("vfxgraph.set_override");
    if (!slot) slot = std::make_unique<OverrideStep>();
    auto& step = static_cast<OverrideStep&>(*slot);
    const auto* doc = s.active();
    const bool number = !s.playing() && !reset && property->value.form == vg::ValueForm::Numbers;
    const bool merge = number && args.flag("merge") && step.property == key && step.document == doc->name &&
                       step.edit == s.edit_count() && step.sequence == doc->undo->sequence();
    const auto applied = s.apply(command, merge);
    if (!applied.ok) return CommandResult::fail(applied.reason);
    if (number) {
        step.document = doc->name;
        step.property = key;
        step.edit = s.edit_count();
        step.sequence = doc->undo->sequence();
    } else step.property.clear();
    return CommandResult::success(Value(Object{{"property", Value(key)}, {"overridden", Value(!reset)}}));
}

constexpr CommandParam kOverride[] = {{"id", "string", "Scene entity, default the selection"}, {"property", "string", "Exposed name or id", true},
    {"value", "object", "Graph port value with value, asset, curve or gradient"}, {"reset", "bool", "Remove the override"},
    {"merge", "bool", "Join the previous numeric edit of this entity and property"}};
JAGE_EDITOR_COMMAND("vfxgraph.set_override", "Set VFX Graph Override", "VFX Graph", "", "Edits one exposed property on the entity, with scene undo", kOverride,
                    [](Session& s, const CommandArgs& a) { return after_graphs(s, "vfxgraph.set_override", a, set_override(s, a)); }, true, true, true, None);
}  // namespace

void step_graph_reads(Session& s) {
    const std::unique_ptr<CommandState>& slot = s.command_state(kGraphReads);
    if (slot == nullptr) return;
    auto& reads = static_cast<GraphReads&>(*slot);
    if (!reads.waits || s.assets() == nullptr || s.background_running(kGraphReads)) return;
    (void)s.publish_assets(reads.index);  // the job opens the index on the disk
    if (s.assets_written() != s.assets_revision()) return;
    reads.waits = false;
    struct Asked { std::uint64_t id = 0, serial = 0; std::string error; };
    auto asked = std::make_shared<std::vector<Asked>>();
    for (const auto& [id, r] : reads.graphs) if (!r.ended) asked->push_back({id, r.serial, {}});
    const auto end = [asked](Session& now) {
        const std::unique_ptr<CommandState>& kept = now.command_state(kGraphReads);
        if (kept == nullptr) return;
        auto& graphs = static_cast<GraphReads&>(*kept).graphs;
        for (Asked& a : *asked)
            if (const auto it = graphs.find(a.id); it != graphs.end() && it->second.serial == a.serial) { it->second.ended = true; it->second.error = std::move(a.error); }
    };
    std::string refused;
    if (s.start_background(kGraphReads, "Reading VFX graphs", [asked, root = s.resolved_root()] {
            assets::Database db(root);
            const bool open = db.open();
            for (Asked& a : *asked) {
                if (!open) a.error = "the asset index did not open";
                else if (vfx::bind_database_graph(db, a.id, a.error)) a.error.clear();
                else if (a.error.empty()) a.error = "the graph did not load";
            }
        }, end, refused)) return;
    for (Asked& a : *asked) a.error = refused;
    end(s);
}

bool hold_graph(Session& s, std::uint64_t id, bool drawn, std::string& error) {
    const std::shared_ptr<const assets::AssetRecord> rec = s.assets()->find(assets::AssetId{id});
    if (!s.in_window() || rec == nullptr) return vfx::bind_database_graph(*s.assets(), id, error);
    std::unique_ptr<CommandState>& slot = s.command_state(kGraphReads);
    if (slot == nullptr) slot = std::make_unique<GraphReads>();
    auto& reads = static_cast<GraphReads&>(*slot);
    if (reads.project != s.project_revision()) { reads.graphs.clear(); reads.lacked.clear(); reads.project = s.project_revision(); }
    GraphReads::Read& read = reads.graphs[id];
    if (read.serial == 0 || read.assets != s.assets_revision()) {
        read = GraphReads::Read{++reads.serial, s.assets_revision(), false, {}};
        reads.waits = true;
    }
    if (read.ended) { error = read.error; return error.empty(); }
    step_graph_reads(s);
    if (read.ended) { error = read.error; return error.empty(); }
    if (vfx::bound_graph(id) != nullptr) return true;
    if (!drawn && !may_wait(s)) return vfx::bind_database_graph(*s.assets(), id, error);
    if (!drawn) reads.lacked.insert(id);
    error = "The effect's graph is being read";
    return false;
}

bool lacks_graphs(Session& s) {
    const std::unique_ptr<CommandState>& slot = s.command_state(kGraphReads);
    if (slot == nullptr) return false;
    auto& reads = static_cast<GraphReads&>(*slot);
    step_graph_reads(s);
    std::erase_if(reads.lacked, [&](std::uint64_t id) { const auto it = reads.graphs.find(id); return it == reads.graphs.end() || it->second.ended; });
    return !reads.lacked.empty();
}

CommandResult after_graphs(Session& s, std::string_view command, const CommandArgs& a, CommandResult answer) {
    if (answer.ok || !may_wait(s) || !lacks_graphs(s)) return answer;
    return run_when(s, command, a, [](Session& to) { return !lacks_graphs(to); });
}

void graph_color_to_picker(std::span<double> rgba) { convert_graph_rgb(rgba, assets::linear_to_srgb); }

void graph_inspector(Session& s, ui::Element& parent, scene::LocalId id) {
    Instance data;
    std::string error;
    if (!data.load(s, id, true, error)) { add_child(parent, "Label", "", "jage-hint", error); return; }
    const PickerCard of(assets::AssetId{data.graph.asset.id}.str());  // two graphs can have properties of one id
    std::map<std::string, std::vector<const vg::Property*>> groups;
    for (const auto& p : data.binding->graph.properties) if (p.exposed) groups[p.category].push_back(&p);
    for (const auto& [category, properties] : groups) {
        add_child(parent, "Label", "", "jage-struct__title", category.empty() ? "Effect parameters" : category);
        for (const auto* p : properties) {
            const auto name = "vfx-override-" + p->id;
            vg::PortValue value;
            const bool changed = data.current(*p, value);
            auto save = [&s, key = p->id, id](const vg::PortValue& v, bool merge = false) {
                (void)s.run("vfxgraph.set_override", Value(Object{{"id", Value(id.str())}, {"property", Value(key)}, {"value", vg::port_value_json(v)}, {"merge", Value(merge)}}));
            };
            bool linked = false;
            if (p->type == T::Curve || p->type == T::Gradient) {
                add_child(parent, "Label", "", changed ? "jage-title" : "jage-hint", p->name);
                Value target(Object{{"scene", Value(s.active()->name)}, {"id", Value(id.str())}, {"property", Value(p->id)}});
                linked = !linked_preset(s, target).empty();
                build_key_editor(parent, name, value, true, save, &s, std::move(target));
            } else {
                auto field = std::make_shared<schema::Field>();
                field->name = p->id;
                field->has_min = field->has_max = p->has_range;
                field->min = p->range_min;
                field->max = p->range_max;
                constexpr K types[] = {K::F32, K::I32, K::U32, K::Bool, K::Vec2, K::Vec3, K::Vec4, K::Color};
                Value encoded;
                if (value.form == vg::ValueForm::Asset) {
                    field->kind = K::AssetRef;
                    field->type = core::fnv1a64(p->type == T::Mesh ? "mesh" : p->type == T::PointCache ? "point_cache" : "texture");
                    encoded = Value(value.asset);
                } else {
                    field->kind = types[static_cast<std::size_t>(p->type)];
                    if (p->type == T::Color) {
                        field->doc = "sRGB picker with linear alpha. The graph stores linear RGB";
                        graph_color_to_picker(value.numbers);
                    }
                    const auto port = vg::port_value_json(value);
                    encoded = *port.find("value");
                    if (value.numbers.size() == 1) encoded = p->type == T::Bool ? Value(value.numbers.front() != 0) : Value(value.numbers.front());
                }
                const FieldRef ref{"ParticleGraph", name, field.get(), encoded, changed, false, p->type == T::Color ? p->name + " (sRGB)" : p->name};
                if (const auto* widget = widget_for(field->kind))
                    (*widget)(parent, ref, [save, field, keep = data.binding](const FieldRef&, const Value& v, bool merge) {
                        (void)keep;
                        vg::PortValue next;
                        if (field->kind == K::AssetRef) { next.form = vg::ValueForm::Asset; next.asset = v.is_null() ? "" : v.as_string(); }
                        else if (v.type() == core::json::Type::Array) { for (const auto& n : v.as_array()) next.numbers.push_back(n.as_double()); }
                        else if (v.type() == core::json::Type::Bool) next.numbers.push_back(v.as_bool() ? 1.0 : 0.0);
                        else next.numbers.push_back(v.as_double());
                        if (field->kind == K::Color) convert_graph_rgb(next.numbers, assets::srgb_to_linear);
                        save(next, merge);
                    });
            }
            if (changed && !linked) add_child(parent, "Button", name + "-reset", "", "Reset " + p->name).on_click =
                [&s, key = p->id, id](ui::Element&) { (void)s.run("vfxgraph.set_override", Value(Object{{"id", Value(id.str())}, {"property", Value(key)}, {"reset", Value(true)}})); };
        }
    }
}

}  // namespace jage::editor
