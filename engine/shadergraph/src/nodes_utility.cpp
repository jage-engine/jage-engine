// source: own, manual 21 "Node library"

// Utility nodes: logic, Custom Function, keywords, Sub Graph.
#include <string>

#include "jage/shadergraph/library.hpp"

namespace jage::shadergraph {
namespace {

using V = ValueType;

std::string_view by_setting(const Node& n, std::string_view key, std::initializer_list<std::pair<std::string_view, std::string_view>> choices) {
    const std::string v = n.setting(key);
    for (const auto& [name, fn] : choices) if (v == name) return fn;
    return choices.begin()->second;
}

// ports declared in a node's settings: [{"id", "name", "type"}] (Custom Function, Sub Graph, Sub Graph Output)
std::vector<PortDef> declared_ports(const core::json::Value* list, bool output) {
    std::vector<PortDef> out;
    if (list == nullptr || list->type() != core::json::Type::Array) return out;
    for (const core::json::Value& p : list->as_array()) {
        if (p.type() != core::json::Type::Object) continue;
        PortDef d;
        d.id = static_cast<int>(p.find("id") != nullptr ? p.find("id")->as_int() : 0);
        d.name = p.find("name") != nullptr ? p.find("name")->as_string() : std::string("In");
        d.shader_name = d.name;
        ValueType t = V::Vector4;
        if (const core::json::Value* ty = p.find("type"); ty != nullptr && ty->type() == core::json::Type::String) (void)value_type_from_name(ty->as_string(), t);
        d.type = t;
        d.output = output;
        if (const core::json::Value* v = p.find("value"); v != nullptr && v->type() == core::json::Type::Array)
            for (std::size_t i = 0; i < v->as_array().size() && i < 16; ++i) d.value[i] = static_cast<float>(v->as_array()[i].as_double());
        out.push_back(std::move(d));
    }
    return out;
}

// Custom Function: the node's own slots; string mode provides the function, file mode the file
std::vector<PortDef> custom_function_ports(const Node& n, const Graph&) {
    std::vector<PortDef> p = declared_ports(n.settings.find("inputs"), false);
    for (PortDef& o : declared_ports(n.settings.find("outputs"), true)) p.push_back(std::move(o));
    return p;
}
}  // namespace

std::span<const ResourceName> resource_names() noexcept {
    static constexpr ResourceName kNames[] = {
        {"sg_sample_scene_depth", kNeedsSceneDepth}, {"sg_scene_depth", kNeedsSceneDepth}, {"sg_sample_scene_color", kNeedsSceneColor}, {"sg_scene_color", kNeedsSceneColor},
        {"sg_terrain_surface_at_position", kNeedsTerrainSample}, {"sg_terrain_base_blend", kNeedsTerrainSample}, {"sg_sample_texture3d", kNeedsTexture3D}, {"SGTexture3D", kNeedsTexture3D},
        {"sg_time", kNeedsTime}, {"sg_sin_time", kNeedsTime}, {"sg_cos_time", kNeedsTime},
    };
    return kNames;
}

namespace {
// Custom code calls node functions by their JAGE names; the generator adds each one it calls.
std::string custom_code(NodeContext& ctx, std::string_view code) {
    std::string out(code);
    for (const NodeFunctionUse& f : node_function_uses(out)) ctx.function(f.name, f.text);
    for (const ResourceName& r : resource_names()) if (out.find(r.name) != std::string::npos) ctx.require(r.requirement);
    return out;
}

void custom_function(NodeContext& ctx) {
    const Node& n = ctx.node();
    for (const PortDef& p : ctx.ports()) {
        if (ctx.type(p.id) == ValueType::Texture2DArray) ctx.require(kNeedsTextureArrays);
        else if (ctx.type(p.id) == ValueType::Texture3D) ctx.require(kNeedsTexture3D);
    }
    const std::string name = n.setting("function", "CustomFunction") + "_float";
    if (n.setting("source_type", "string") == "file") {
        const std::string file = n.setting("file");
        std::string text, error;
        if (!ctx.read_include(file, text, error)) { ctx.issue("custom function file " + file + ": " + error); }
        else {
            const std::string code = custom_code(ctx, text);
            ctx.function("#include " + file, "// " + file + "\n" + code);
        }
    } else {
        std::string header = "void " + name + "(";
        bool first = true;
        for (const PortDef& p : ctx.ports()) if (!p.output) { if (!first) header += ", "; first = false; header += type_text(ctx.type(p.id)) + " " + p.shader_name; }
        for (const PortDef& p : ctx.ports()) if (p.output) { if (!first) header += ", "; first = false; header += "out " + type_text(ctx.type(p.id)) + " " + p.shader_name; }
        header += ")";
        const std::string body = custom_code(ctx, n.setting("body"));
        ctx.function(name, "// custom function " + n.setting("function", "CustomFunction") + "\n" + header + "\n{\n" + body + "\n}");
    }
    for (const PortDef& p : ctx.ports()) if (p.output) ctx.line(type_text(ctx.type(p.id)) + " " + ctx.var(p.id) + ";");
    std::string call = name + "(";
    bool first = true;
    for (const PortDef& p : ctx.ports()) if (!p.output) { if (!first) call += ", "; first = false; call += ctx.input(p.id); }
    for (const PortDef& p : ctx.ports()) if (p.output) { if (!first) call += ", "; first = false; call += ctx.var(p.id); }
    ctx.line(call + ");");
}

// Keyword: the variant's keyword value is a compile-time constant of the generated file
std::vector<PortDef> keyword_ports(const Node& n, const Graph& g) {
    const Keyword* k = g.find_keyword(n.setting("keyword"));
    std::vector<PortDef> p = {out_port(0, "Out", V::DynamicVector)};
    if (k == nullptr || k->kind == KeywordKind::Boolean) { p.push_back(in_port(1, "On", V::DynamicVector)); p.push_back(in_port(2, "Off", V::DynamicVector)); return p; }
    for (const KeywordEntry& e : k->entries) p.push_back(in_port(e.id, e.name, V::DynamicVector));
    return p;
}
void keyword_node(NodeContext& ctx) {
    const Keyword* k = ctx.keyword();
    const std::string type = type_text(ctx.type(0)), out = ctx.var(0);
    if (k == nullptr) { ctx.issue("the node's keyword is missing"); ctx.line(type + " " + out + " = 0;"); return; }
    if (k->kind == KeywordKind::Boolean) {
        ctx.line(type + " " + out + " = " + k->reference + " ? " + ctx.input(1) + " : " + ctx.input(2) + ";");
        return;
    }
    ctx.line(type + " " + out + ";");
    for (std::size_t i = 0; i < k->entries.size(); ++i) {
        const std::string assignment = out + " = " + ctx.input(k->entries[i].id) + ";";
        if (i == 0) ctx.line("if (" + k->reference + " == " + std::to_string(i) + ") " + assignment);
        else if (i + 1 == k->entries.size()) ctx.line("else " + assignment);
        else ctx.line("else if (" + k->reference + " == " + std::to_string(i) + ") " + assignment);
    }
}

// Dropdown (sub-graphs): the parent node's choice is fixed when the sub-graph generates
std::vector<PortDef> dropdown_ports(const Node& n, const Graph& g) {
    const Dropdown* d = g.find_dropdown(n.setting("dropdown"));
    std::vector<PortDef> p = {out_port(0, "Out", V::DynamicVector)};
    if (d != nullptr) for (const KeywordEntry& e : d->entries) p.push_back(in_port(e.id, e.name, V::DynamicVector));
    return p;
}
void dropdown_node(NodeContext& ctx) {
    const Dropdown* d = ctx.graph().find_dropdown(ctx.node().setting("dropdown"));
    const std::string type = type_text(ctx.type(0));
    if (d == nullptr || d->entries.empty()) { ctx.issue("the node's dropdown is missing"); ctx.line(type + " " + ctx.var(0) + " = 0;"); return; }
    const std::size_t i = d->value >= 0 && static_cast<std::size_t>(d->value) < d->entries.size() ? static_cast<std::size_t>(d->value) : 0;
    ctx.line(type + " " + ctx.var(0) + ";");
    ctx.line(ctx.var(0) + " = " + ctx.input(d->entries[i].id) + ";");
}

// the predicate node: one input of several chosen by its predicate
std::vector<PortDef> switch_ports(const Node& n, const Graph&) {
    std::vector<PortDef> p = {in_port(0, "Predicate", V::Float), in_port(1, "Fallback", V::DynamicVector), out_port(2, "Out", V::DynamicVector)};
    const core::json::Value* cases = n.settings.find("cases");
    if (cases != nullptr && cases->type() == core::json::Type::Array)
        for (std::size_t i = 0; i < cases->as_array().size() && i < 26; ++i) {
            const core::json::Value& c = cases->as_array()[i];
            std::string name = c.find("name") != nullptr && c.find("name")->type() == core::json::Type::String ? c.find("name")->as_string() : std::string(1, static_cast<char>('A' + i));
            PortDef d = in_port(3 + static_cast<int>(i), name, V::DynamicVector);
            std::string safe;
            for (const char ch : name) safe += ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) ? ch : '_';
            d.shader_name = "case_" + safe;
            p.push_back(d);
        }
    return p;
}
void switch_node(NodeContext& ctx) {
    const Node& n = ctx.node();
    const std::string name = "SwitchNode_float" + n.id;
    const core::json::Value* cases = n.settings.find("cases");
    std::string header = "void " + name + "(", body = "    Out = Fallback;\n";
    bool first = true;
    for (const PortDef& p : ctx.ports()) {
        if (p.output) continue;
        if (!first) header += ", ";
        first = false;
        header += type_text(ctx.type(p.id)) + " " + p.shader_name;
        if (p.id >= 3 && cases != nullptr && cases->type() == core::json::Type::Array && static_cast<std::size_t>(p.id - 3) < cases->as_array().size()) {
            const core::json::Value& c = cases->as_array()[static_cast<std::size_t>(p.id - 3)];
            const std::string op = c.find("comparison") != nullptr ? c.find("comparison")->as_string() : std::string("equal");
            const char* o = op == "not_equal" ? "!=" : op == "less" ? "<" : op == "less_or_equal" ? "<=" : op == "greater" ? ">" : op == "greater_or_equal" ? ">=" : "==";
            const float threshold = c.find("threshold") != nullptr ? static_cast<float>(c.find("threshold")->as_double()) : 0.0f;
            if (p.id == 3) body += "    [branch]\n";
            body += std::string("    ") + (p.id > 3 ? "else " : "") + "if (Predicate " + o + " " + float_text(threshold) + ")\n    {\n        Out = " + p.shader_name + ";\n    }\n";
        }
    }
    header += ", out " + type_text(ctx.type(2)) + " Out)";
    ctx.function(name, header + "\n{\n" + body + "}");
    ctx.line(type_text(ctx.type(2)) + " " + ctx.var(2) + ";");
    std::string call = name + "(";
    first = true;
    for (const PortDef& p : ctx.ports()) {
        if (p.output) continue;
        std::string arg = ctx.input(p.id);
        if (first && n.setting_flag("floor_predicate", true)) arg = "floor(" + arg + ")";
        if (!first) call += ", ";
        first = false;
        call += arg;
    }
    ctx.line(call + ", " + ctx.var(2) + ");");
}

// Sub Graph: the sub-graph's function with the node's inputs and the graph's inputs
std::vector<PortDef> subgraph_ports(const Node& n, const Graph&) {
    const core::json::Value* iface = n.settings.find("interface");
    if (iface == nullptr || iface->type() != core::json::Type::Object) return {};
    std::vector<PortDef> p = declared_ports(iface->find("inputs"), false);
    for (PortDef& o : declared_ports(iface->find("outputs"), true)) p.push_back(std::move(o));
    return p;
}
void subgraph_node(NodeContext& ctx) {
    std::string function, error;
    std::vector<PortDef> inputs, outputs;
    if (!ctx.subgraph(function, inputs, outputs, error)) {
        ctx.issue(error);
        for (const PortDef& p : ctx.ports()) if (p.output) ctx.line(type_text(ctx.type(p.id)) + " " + ctx.var(p.id) + " = (" + type_text(ctx.type(p.id)) + ")0;");
        return;
    }
    for (const PortDef& p : outputs) ctx.line(type_text(ctx.type(p.id)) + " " + ctx.var(p.id) + ";");
    std::string call = function + "(";
    for (const PortDef& p : inputs) {
        // a custom-binding property's connection state: whether this node's input is connected (SubGraphNode)
        if (p.type == ValueType::PropertyConnectionState) { call += std::string(ctx.connected(p.id) ? "true" : "false") + ", "; continue; }
        call += (ctx.port(p.id) != nullptr ? ctx.input(p.id) : std::string("(") + type_text(p.type) + ")0") + ", ";
    }
    call += "inputs";
    for (const PortDef& p : outputs) call += ", " + ctx.var(p.id);
    for (const PortDef& p : outputs) if (p.footprint) {
        ctx.line("float " + ctx.var(p.id) + "_footprint;");
        call += ", " + ctx.var(p.id) + "_footprint";
    }
    ctx.line(call + ");");
}

void branch_on_input_connection(NodeContext& ctx) {
    // the connection state of a custom-binding property: only sub-graphs carry one
    const std::string type = type_text(ctx.type(3));
    if (ctx.graph().kind != GraphKind::SubGraph) {
        ctx.issue("Branch On Input Connection " + ctx.node().id + " belongs in a sub-graph: it reads NotConnected");
        ctx.line(type + " " + ctx.var(3) + " = " + ctx.input(2) + ";");
        return;
    }
    ctx.line(type + " " + ctx.var(3) + " = " + ctx.input(0) + " ? " + ctx.input(1) + " : " + ctx.input(2) + ";");
}

}  // namespace

