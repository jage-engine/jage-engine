#include "vfx_graph_canvas.hpp"
#include "vfx_graph_preview.hpp"
#include "color_picker.hpp"
#include "graph_inspector.hpp"
#include "key_editor.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/ui/choices.hpp"

#include <algorithm>
#include <set>
#include <utility>

namespace jage::editor {
namespace {
namespace vg = vfx::graph;
using core::json::Object;
using core::json::Value;
using core::json::Type;
using ui::Element;

Element& dropdown(Element& parent, const std::string& id, const std::vector<std::string>& labels, std::size_t selected) {
    auto& field = add_child(parent, "Dropdown", id, "jage-grow");
    std::string list;
    for (const auto& label : labels) ui::append_choice(list, label);
    field.set_attribute("choices", list);
    field.set_selected_index(selected < labels.size() ? selected : 0);
    return field;
}

class EffectPanel final : public Panel {
    std::string file_, shown_, warning_;
    std::vector<std::string> meters_;
    double meter_time_ = 0;
    std::map<std::string, std::string> sizes_;
    std::string readout(Session& s, const std::string& id) const {
        auto text = graph_preview(s).readout(file_, id);
        if (text.empty() && !compiled_.empty()) {
            if (const auto it = sizes_.find(id); it != sizes_.end()) text = it->second;
        }
        return text;
    }
    void tick(Session& s, Element& root, float dt) override {
        canvas_.tick();
        if ((meter_time_ += static_cast<double>(dt)) < 0.2) return;
        meter_time_ = 0;
        for (const auto& id : meters_) {
            if (auto* label = root.find("vfx-note-" + id)) {
                const auto text = readout(s, id);
                if (label->text() != text) label->set_text(text);
            }
        }
    }
    std::uint64_t revision_ = 0;
    graph::Canvas canvas_;
    std::string compiled_;
    std::vector<vg::Issue> diagnostics_;
    std::map<std::string, std::int64_t> capacities_;
    bool success_ = false;

    void compile_graph(Session& s, const std::string& bytes) {
        const auto r = s.run("vfxgraph.compile", Value(Object{{"path", Value(file_)}}));
        warning_ = r.error;
        compiled_.clear();
        diagnostics_.clear();
        capacities_.clear();
        sizes_.clear();
        dirty = true;
        if (!r.ok) return;
        compiled_ = bytes;
        success_ = r.value.find("ok")->as_bool();
        const auto& program = *r.value.find("program");
        for (const auto& issue : program.find("issues")->as_array()) {
            vg::Issue item;
            for (const auto kind : {vg::IssueKind::Error, vg::IssueKind::Warning, vg::IssueKind::Unsupported, vg::IssueKind::NoCpuForm})
                if (issue.find("kind")->as_string() == vg::issue_kind_name(kind)) item.kind = kind;
            item.node = issue.find("node")->as_string();
            item.message = issue.find("kind")->as_string() + ": " + issue.find("message")->as_string();
            if (const auto* port = issue.find("port")) item.port = port->as_string();
            if (const auto* field = issue.find("field")) item.field = static_cast<int>(field->as_int());
            if (const auto* setting = issue.find("setting")) item.setting = setting->as_string();
            diagnostics_.push_back(std::move(item));
        }
        for (const auto& system : program.find("systems")->as_array()) {
            const auto id = system.find("initialize")->as_string();
            const auto capacity = system.find("capacity")->as_int();
            capacities_[id] = capacity;
            const auto rows = system.find("layout")->find("rows")->as_int();
            const auto outputs = static_cast<std::int64_t>(system.find("outputs")->as_array().size());
            const auto per = rows * 16 + outputs * (64 + 4 + 256);
            sizes_[id] = std::to_string(per) + " B/particle, " + std::to_string(per * capacity) + " B total";
        }
    }
    Value fragment_;
    std::vector<vg::Context> contexts_;

