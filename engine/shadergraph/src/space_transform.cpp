// source: own, manual 21 "Construction of node bodies"

#include <string>

#include "jage/shadergraph/library.hpp"

namespace jage::shadergraph {
namespace {

enum Frame { Object, View, World, Tangent, Absolute, Screen };
enum Quantity { Point, Direction, Normal };

std::string unit(const std::string& value, bool requested) {
    return requested ? "sg_safe_normalize(" + value + ")" : value;
}

std::string world_leg(int frame, bool incoming, int type, bool normalize, bool legacy, bool intermediate, const std::string& input) {
    if (legacy) {
        if (frame == Tangent) {
            normalize = !intermediate && !(incoming && type == Point);
            type = Normal;
        } else {
            if (type == Normal) type = Direction;
            if (frame == Absolute) type = Point;
            if (frame == View) normalize = false;
            if (frame == Object && type == Direction) normalize = true;
        }
    }
    const std::string flag = normalize ? ", true)" : ", false)";
    if (frame == Absolute) {
        if (type != Point) return unit(input, normalize);
        return (incoming ? "sg_camera_relative_world_position(" : "sg_absolute_world_position(") + input + ")";
    }
    if (frame == Tangent) {
        const std::string basis = ", float3x3(inputs.world_tangent, inputs.world_bitangent, inputs.world_normal)";
        std::string name = incoming ? "sg_transform_tangent_to_world" : "sg_transform_world_to_tangent";
        if (type != Normal) name += "_dir";
        if (type != Point) return name + "(" + input + basis + flag;
        if (incoming) return "(" + name + "(" + input + basis + ", false) + inputs.world_position)";
        return name + "(" + input + " - inputs.world_position" + basis + ", false)";
    }
    if (frame == Screen) {
        if (incoming) {
            const std::string p = "(" + input + ")";
            if (type == Point) return "sg_world_position_from_ndc(" + p + ".xy, " + p + ".z, sg_matrix_clip_to_world)";
            return unit("mul(sg_matrix_clip_to_world, float4(2.0 * " + p + ".xy - 1.0, " + p + ".z, 0.0)).xyz", normalize);
        }
        if (type == Point) return "sg_ndc_with_depth(" + input + ", sg_matrix_world_to_clip)";
        return "sg_transform_world_to_clip_dir(" + unit(input, normalize) + ") * float3(0.5, 0.5, 1.0) + float3(0.5, 0.5, 0.0)";
    }
    const std::string space = frame == View ? "view" : "object";
    const auto prefix = "sg_transform_" + (incoming ? space + "_to_world" : "world_to_" + space);
    if (type == Point) return prefix + "(" + input + ")";
    return prefix + (type == Normal ? "_normal(" : "_dir(") + input + flag;
}

}  // namespace

void transform_statement(NodeContext& ctx, int from, int to, int type, bool normalize, int version, const std::string& in, const std::string& out) {
    const bool legacy = version < 2;
    std::string value = in;
    if (from == to) value = unit(in, !legacy && type != Point && normalize);
    else if (from == View && to == Screen && type == Point) value = "sg_ndc_with_depth(" + in + ", sg_matrix_view_to_clip)";
    else if (legacy && from == Object && to == Absolute && type != Point)
        value = world_leg(Object, true, Direction, normalize, false, false, in);
    else {
        const bool via = from != World && to != World;
        const int first = legacy && from == View && (to == Tangent || to == Absolute) ? Point : type;
        if (from != World) value = world_leg(from, true, first, normalize && !via, legacy, via, in);
        if (to != World) value = world_leg(to, false, type, normalize, legacy, false, value);
    }
    ctx.line(out + " = " + value + ";");
}

int transform_space_index(std::string_view name) {
    if (name == "object") return 0;
    if (name == "view") return 1;
    if (name == "tangent") return 3;
    if (name == "absolute_world") return 4;
    if (name == "screen") return 5;
    return 2;
}

}  // namespace jage::shadergraph