void add_utility_nodes(std::vector<NodeKind>& k) {
    {
        NodeKind n;
        n.name = "BranchOnInputConnection"; n.title = "Branch On Input Connection"; n.category = "Utility/Logic";
        n.doc = "in a sub-graph: Connected when the sub-graph node's input of a custom-binding property is connected, else NotConnected";
        n.ports = {in_port(0, "Input", V::PropertyConnectionState), in_port(1, "Connected", V::DynamicVector, 1, 1, 1, 1), in_port(2, "NotConnected", V::DynamicVector, 0, 0, 0, 0), out_port(3, "Out", V::DynamicVector)};
        n.generate = branch_on_input_connection;
        k.push_back(std::move(n));
    }
    // Logic
    k.push_back(function_kind("All", "All", "Utility/Logic", {"sg_all"}, "true when every component is non-zero"));
    k.push_back(function_kind("And", "And", "Utility/Logic", {"sg_and"}, "A && B"));
    k.push_back(function_kind("Any", "Any", "Utility/Logic", {"sg_any"}, "true when any component is non-zero"));
    k.push_back(function_kind("Branch", "Branch", "Utility/Logic", {"sg_branch"}, "Predicate ? True : False"));
    {
        NodeKind n = function_kind("Comparison", "Comparison", "Utility/Logic", {"sg_comparison_equal", "sg_comparison_not_equal", "sg_comparison_less", "sg_comparison_less_or_equal", "sg_comparison_greater", "sg_comparison_greater_or_equal"}, "compares A and B");
        n.settings = {{"comparison", "enum", "the comparison", "equal,not_equal,less,less_or_equal,greater,greater_or_equal"}};
        n.select = [](const Node& nd) { return by_setting(nd, "comparison", {{"equal", "sg_comparison_equal"}, {"not_equal", "sg_comparison_not_equal"}, {"less", "sg_comparison_less"}, {"less_or_equal", "sg_comparison_less_or_equal"}, {"greater", "sg_comparison_greater"}, {"greater_or_equal", "sg_comparison_greater_or_equal"}}); };
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("IsInfinite", "Is Infinite", "Utility/Logic", {"sg_is_infinite"}, "isinf(In)"));
    k.push_back(function_kind("IsNan", "Is NaN", "Utility/Logic", {"sg_is_nan"}, "isnan(In)"));
    k.push_back(function_kind("Nand", "Nand", "Utility/Logic", {"sg_nand"}, "!(A && B)"));
    k.push_back(function_kind("Not", "Not", "Utility/Logic", {"sg_not"}, "!In"));
    k.push_back(function_kind("Or", "Or", "Utility/Logic", {"sg_or"}, "A || B"));
    {
        NodeKind n;
        n.name = "IsFrontFace"; n.title = "Is Front Face"; n.category = "Utility/Logic";
        n.doc = "true on a front face";
        n.ports = {out_port(0, "Out", V::Boolean)};
        n.ports[0].stage = StageMask::Fragment;
        n.stages = StageMask::Fragment;
        n.requirements = kNeedsFaceSign;
        n.generate = [](NodeContext& ctx) { ctx.line("float " + ctx.var(0) + " = max(0, inputs.face_sign.x);"); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "ShadowPassSwitch"; n.title = "Shadow Pass Switch"; n.category = "Utility/Logic";
        n.doc = "Shadow in the shadow maps of the sun and the lamps, Default everywhere else, the camera's own depth included";
        n.ports = {in_port(0, "Default", V::DynamicVector, 1, 1, 1, 1), in_port(1, "Shadow", V::DynamicVector, 1, 1, 1, 1), out_port(2, "Out", V::DynamicVector)};
        n.generate = [](NodeContext& ctx) { ctx.line(type_text(ctx.type(2)) + " " + ctx.var(2) + " = " + ctx.input(ctx.shadow_pass() ? 1 : 0) + ";"); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "Switch"; n.title = "Switch"; n.category = "Utility/Logic";
        n.doc = "the first case whose comparison with the predicate holds, else the fallback";
        n.dynamic_ports = switch_ports;
        n.ports = switch_ports(Node{}, Graph{});
        n.settings = {{"cases", "json", "[{name, comparison, threshold}]", ""}, {"floor_predicate", "bool", "floor the predicate first (on by default)", ""}};
        n.generate = switch_node;
        k.push_back(std::move(n));
    }
    // Utility
    {
        NodeKind n;
        n.name = "CustomFunction"; n.title = "Custom Function"; n.category = "Utility";
        n.doc = "a user HLSL function, inline or from a file, that calls node functions by their JAGE names";
        n.dynamic_ports = custom_function_ports;
        n.settings = {{"function", "string", "the function name (the file's or body's function is <name>_float)", ""}, {"source_type", "enum", "string (body) or file", "string,file"}, {"body", "string", "string mode: the function body", ""}, {"file", "string", "file mode: the HLSL file reference", ""},
                      {"inputs", "json", "[{id, name, type}]", ""}, {"outputs", "json", "[{id, name, type}]", ""}};
        n.generate = custom_function;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "Dropdown"; n.title = "Dropdown"; n.category = "Utility";
        n.doc = "a sub-graph's compile-time choice between inputs";
        n.dynamic_ports = dropdown_ports;
        n.settings = {{"dropdown", "string", "the sub-graph dropdown's id", ""}};
        n.generate = dropdown_node;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "Keyword"; n.title = "Keyword"; n.category = "Utility";
        n.doc = "the input a keyword's value selects (one program per variant)";
        n.dynamic_ports = keyword_ports;
        n.settings = {{"keyword", "keyword", "the keyword's id", ""}};
        n.generate = keyword_node;
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("Preview", "Preview", "Utility", {"sg_preview"}, "passes its input through (a canvas preview)"));
    {
        NodeKind n;
        n.name = "SubGraph"; n.title = "Sub Graph"; n.category = "Utility";
        n.doc = "a sub-graph as a function";
        n.dynamic_ports = subgraph_ports;
        n.settings = {{"subgraph", "subgraph", "the sub-graph reference", ""}, {"interface", "json", "{inputs, outputs}: the ports (from the sub-graph)", ""}, {"property_ports", "json", "{property id: input port}", ""}, {"dropdowns", "json", "{dropdown reference: entry index}", ""}};
        n.generate = subgraph_node;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "Redirect"; n.title = "Redirect"; n.category = "Utility";
        n.doc = "an elbow on an edge; generates nothing";
        n.ports = {in_port(0, "In", V::DynamicVector), out_port(1, "Out", V::DynamicVector)};
        k.push_back(std::move(n));
    }
}

}  // namespace jage::shadergraph