    void edit(Session& s, const std::string& op, Object args = {}) {
        args.emplace_back("path", Value(file_));
        when_answered(s, s.run("vfxgraph." + op, Value(std::move(args))), [this, op](Session&, const CommandResult& r) { edited(op, r); });
    }
    void edited(const std::string& op, const CommandResult& r) {
        canvas_.carried.clear();
        warning_ = r.error;
        if (r.ok) {
            if (op == "remove_node" || op == "batch") { canvas_.selected.clear(); canvas_.selection.clear(); }
            if (const auto* f = r.value.find("fragment")) fragment_ = *f;
            if (const auto* ids = r.value.find("ids"); ids && ids->type() == Type::Array) {
                canvas_.selection.clear();
                for (const auto& added : ids->as_array()) canvas_.selection.push_back(added.as_string());
                canvas_.selected = canvas_.selection.empty() ? "" : canvas_.selection.front();
            }
            if (const auto* id = r.value.find("id"); id && (op == "add_node" || op == "add_block" || op == "add_context")) {
                canvas_.selected = id->as_string();
                canvas_.selection = {canvas_.selected};
            }
        }
        dirty = true;
    }

    void remove_selection(Session& s) {
        std::set<std::string> nodes(canvas_.selection.begin(), canvas_.selection.end());
        for (const auto& ctx : contexts_) if (nodes.contains(ctx.node))
            for (const auto& block : ctx.blocks) nodes.erase(block);
        if (nodes.empty()) return;
        if (nodes.size() == 1) {
            edit(s, "remove_node", {{"node", Value(*nodes.begin())}});
            return;
        }
        core::json::Array ops;
        for (const auto& id : nodes) ops.emplace_back(Object{{"op", Value("remove_node")}, {"node", Value(id)}});
        edit(s, "batch", {{"ops", Value(std::move(ops))}});
    }

    void selection_edit(Session& s, const std::string& op) {
        Object args;
        if (op == "paste") {
            if (fragment_.is_null()) return;
            args.emplace_back("fragment", fragment_);
            for (const auto& ctx : contexts_) {
                if (ctx.node == canvas_.selected || std::find(ctx.blocks.begin(), ctx.blocks.end(), canvas_.selected) != ctx.blocks.end()) {
                    args.emplace_back("context", Value(ctx.node));
                    break;
                }
            }
        } else {
            if (canvas_.selection.empty()) return;
            core::json::Array ids;
            for (const auto& id : canvas_.selection) ids.emplace_back(id);
            args.emplace_back("nodes", Value(std::move(ids)));
        }
        if (op != "copy_nodes") {
            args.emplace_back("dx", Value(32));
            args.emplace_back("dy", Value(32));
        }
        edit(s, op, std::move(args));
    }

    void selection_bar(Session& s, Element& parent) {
        auto& row = add_child(parent, "VisualElement", "", "jage-toolbar");
        for (const std::string op : {"copy_nodes", "duplicate", "paste"}) {
            auto& button = add_child(row, "Button", "vfxgraph-" + op, "jage-grow", op == "copy_nodes" ? "Copy" : readable_label(op));
            button.set_enabled(op == "paste" ? !fragment_.is_null() : !canvas_.selection.empty());
            button.on_click = [this, &s, op](Element&) { selection_edit(s, op); };
        }
    }

    void picker(Session& s, Element& parent, const std::string& context, const std::string& host, float x, float y, std::string property = {}) {
        const auto entries = s.graphs.palette.choices("vfxgraph", context);
        if (entries.empty()) return;
        std::vector<std::string> labels{host.empty() ? "Add Node..." : "Add Block..."};
        for (const auto& e : entries) labels.push_back(e.category + " / " + e.title);
        auto& menu = dropdown(parent, host.empty() ? "vfxgraph-add" : "vfxgraph-block", labels, 0);
        menu.on_change = [this, &s, entries, host, x, y, property](Element& field) {
            const auto i = field.selected_index();
            if (!i || i > entries.size()) return;
            const auto& kind = entries[i - 1].kind;
            if (!host.empty()) {
                edit(s, "add_block", {{"kind", Value(kind)}, {"context", Value(host)}});
            } else if (const auto* k = vg::find_kind(kind)) {
                Object params{{"kind", Value(kind)}, {"x", Value(static_cast<double>(x))}, {"y", Value(static_cast<double>(y))}};
                if (kind == "Property") {
                    if (property.empty()) {
                        warning_ = "Add a property to the blackboard before creating a Property node.";
                        dirty = true;
                        return;
                    }
                    params.emplace_back("settings", Value(Object{{"property", Value(property)}}));
                }
                edit(s, k->node_class == vg::NodeClass::Context ? "add_context" : "add_node", std::move(params));
            }
        };
    }

