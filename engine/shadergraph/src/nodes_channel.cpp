// source: own, manual 21 "Node library"

// Channel nodes of the shader graph node library (manual chapter 21).
#include <algorithm>
#include <cctype>
#include <string>

#include "jage/shadergraph/library.hpp"

namespace jage::shadergraph {
namespace {

using V = ValueType;

std::uint32_t dims(V t) { return t == V::Vector2 ? 2 : t == V::Vector3 ? 3 : t == V::Vector4 ? 4 : 1; }
std::string swizzle(V t, std::uint32_t limit) {
    std::uint32_t d = std::min(dims(t), limit == 0 ? 4u : limit);
    return d == 1 ? "x" : d == 2 ? "xy" : d == 3 ? "xyz" : "xyzw";
}

// Append's typing: A at most 3 channels, B what is left, Out the sum
void append_concretize(NodeContext& ctx) {
    const std::uint32_t a = std::min(ctx.connected(0) ? dims(ctx.source_type(0)) : 1u, 3u);
    const std::uint32_t b = std::min(ctx.connected(1) ? dims(ctx.source_type(1)) : 1u, 4u - a);
    ctx.set_type(0, vector_of(a));
    ctx.set_type(1, vector_of(b));
    ctx.set_type(2, vector_of(a + b));
}
void append_generate(NodeContext& ctx) {
    const std::string out = type_text(ctx.type(2));
    ctx.line(out + " " + ctx.var(2) + " = " + out + "( " + ctx.input(0) + "." + swizzle(ctx.type(0), 3) + ", " + ctx.input(1) + "." + swizzle(ctx.type(1), 3) + " );");
}

// the selected channels negated, the others as they are
void flip_generate(NodeContext& ctx) {
    const Node& n = ctx.node();
    const ValueType t = ctx.type(1);
    const std::uint32_t width = dims(t);
    static const char* const keys[] = {"red", "green", "blue", "alpha"};
    std::string sign = width == 1 ? std::string() : type_text(t) + "(";
    for (std::uint32_t i = 0; i < width; ++i) sign += std::string(i > 0 ? ", " : "") + (n.setting_flag(keys[i]) ? "-1.0" : "1.0");
    if (width > 1) sign += ")";
    ctx.line(type_text(t) + " " + ctx.var(1) + " = " + sign + " * " + ctx.input(0) + ";");
}

// one float per channel; channels the input does not have read zero
void split_generate(NodeContext& ctx) {
    if (ctx.connected(0) && is_matrix(ctx.source_type(0))) {
        // a matrix has no channels: reported, the outputs read zero (Matrix Split splits matrices)
        ctx.issue("Split takes a vector; a matrix input is unsupported, use Matrix Split: the outputs read zero");
        for (int port = 1; port <= 4; ++port) ctx.line("float " + ctx.var(port) + " = 0.0;");
        return;
    }
    const std::uint32_t width = dims(ctx.type(0));
    const std::string in = "(" + ctx.input(0) + ")";
    static const char* const channels[] = {".x", ".y", ".z", ".w"};
    for (std::uint32_t i = 0; i < 4; ++i) {
        const std::string value = i >= width ? std::string("0.0") : width == 1 ? in : in + channels[i];
        ctx.line("float " + ctx.var(static_cast<int>(i) + 1) + " = " + value + ";");
    }
}

// the mask decides the input and output widths
std::string mask_of(const Node& n) { std::string m = n.setting("mask", "xxxx"); return m.empty() ? std::string("xxxx") : m; }
std::vector<PortDef> swizzle_ports(const Node& n, const Graph&) {
    const std::string mask = mask_of(n);
    std::uint32_t input = 1;
    for (char c : mask) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (c == 'g' || c == 'y') input = std::max(input, 2u);
        if (c == 'b' || c == 'z') input = std::max(input, 3u);
        if (c == 'a' || c == 'w') input = std::max(input, 4u);
    }
    const std::uint32_t output = std::min<std::uint32_t>(4, static_cast<std::uint32_t>(mask.size()));
    return {in_port(0, "In", vector_of(input)), out_port(1, "Out", vector_of(std::max(1u, output)))};
}
// the mask's channels in its order (rgba read as xyzw); a mask with another letter, more than four letters or a channel the input lacks is reported and the output reads zero
void swizzle_generate(NodeContext& ctx) {
    const std::string mask = mask_of(ctx.node());
    const ValueType out = ctx.type(1);
    const std::uint32_t width = dims(ctx.type(0));
    std::string swz;
    bool ok = mask.size() <= 4;
    for (const char raw : mask) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(raw)));
        const std::string_view xyzw = "xyzw", rgba = "rgba";
        std::size_t i = xyzw.find(c);
        if (i == std::string_view::npos) i = rgba.find(c);
        if (i == std::string_view::npos || i >= width) { ok = false; break; }
        swz += xyzw[i];
    }
    if (!ok) {
        ctx.issue("swizzle mask \"" + mask + "\" is not one to four channels of the input: the output reads zero");
        ctx.line(type_text(out) + " " + ctx.var(1) + " = " + (out == V::Float ? std::string("0.0") : "(" + type_text(out) + ")0") + ";");
        return;
    }
    ctx.line(type_text(out) + " " + ctx.var(1) + " = (" + ctx.input(0) + ")." + swz + ";");
}

}  // namespace

void add_channel_nodes(std::vector<NodeKind>& k) {
    {
        NodeKind n;
        n.name = "AppendVector"; n.title = "Append"; n.category = "Channel";
        n.doc = "A's channels followed by B's (four at most)";
        n.ports = {in_port(0, "A", V::DynamicVector), in_port(1, "B", V::DynamicVector), out_port(2, "Out", V::DynamicVector)};
        n.concretize = append_concretize;
        n.generate = append_generate;
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("Combine", "Combine", "Channel", {"sg_combine"}, "a vector from four channels"));
    {
        NodeKind n;
        n.name = "Flip"; n.title = "Flip"; n.category = "Channel";
        n.doc = "negates the selected channels";
        n.ports = {in_port(0, "In", V::DynamicVector), out_port(1, "Out", V::DynamicVector)};
        n.settings = {{"red", "bool", "flip red", ""}, {"green", "bool", "flip green", ""}, {"blue", "bool", "flip blue", ""}, {"alpha", "bool", "flip alpha", ""}};
        n.generate = flip_generate;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "Split"; n.title = "Split"; n.category = "Channel";
        n.doc = "the channels of a vector";
        n.ports = {in_port(0, "In", V::DynamicVector), out_port(1, "R", V::Float), out_port(2, "G", V::Float), out_port(3, "B", V::Float), out_port(4, "A", V::Float)};
        n.generate = split_generate;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "Swizzle"; n.title = "Swizzle"; n.category = "Channel";
        n.doc = "reorders the channels by a mask (xyzw or rgba)";
        n.dynamic_ports = swizzle_ports;
        n.ports = swizzle_ports(Node{}, Graph{});
        n.settings = {{"mask", "string", "the swizzle mask, one to four of x y z w or r g b a", ""}};
        n.generate = swizzle_generate;
        k.push_back(std::move(n));
    }
}

}  // namespace jage::shadergraph
