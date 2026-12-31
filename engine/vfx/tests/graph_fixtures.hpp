#pragma once
// The VFX graph test effects both forms run (manual 49, "The GPU form"): vfx.graph_gpu here, the CPU form's suites and the forms' comparison.
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/test/test.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/vfx/graph_tools.hpp"

namespace jage::vfx::test_graphs {

inline core::json::Value json(std::string_view text) {
    core::json::Value v;
    core::json::ParseError pe;
    JAGE_CHECK(core::json::parse(text, v, pe));
    return v;
}

// one system: spawn (a single burst) -> initialize -> update -> one quad output per entry of `outputs`
struct Builder {
    graph::Graph g;
    std::string spawn, init, update, burst;
    std::vector<std::string> outputs;
    explicit Builder(std::string_view name, std::string_view init_settings = "{}", int output_count = 1) : g(graph::new_graph(std::string(name))) {
        std::string error;
        JAGE_CHECK(graph::add_context(g, "Spawn", 0, 0, json(R"({"loop_count_mode": "constant", "loop_duration_mode": "constant"})"), spawn, error));
        JAGE_CHECK(graph::add_context(g, "Initialize", 0, 1, json(init_settings), init, error));
        JAGE_CHECK(graph::add_context(g, "Update", 0, 2, core::json::Value(), update, error));
        JAGE_CHECK(graph::connect_flow(g, spawn, 0, init, 0, error) && graph::connect_flow(g, init, 0, update, 0, error));
        for (int o = 0; o < output_count; ++o) {
            std::string id;
            JAGE_CHECK(graph::add_context(g, "OutputQuad", static_cast<float>(o), 3, core::json::Value(), id, error));
            JAGE_CHECK(graph::connect_flow(g, update, 0, id, 0, error));
            outputs.push_back(id);
        }
        JAGE_CHECK(graph::add_block(g, spawn, "SingleBurst", -1, core::json::Value(), burst, error));
    }
    std::string block(std::string_view context, std::string_view kind, std::string_view settings = "{}") {
        std::string id, error;
        JAGE_CHECK(graph::add_block(g, context, kind, -1, json(settings), id, error));
        if (!error.empty()) std::printf("    %s: %s\n", std::string(kind).c_str(), error.c_str());
        return id;
    }
    std::string node(std::string_view kind, std::string_view settings = "{}") {
        std::string id, error;
        JAGE_CHECK(graph::add_node(g, kind, 0, 0, json(settings), id, error));
        return id;
    }
    void input(const std::string& node, std::string_view port, std::string_view value) {
        std::string error;
        const bool ok = graph::set_input(g, node, port, json(value), error);
        if (!ok) std::printf("    input %s.%s: %s\n", node.c_str(), std::string(port).c_str(), error.c_str());
        JAGE_CHECK(ok);
    }
    void wire(const std::string& from, std::string_view out, const std::string& to, std::string_view in) {
        std::string error;
        const bool ok = graph::connect(g, graph::PortRef{from, std::string(out)}, graph::PortRef{to, std::string(in)}, error);
        if (!ok) std::printf("    wire %s.%s -> %s.%s: %s\n", from.c_str(), std::string(out).c_str(), to.c_str(), std::string(in).c_str(), error.c_str());
        JAGE_CHECK(ok);
    }
    void lifetime(std::string_view value) {
        const std::string life = block(init, "SetAttribute", R"({"attribute": "lifetime"})");
        input(life, "value", value);
    }
};

inline graph::Graph event_chain() {
    Builder b("g_events", R"({"capacity": 32})");
    b.lifetime(R"({"value": [0.01]})");
    b.block(b.init, "PositionSphere");
    std::string update = b.update, error;
    JAGE_CHECK(graph::add_attribute(b.g, "ordinal", "uint", error));
    for (int level = 1; level <= 2; ++level) {
        std::string gpu, init, next, output;
        JAGE_CHECK(graph::add_context(b.g, "GPUEvent", static_cast<float>(level), 0, json("{}"), gpu, error));
        JAGE_CHECK(graph::add_context(b.g, "Initialize", static_cast<float>(level), 1, json(R"({"capacity": 8})"), init, error));
        JAGE_CHECK(graph::add_context(b.g, "Update", static_cast<float>(level), 2, json("{}"), next, error));
        JAGE_CHECK(graph::add_context(b.g, "OutputQuad", static_cast<float>(level), 3, json("{}"), output, error));
        const auto connect = [&](const std::string& a, const std::string& z) { JAGE_CHECK(graph::connect_flow(b.g, a, 0, z, 0, error)); };
        if (level == 2) {
            connect(b.block(update, "TriggerEventOnDie"), gpu);
            b.block(update, "Gravity");
        }
        connect(b.block(update, level == 1 ? "TriggerEventOnDie" : "TriggerEventAlways"), gpu);
        connect(gpu, init);
        connect(init, next);
        connect(next, output);
        b.input(gpu, "count", R"({"value": [1]})");
        b.block(init, "InheritSource", R"({"attribute": "position"})");
        b.block(init, "VelocityRandom");
        b.input(b.block(init, "SetAttribute", R"({"attribute": "lifetime"})"), "value", R"({"value": [0.045]})");
        b.wire(b.node("GetAttribute", R"({"attribute": "spawnIndex"})"), "value", b.block(init, "SetAttribute", R"({"attribute": "ordinal"})"), "value");
        const auto cmp = b.node("Compare", R"({"condition": "greater"})"), branch = b.node("Branch");
        b.wire(b.node("GetAttribute", R"({"attribute": "ordinal"})"), "value", cmp, "left");
        b.wire(cmp, "out", branch, "predicate");
        b.wire(b.node("GetAttribute", R"({"attribute": "spawnCount"})"), "value", branch, "true");
        b.wire(b.node("GetAttribute", R"({"attribute": "spawnTime"})"), "value", branch, "false");
        b.wire(branch, "out", b.block(init, "SetAttribute", R"({"attribute": "size"})"), "value");
        update = next;
    }
    return b.g;
}

// a sphere of particles with a random velocity, gravity, drag and colour and size over life
inline graph::Graph basic() {
    Builder b("g_basic", R"({"capacity": 256})");
    b.lifetime(R"({"value": [2]})");
    b.block(b.init, "PositionSphere", R"({"placement": "volume"})");
    b.block(b.init, "VelocityRandom");
    b.block(b.init, "SetAttribute", R"({"attribute": "color", "random": "uniform"})");
    b.block(b.update, "Gravity");
    b.block(b.update, "LinearDrag");
    b.block(b.update, "AttributeFromCurve", R"({"attribute": "size"})");
    b.block(b.outputs[0], "AttributeFromCurve", R"({"attribute": "color"})");
    return b.g;
}

// forces, noise, conforming and the analytic collisions and kills
inline graph::Graph forces() {
    Builder b("g_forces", R"({"capacity": 256, "space": "world"})");
    b.lifetime(R"({"value": [3]})");
    b.block(b.init, "PositionBox", R"({"placement": "volume"})");
    b.block(b.init, "VelocityDirection");
    b.block(b.update, "Force");
    b.block(b.update, "Turbulence");
    b.block(b.update, "Turbulence", R"({"noise": "gradient", "mode": "absolute"})");
    b.block(b.update, "ConformToSphere");
    b.block(b.update, "CollidePlane", R"({"radius_mode": "from_size"})");
    b.block(b.update, "CollideSphere", R"({"mode": "inverted"})");
    b.block(b.update, "CollideBox", R"({"rough_surface": true})");
    b.block(b.update, "CollideCone");
    b.block(b.update, "KillSphere", R"({"mode": "inverted"})");
    return b.g;
}

// operators on particle values: arithmetic, vectors, compares, branches, bits and conversions, noise
inline graph::Graph math() {
    Builder b("g_math", R"({"capacity": 128})");
    b.lifetime(R"({"value": [4]})");
    b.block(b.init, "PositionSphere");
    const std::string age = b.node("AgeOverLifetime");
    const std::string rnd = b.node("Random");
    const std::string sine = b.node("Sine"), power = b.node("Power"), mod = b.node("Modulo"), frac = b.node("Fraction"), rnd2 = b.node("Round");
    b.wire(age, "out", sine, "x");
    b.wire(sine, "out", power, "base");
    b.wire(rnd, "out", power, "exponent");
    b.wire(power, "out", mod, "a");
    b.wire(mod, "out", frac, "x");
    b.wire(frac, "out", rnd2, "x");
    const std::string cmp = b.node("Compare", R"({"condition": "less"})"), branch = b.node("Branch");
    b.wire(rnd, "out", cmp, "left");
    b.wire(age, "out", cmp, "right");
    b.wire(cmp, "out", branch, "predicate");
    b.wire(rnd2, "out", branch, "true");
    b.wire(sine, "out", branch, "false");
    const std::string size = b.block(b.update, "SetAttribute", R"({"attribute": "size"})");
    b.wire(branch, "out", size, "value");
    const std::string pos = b.node("GetAttribute", R"({"attribute": "position"})"), noise = b.node("Noise", R"({"type": "gradient"})"), curl = b.node("CurlNoise");
    b.wire(pos, "value", noise, "coordinate");
    b.wire(pos, "value", curl, "coordinate");
    const std::string cross = b.node("Cross"), norm = b.node("Normalize"), len = b.node("Length");
    b.wire(curl, "noise", cross, "a");
    b.wire(pos, "value", cross, "b");
    b.wire(cross, "out", norm, "x");
    b.wire(noise, "derivatives", len, "x");
    const std::string vel = b.block(b.update, "SetAttribute", R"({"attribute": "velocity", "composition": "add"})");
    b.wire(norm, "out", vel, "value");
    const std::string id = b.node("GetAttribute", R"({"attribute": "particleId"})"), shr = b.node("BitwiseRightShift"), band = b.node("BitwiseAnd");
    b.wire(id, "value", shr, "x");
    b.wire(shr, "out", band, "a");
    const std::string tex = b.block(b.update, "SetAttribute", R"({"attribute": "texIndex"})");
    b.wire(band, "out", tex, "value");
    const std::string alpha = b.block(b.outputs[0], "SetAttribute", R"({"attribute": "alpha"})");
    b.wire(len, "out", alpha, "value");
    return b.g;
}

// every position shape and placement added up, and the three sequences
inline graph::Graph shapes() {
    Builder b("g_shapes", R"({"capacity": 128})");
    b.lifetime(R"({"value": [1]})");
    b.block(b.init, "PositionSphere", R"({"placement": "surface", "composition": "add"})");
    b.block(b.init, "PositionCircle", R"({"placement": "thickness_absolute", "composition": "add"})");
    b.block(b.init, "PositionCone", R"({"placement": "volume", "height_mode": "volume", "composition": "add"})");
    b.block(b.init, "PositionBox", R"({"placement": "surface", "composition": "add"})");
    b.block(b.init, "PositionOrientedBox", R"({"placement": "thickness_relative", "composition": "add"})");
    b.block(b.init, "PositionLine", R"({"composition": "add"})");
    b.block(b.init, "PositionTorus", R"({"placement": "volume", "composition": "add"})");
    b.block(b.init, "PositionSequentialLine", R"({"composition": "add"})");
    b.block(b.init, "PositionSequentialCircle", R"({"wrap": "mirror", "composition": "add"})");
    b.block(b.init, "PositionSequentialGrid", R"({"wrap": "clamp", "composition": "add"})");
    b.block(b.init, "VelocitySpherical");
    b.block(b.init, "VelocityTangent", R"({"composition": "add"})");
    return b.g;
}

// three outputs, each with an orientation of its own, and a camera fade
inline graph::Graph orient() {
    Builder b("g_orient", R"({"capacity": 64})", 3);
    b.lifetime(R"({"value": [2]})");
    b.block(b.init, "PositionCircle");
    b.block(b.init, "VelocityRandom");
    b.block(b.outputs[0], "Orient", R"({"mode": "fixed_axis"})");
    b.block(b.outputs[1], "Orient", R"({"mode": "look_at_position"})");
    b.block(b.outputs[2], "Orient", R"({"mode": "advanced", "axes": "xy"})");
    for (const std::string& o : b.outputs) b.block(o, "CameraFade");
    return b.g;
}

// the mesh, skinned mesh and point cache samplers on the literal assets kSampleMesh and kSamplePoints (both forms; graph_ops binds them)
inline constexpr const char* kSampleMesh = "00000000000b0001";
inline constexpr const char* kSamplePoints = "00000000000b0002";
inline graph::Graph samplers() {
    Builder b("g_samplers", R"({"capacity": 128})");
    b.lifetime(R"({"value": [2]})");
    const std::string mesh = std::string(R"({"asset": ")") + kSampleMesh + "\"}", points = std::string(R"({"asset": ")") + kSamplePoints + "\"}";
    b.input(b.block(b.init, "PositionMesh", R"({"placement": "surface"})"), "mesh", mesh);
    b.input(b.block(b.init, "PositionSkinnedMesh", R"({"placement": "edge", "composition": "add"})"), "mesh", mesh);
    b.input(b.block(b.init, "PositionPointCache", R"({"composition": "add"})"), "point_cache", points);
    b.input(b.block(b.init, "PositionMesh", R"({"placement": "vertex", "spawn": "custom", "composition": "add"})"), "mesh", mesh);
    b.block(b.init, "VelocityRandom");
    const std::string id = b.node("GetAttribute", R"({"attribute": "particleId"})");
    const std::string sm = b.node("SampleMesh", R"({"placement": "surface"})"), ss = b.node("SampleSkinnedMesh", R"({"placement": "edge"})"), sp = b.node("SamplePointCache");
    b.input(sm, "mesh", mesh);
    b.input(ss, "mesh", mesh);
    b.input(sp, "point_cache", points);
    b.wire(id, "value", sm, "index");
    b.wire(id, "value", ss, "index");
    b.wire(id, "value", sp, "index");
    b.wire(sm, "color", b.block(b.init, "SetAttribute", R"({"attribute": "color"})"), "value");
    b.wire(sp, "color", b.block(b.init, "SetAttribute", R"({"attribute": "color", "composition": "multiply"})"), "value");
    b.wire(ss, "uv", b.block(b.init, "SetAttribute", R"({"attribute": "texIndex"})"), "value");
    b.wire(sp, "count", b.block(b.init, "SetAttribute", R"({"attribute": "size"})"), "value");
    b.wire(ss, "normal", b.block(b.update, "SetAttribute", R"({"attribute": "velocity", "composition": "add"})"), "value");
    b.wire(sm, "position", b.block(b.update, "SetAttribute", R"({"attribute": "targetPosition"})"), "value");
    b.block(b.update, "Gravity");
    return b.g;
}

// every sampler that has the GPU form alone: 3D and cube textures, the signed distance field's sample, position, conform and collision,
// the vector field, the scene's depth and colour and the position on the depth, on the literal assets below
inline constexpr const char* kSampleVolume = "00000000000c0001";
inline constexpr const char* kSampleCube = "00000000000c0002";
inline constexpr const char* kSampleSdf = "00000000000c0003";
inline graph::Graph gpu_samplers() {
    Builder b("g_gpu_samplers", R"({"capacity": 64, "space": "world"})");
    b.lifetime(R"({"value": [2]})");
    const auto asset = [](const char* id) { return std::string(R"({"asset": ")") + id + "\"}"; };
    const std::string field = R"({"value": [0, 0, 0, 0, 0, 0, 2, 2, 2]})";
    const std::string place = b.block(b.init, "PositionSdf", R"({"placement": "surface"})");
    b.input(place, "sdf", asset(kSampleSdf));
    b.input(place, "field", field);
    const std::string depth = b.block(b.init, "PositionDepth", R"({"mode": "sequential", "cull": "none", "composition": "add"})");
    b.input(depth, "depth_offset", R"({"value": [0.5]})");
    const std::string pos = b.node("GetAttribute", R"({"attribute": "position"})");
    const std::string vol = b.node("SampleTexture3D"), cube = b.node("SampleCubemap"), sdf = b.node("SampleSdf"), scene = b.node("SampleSceneColor"), sd = b.node("SampleSceneDepth");
    b.input(vol, "texture", asset(kSampleVolume));
    b.input(cube, "cubemap", asset(kSampleCube));
    b.input(sdf, "sdf", asset(kSampleSdf));
    b.input(sdf, "field", field);
    b.wire(pos, "value", vol, "uvw");
    b.wire(pos, "value", cube, "direction");
    b.wire(pos, "value", sdf, "position");
    b.wire(vol, "out", b.block(b.init, "SetAttribute", R"({"attribute": "color"})"), "value");
    b.wire(cube, "out", b.block(b.init, "SetAttribute", R"({"attribute": "color", "composition": "add"})"), "value");
    b.wire(scene, "color", b.block(b.init, "SetAttribute", R"({"attribute": "color", "composition": "multiply"})"), "value");
    b.wire(sdf, "distance", b.block(b.init, "SetAttribute", R"({"attribute": "size"})"), "value");
    b.wire(sd, "depth", b.block(b.init, "SetAttribute", R"({"attribute": "alpha"})"), "value");
    const std::string conform = b.block(b.update, "ConformToSdf");
    b.input(conform, "sdf", asset(kSampleSdf));
    b.input(conform, "field", field);
    const std::string vf = b.block(b.update, "VectorFieldForce", R"({"encoding": "unsigned_normalized", "mode": "absolute"})");
    b.input(vf, "field_texture", asset(kSampleVolume));
    b.input(vf, "field", field);
    const std::string collide = b.block(b.update, "CollideSdf");
    b.input(collide, "sdf", asset(kSampleSdf));
    b.input(collide, "field", field);
    return b.g;
}

struct Named { const char* name; graph::Graph (*make)(); };
inline std::vector<Named> all() { return {{"g_basic", &basic}, {"g_forces", &forces}, {"g_math", &math}, {"g_shapes", &shapes}, {"g_orient", &orient}}; }

}  // namespace jage::vfx::test_graphs