    using Commit = std::function<void(Value)>;
    void value_field(Element& parent, const std::string& id, const Value& value, Commit commit) {
        if (value.type() == Type::Bool) {
            auto& field = add_child(parent, "Toggle", id, "");
            field.set_checked(value.as_bool());
            field.on_change = [commit](Element& e) { commit(Value(e.checked())); };
            return;
        }
        const bool text = value.type() == Type::String;
        auto shown = text ? value.as_string() : core::json::write_line(value);
        if (!text && shown.ends_with('\n')) shown.pop_back();
        auto& field = add_child(parent, "TextField", id, "jage-grow", shown);
        field.set_attribute("is-delayed", "true");
        field.on_change = [this, text, commit](Element& e) {
            if (text) { commit(Value(std::string(e.text()))); return; }
            core::json::ParseError error;
            Value parsed;
            if (core::json::parse(e.text(), parsed, error)) commit(std::move(parsed));
            else { warning_ = "Invalid value. Check the number or list of components."; dirty = true; }
        };
    }

    void port_field(Session& s, Value target, Element& parent, const std::string& id, const vg::PortValue& port, Commit commit) {
        if (port.form == vg::ValueForm::Curve || port.form == vg::ValueForm::Gradient) {
            build_key_editor(parent, id, port, false, [commit](const vg::PortValue& updated) {
                commit(vg::port_value_json(updated));
            }, &s, std::move(target));
            return;
        }
        auto encoded = vg::port_value_json(port);
        if (const Value* numbers = encoded.find("value"); numbers && numbers->type() == Type::Array) {
            const bool scalar = numbers->as_array().size() == 1;
            const Value shown = scalar ? numbers->as_array().front() : *numbers;
            value_field(parent, id, shown, [encoded, scalar, commit](Value v) mutable {
                encoded.set("value", scalar ? Value(core::json::Array{std::move(v)}) : std::move(v));
                commit(encoded);
            });
        } else value_field(parent, id, encoded, std::move(commit));
    }

    void blackboard(Session& s, Element& parent, const vg::Graph& effect) {
        add_child(parent, "Label", "", "jage-title", "Blackboard");
        std::vector<std::string> labels{"Add Property..."};
        for (int i = 0; i <= static_cast<int>(vg::PropertyType::PointCache); ++i)
            labels.emplace_back(vg::property_type_name(static_cast<vg::PropertyType>(i)));
        auto& create = dropdown(parent, "vfxgraph-property", labels, 0);
        int n = 1;
        std::string name;
        do name = "Property" + std::to_string(n++);
        while (std::any_of(effect.properties.begin(), effect.properties.end(), [&](const auto& p) { return p.name == name; }));
        create.on_change = [this, &s, labels, name](Element& e) {
            if (e.selected_index() && e.selected_index() < labels.size())
                edit(s, "add_property", {{"type", Value(labels[e.selected_index()])}, {"name", Value(name)}});
        };
        for (std::size_t i = 0; i < effect.properties.size(); ++i) {
            const auto& p = effect.properties[i];
            auto& box = add_child(parent, "VisualElement", "vfx-property-" + p.id, "jage-component");
            const auto change = [this, &s, id = p.id](std::string field) {
                return [this, &s, id, field](Value value) {
                    edit(s, "set_property", {{"property", Value(id)}, {"field", Value(field)}, {"value", std::move(value)}});
                };
            };
            auto& row = add_child(box, "VisualElement", "", "jage-component__title");
            value_field(row, "vfx-name-" + p.id, Value(p.name), change("name"));
            add_child(row, "Button", "", "", "Remove").on_click = [this, &s, id = p.id](Element&) {
                edit(s, "remove_property", {{"property", Value(id)}});
            };
            if (effect.properties.size() > 1) {
                auto& order = add_child(box, "VisualElement", "", "jage-row");
                for (const int step : {-1, 1}) {
                    const auto dest = static_cast<std::int64_t>(i) + step;
                    auto& button = add_child(order, "Button", (step < 0 ? "vfx-up-" : "vfx-down-") + p.id,
                                             "jage-grow", step < 0 ? "Up" : "Down");
                    button.set_enabled(dest >= 0 && dest < static_cast<std::int64_t>(effect.properties.size()));
                    button.on_click = [this, &s, id = p.id, dest](Element&) {
                        edit(s, "move_property", {{"property", Value(id)}, {"index", Value(dest)}});
                    };
                }
            }
            auto& flags = add_child(box, "VisualElement", "", "jage-row");
            add_child(flags, "Label", "", "jage-dim jage-grow", std::string(vg::property_type_name(p.type)));
            add_child(flags, "Label", "", "", "Exposed");
            value_field(flags, "vfx-expose-" + p.id, Value(p.exposed), change("exposed"));
            if (p.type == vg::PropertyType::Color) {
                auto& swatch = add_child(box, "VisualElement", "vfx-swatch-" + p.id, "jage-color-field");
                auto& fill = add_child(swatch, "VisualElement", "", "jage-color-field__fill");
                auto& intensity = add_child(fill, "Label", "", "jage-color-field__intensity");
                auto& track = add_child(swatch, "VisualElement", "", "jage-color-field__alpha-track");
                auto& alpha = add_child(track, "VisualElement", "", "jage-color-field__alpha");
                swatch.set_attribute("tooltip", "sRGB preview of the linear RGB values below");
                auto shown = p.value;
                graph_color_to_picker(shown.numbers);
                auto rgba = vg::port_value_json(shown);
                if (const auto* v = rgba.find("value")) paint_color_field(fill, alpha, intensity, *v, p.hdr);
            }
            port_field(s, Value(Object{{"path", Value(file_)}, {"property", Value(p.id)}}), box, "vfx-default-" + p.id, p.value, change("value"));
        }
    }

