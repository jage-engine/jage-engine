// source: own, manual 21 "Master stack"

// Master stack blocks and the sub-graph output.
#include <string>

#include "jage/shadergraph/library.hpp"

namespace jage::shadergraph {
namespace {

using V = ValueType;

std::vector<PortDef> block_ports(const Node& n, const Graph&) {
    const std::string d = n.setting("descriptor");
    PortDef p;
    if (d == "VertexDescription.Position") p = bound_port(0, "Position", V::Vector3, Binding::Position, Space::Object);
    else if (d == "VertexDescription.Normal") p = bound_port(0, "Normal", V::Vector3, Binding::Normal, Space::Object);
    else if (d == "VertexDescription.Tangent") p = bound_port(0, "Tangent", V::Vector3, Binding::Tangent, Space::Object);
    else if (d == "SurfaceDescription.BaseColor") { p = in_port(0, "Base Color", V::Vector3, 0.5f, 0.5f, 0.5f); p.color = true; }
    else if (d == "SurfaceDescription.NormalTS") p = bound_port(0, "Normal (Tangent Space)", V::Vector3, Binding::Normal, Space::Tangent);
    else if (d == "SurfaceDescription.NormalOS") p = bound_port(0, "Normal (Object Space)", V::Vector3, Binding::Normal, Space::Object);
    else if (d == "SurfaceDescription.NormalWS") p = bound_port(0, "Normal (World Space)", V::Vector3, Binding::Normal, Space::World);
    else if (d == "SurfaceDescription.Metallic") p = in_port(0, "Metallic", V::Float, 0);
    else if (d == "SurfaceDescription.Specular") { p = in_port(0, "Specular Color", V::Vector3, 0.5f, 0.5f, 0.5f); p.color = true; }
    else if (d == "SurfaceDescription.Smoothness") p = in_port(0, "Smoothness", V::Float, 0.5f);
    else if (d == "SurfaceDescription.Occlusion") p = in_port(0, "Ambient Occlusion", V::Float, 1);
    else if (d == "SurfaceDescription.Emission") p = in_port(0, "Emission", V::Vector3, 0, 0, 0);
    else if (d == "SurfaceDescription.Alpha") p = in_port(0, "Alpha", V::Float, 1);
    else if (d == "SurfaceDescription.AlphaClipThreshold") p = in_port(0, "Alpha Clip Threshold", V::Float, 0.5f);
    else if (d == "SurfaceDescription.CoatMask") p = in_port(0, "Coat Mask", V::Float, 0);
    else if (d == "SurfaceDescription.CoatSmoothness") p = in_port(0, "Coat Smoothness", V::Float, 1);
    else if (d == "SurfaceDescription.Thickness") p = in_port(0, "Thickness", V::Float, 1);
    else if (d == "SurfaceDescription.Translucency") { p = in_port(0, "Translucency", V::Vector3, 0.5f, 0.5f, 0.5f); }
    else if (d == "SurfaceDescription.Puddle") p = in_port(0, "Puddle", V::Float, -1);
    else if (is_custom_block(n)) {
        // a custom interpolator: a vector of its width carried from the vertex to the fragment stage
        const int w = static_cast<int>(n.setting_number("custom_width", 4));
        p = in_port(0, d.substr(std::string_view("VertexDescription.").size()), w == 1 ? V::Float : w == 2 ? V::Vector2 : w == 3 ? V::Vector3 : V::Vector4);
    } else {
        // blocks of other targets: a vector the stack carries, unused by the renderer's passes
        p = in_port(0, d.empty() ? std::string("Block") : d, V::Vector4);
    }
    if (d.rfind("VertexDescription.", 0) == 0) p.stage = StageMask::Vertex;
    else if (d.rfind("SurfaceDescription.", 0) == 0) p.stage = StageMask::Fragment;
    return {p};
}

std::vector<PortDef> subgraph_output_ports(const Node& n, const Graph&) {
    std::vector<PortDef> out;
    const core::json::Value* list = n.settings.find("outputs");
    if (list == nullptr || list->type() != core::json::Type::Array) return out;
    for (const core::json::Value& p : list->as_array()) {
        if (p.type() != core::json::Type::Object) continue;
        PortDef d;
        d.id = static_cast<int>(p.find("id") != nullptr ? p.find("id")->as_int() : 0);
        d.name = p.find("name") != nullptr ? p.find("name")->as_string() : std::string("Out");
        d.shader_name = d.name;
        ValueType t = V::Vector4;
        if (const core::json::Value* ty = p.find("type"); ty != nullptr && ty->type() == core::json::Type::String) (void)value_type_from_name(ty->as_string(), t);
        d.type = t;
        out.push_back(std::move(d));
    }
    return out;
}

}  // namespace

bool is_custom_block(const Node& block) noexcept { return block.kind == "Block" && block.setting("descriptor").rfind("VertexDescription.", 0) == 0 && block.setting_number("custom_width", 0) > 0; }

int custom_interpolator_slot(const Graph& g, std::string_view name, int* width) {
    int slot = 0;
    for (const std::string& id : g.vertex_blocks) {
        const Node* b = g.find_node(id);
        if (b == nullptr || !is_custom_block(*b)) continue;
        if (b->setting("descriptor") == "VertexDescription." + std::string(name)) {
            if (width != nullptr) *width = static_cast<int>(b->setting_number("custom_width", 4));
            return slot;
        }
        ++slot;
    }
    return -1;
}

void add_master_nodes(std::vector<NodeKind>& k) {
    {
        NodeKind n;
        n.name = "Block"; n.title = "Block"; n.category = "Master Stack";
        n.doc = "one block of the master stack (VertexDescription.Position, SurfaceDescription.BaseColor, ...)";
        n.dynamic_ports = block_ports;
        n.settings = {{"descriptor", "string", "the block field: VertexDescription.Position, Normal, Tangent; SurfaceDescription.BaseColor, NormalTS, NormalOS, NormalWS, Metallic, Specular, Smoothness, Occlusion, Emission, Alpha, AlphaClipThreshold, CoatMask, CoatSmoothness; VertexDescription.<name> with custom_width: a custom interpolator", ""},
                      {"custom_width", "number", "custom interpolator blocks: the width, 1 to 4", ""}, {"interpolation", "string", "custom interpolator blocks: the interpolation qualifier (JAGE interpolates linearly)", ""}};
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "SubGraphOutput"; n.title = "Output"; n.category = "Master Stack";
        n.doc = "a sub-graph's outputs";
        n.dynamic_ports = subgraph_output_ports;
        n.settings = {{"outputs", "json", "[{id, name, type}]: the sub-graph's outputs", ""}};
        k.push_back(std::move(n));
    }
}

}  // namespace jage::shadergraph