    void details(Session& s, Element& parent, const vg::Graph& effect, const vg::Node& node,
                 const vg::SubgraphResolver& resolve, const std::vector<vg::Issue>& issues) {
        const auto id = node.id;
        const auto* kind = vg::find_kind(node.kind);
        auto& row = add_child(parent, "VisualElement", "", "jage-component__title");
        add_child(row, "Label", "", "jage-grow jage-title", kind ? kind->title : node.kind);
        add_child(row, "Button", "vfxgraph-remove", "", "Remove").on_click = [this, &s, id](Element&) {
            edit(s, "remove_node", {{"node", Value(id)}});
        };
        if (!kind) return;
        add_child(parent, "Label", "", "jage-dim", "Group");
        value_field(parent, "vfx-group", Value(node.group), [this, &s, id](Value value) {
            if (canvas_.selection.size() > 1) {
                core::json::Array ops;
                for (const auto& chosen : canvas_.selection) ops.emplace_back(Object{{"op", Value("set_group")}, {"node", Value(chosen)}, {"group", value}});
                edit(s, "batch", {{"ops", Value(std::move(ops))}});
                return;
            }
            edit(s, "set_group", {{"node", Value(id)}, {"group", std::move(value)}});
        });
        for (const auto& spec : kind->settings) {
            const auto key = spec.name;
            add_child(parent, "Label", "", "jage-dim", readable_label(key));
            for (const auto& issue : issues) if (issue.node == id && issue.setting == key)
                add_child(parent, "Label", "vfx-error-" + key, "jage-console--warning", issue.message);
            const auto* current = node.settings.find(key);
            const auto& value = current ? *current : spec.value;
            const auto change = [this, &s, id, key](Value v) {
                edit(s, "set_setting", {{"node", Value(id)}, {"key", Value(key)}, {"value", std::move(v)}});
            };
            auto choices = spec.choices;
            auto keys = choices;
            if (spec.kind == vg::SettingKind::Property) {
                for (const auto& p : effect.properties) {
                    choices.push_back(p.name);
                    keys.push_back(p.id);
                }
            }
            if (!choices.empty()) {
                const auto it = value.type() == Type::String ? std::find(keys.begin(), keys.end(), value.as_string()) : keys.end();
                const auto selected = static_cast<std::size_t>(it - keys.begin());
                auto& field = dropdown(parent, "vfx-setting-" + key, choices, selected);
                field.on_change = [change, keys](Element& e) {
                    if (e.selected_index() < keys.size()) change(Value(keys[e.selected_index()]));
                };
            } else if (spec.kind == vg::SettingKind::Asset && value.is_null()) {
                value_field(parent, "vfx-setting-" + key, Value(""), change);
            } else value_field(parent, "vfx-setting-" + key, value, change);
        }
        vg::NodePorts ports;
        std::string error;
        if (!vg::node_ports(effect, node, ports, error, &resolve)) {
            add_child(parent, "Label", "", "jage-console--warning", error);
            return;
        }
        for (const auto& input : ports.inputs) {
            add_child(parent, "Label", "", "jage-dim", readable_label(input.name));
            bool connected = false;
            for (const auto& wire : effect.edges) {
                if (wire.to.node != id || wire.to.port != input.key) continue;
                connected = true;
                const auto to = wire.to;
                auto label = "Disconnect " + wire.from.node;
                const auto fields = vg::port_fields(input.type);
                if (to.field >= 0 && static_cast<std::size_t>(to.field) < fields.size())
                    label += " / " + std::string(fields[static_cast<std::size_t>(to.field)].name);
                add_child(parent, "Button", "", "", label).on_click = [this, &s, to](Element&) {
                    core::json::Array ref{Value(to.node), Value(to.port)};
                    if (to.field >= 0) ref.emplace_back(to.field);
                    edit(s, "disconnect", {{"to", Value(std::move(ref))}});
                };
            }
            if (connected) continue;
            const auto it = node.inputs.find(input.key);
            port_field(s, Value(Object{{"path", Value(file_)}, {"node", Value(id)}, {"port", Value(input.key)}}),
                       parent, "vfx-input-" + input.key, it == node.inputs.end() ? input.value : it->second,
                       [this, &s, id, key = input.key](Value value) {
                edit(s, "set_input", {{"node", Value(id)}, {"port", Value(key)}, {"value", std::move(value)}});
            });
        }
        for (const auto& f : effect.flow) if (f.to_node == id) {
            add_child(parent, "Button", "", "", "Disconnect flow from " + f.from_node).on_click = [this, &s, f](Element&) {
                edit(s, "disconnect_flow", {{"from", Value(core::json::Array{Value(f.from_node), Value(f.from_slot)})},
                                            {"to", Value(core::json::Array{Value(f.to_node), Value(f.to_slot)})}});
            };
        }
    }

public:
    std::string_view id() const noexcept override { return "vfxgraph"; }
    bool holds_pointer(Session&) override { return canvas_.dragging(); }

    void build(Session& s, Element& root) override {
        if (!s.assets()) { add_child(root, "Label", "", "jage-hint", "Open a project to edit effects"); return; }
        auto files = assets_ending(s, ".vfxgraph.json", "vfx");
        if (file_.empty() && state.type() == Type::Object && state.find("graph")) file_ = state.find("graph")->as_string();
        if (std::find(files.begin(), files.end(), file_) == files.end()) file_ = files.empty() ? "" : files.front();
        if (shown_ != file_ || revision_ != s.project_revision()) {
            if (revision_ != s.project_revision()) fragment_ = Value();
            canvas_.reset();
            compiled_.clear();
            warning_.clear();
            shown_ = file_;
            revision_ = s.project_revision();
        }
        state = Value(Object{{"graph", Value(file_)}});
        auto& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        if (!files.empty()) {
            const auto index = static_cast<std::size_t>(std::find(files.begin(), files.end(), file_) - files.begin());
            auto& field = dropdown(bar, "vfxgraph-file", files, index);
            field.on_change = [this, files](Element& e) {
                if (e.selected_index() < files.size()) { file_ = files[e.selected_index()]; dirty = true; }
            };
        }
        add_child(bar, "Button", "vfxgraph-new", "", "New Graph").on_click = [this, &s, files](Element&) {
            int n = 1;
            std::string path;
            do path = "vfx/Effect" + std::to_string(n++) + ".vfxgraph.json";
            while (std::binary_search(files.begin(), files.end(), path));
            when_answered(s, s.run("vfxgraph.new", Value(Object{{"path", Value(path)}})), [this, path](Session&, const CommandResult& r) {
                if (r.ok) file_ = path;
                warning_ = r.error;
                dirty = true;
            });
        };
        if (!warning_.empty()) add_child(root, "Label", "", "jage-console--warning", warning_);
        if (file_.empty()) { add_child(root, "Label", "", "jage-hint", "Choose New Graph to create an effect"); return; }
        const auto got = s.run("vfxgraph.get", Value(Object{{"path", Value(file_)}}));
        vg::Graph effect;
        std::string error;
        if (!got.ok || !effect.from_json(*got.value.find("graph"), error)) {
            add_child(root, "Label", "", "jage-console--warning", got.ok ? error : got.error);
            return;
        }
        const auto* selected = effect.find_node(canvas_.selected);
        const auto* host = selected;
        if (selected) for (const auto& ctx : effect.contexts)
            if (std::find(ctx.blocks.begin(), ctx.blocks.end(), selected->id) != ctx.blocks.end()) host = effect.find_node(ctx.node);
        const auto corner = canvas_.view.at(20, 20);
        float x = corner.x, y = corner.y;
        if (host) { x = host->x + 270; y = host->y; }
        picker(s, bar, "", "", x, y, effect.properties.empty() ? std::string{} : effect.properties.front().id);
        if (host) picker(s, bar, host->kind, host->id, 0, 0);
        canvas_.tools(bar, "vfxgraph-");
        for (const std::string op : {"undo", "redo"}) {
            auto& button = add_child(bar, "Button", "vfxgraph-" + op, "", readable_label(op));
            button.set_enabled(got.value.find("can_" + op)->as_bool());
            button.on_click = [this, &s, op](Element&) { edit(s, op); };
        }
        const auto resolve = vfx_panel::resolver(*s.assets(), file_);
        auto bytes = effect.write();
        if (compiled_ != bytes) compiled_.clear();
        add_child(bar, "Button", "vfxgraph-bounds", "", "Record Bounds").on_click =
            [this, &s](Element&) { edit(s, "record_bounds", {}); };
        auto& compile = add_child(bar, "Button", "vfxgraph-compile", "", "Compile");
        compile.on_click = [this, &s, bytes = std::move(bytes)](Element&) { compile_graph(s, bytes); };
        if (!compiled_.empty())
            add_child(bar, "Label", "vfxgraph-result", success_ ? "jage-title" : "jage-console--warning",
                      success_ ? "Compiled" : "Compile failed");
        const auto issues = compiled_.empty() ? vg::validate(effect, {{}, &resolve}) : diagnostics_;
        for (const auto& issue : issues) if (issue.node.empty())
            add_child(root, "Label", "", "jage-console--warning", issue.message);
        auto& body = add_child(root, "VisualElement", "", "jage-split jage-split--h");
        auto& side = add_child(body, "ScrollView", "vfxgraph-inspector", "jage-vfx-side");
        selection_bar(s, side);
        if (selected) details(s, side, effect, *selected, resolve, issues);
        blackboard(s, side, effect);
        auto& surface = add_child(body, "VisualElement", "vfxgraph-canvas", "jage-grow jage-graph-canvas jage-vfx-surface");
        auto callbacks = vfx_panel::actions([this, &s](Value event) {
            const auto op = event.find("op")->as_string();
            Object params;
            for (auto& [key, val] : event.as_object()) if (key != "op") params.emplace_back(key, std::move(val));
            edit(s, op, std::move(params));
        }, [this] { dirty = true; });
        callbacks.remove = [this, &s] { remove_selection(s); };
        callbacks.tidy = [this, &s](const std::vector<std::string>& nodes) {
            core::json::Array ids;
            for (const auto& id : nodes) ids.emplace_back(id);
            edit(s, "tidy", {{"nodes", Value(std::move(ids))}});
        };
        callbacks.copy = [this, &s] { selection_edit(s, "copy_nodes"); };
        callbacks.paste = [this, &s] { selection_edit(s, "paste"); };
        callbacks.duplicate = [this, &s] { selection_edit(s, "duplicate"); };
        callbacks.undo = [this, &s] { edit(s, "undo"); };
        callbacks.redo = [this, &s] { edit(s, "redo"); };
        auto document = vfx_panel::project(effect, issues, &resolve);
        meters_.clear();
        for (auto& card : document.nodes) {
            if (const auto* n = effect.find_node(card.id); n && n->kind == "Initialize") {
                meters_.push_back(card.id);
                card.note = readout(s, card.id);
                if (card.note.empty() && graph_preview(s).enabled) card.note = " ";
            }
        }
        if (!compiled_.empty()) for (auto& card : document.nodes) {
            if (const auto it = capacities_.find(card.id); it != capacities_.end())
                card.title += " (" + std::to_string(it->second) + ")";
        }
        for (const auto& id : got.value.find("folded")->as_array()) document.folded.insert(id.as_string());
        contexts_ = std::move(effect.contexts);
        canvas_.build(surface, document, "vfx-", std::move(callbacks));
    }
};
}  // namespace

std::unique_ptr<Panel> make_vfx_graph_panel() { return std::make_unique<EffectPanel>(); }
}  // namespace jage::editor
