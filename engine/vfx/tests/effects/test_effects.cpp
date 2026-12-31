// The VFX graph test effects and their textures (manual 49, "Test effects"); strict code, so the textures are the same bytes everywhere.
#include "jage/vfx/test_effects.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>

#include "jage/core/detmath.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/vfx/graph_tools.hpp"

namespace jage::vfx::graph {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::array<std::string_view, 4> kGraphs = {"test-fire", "test-smoke", "test-water-jet", "test-sparks"};
constexpr std::string_view kFlame = "textures/flame-flipbook.png", kSmoke = "textures/smoke-flipbook.png",
                           kSmokePos = "textures/smoke-flipbook-pos.png", kSmokeNeg = "textures/smoke-flipbook-neg.png",
                           kDroplet = "textures/water-droplet.png", kDropletNormal = "textures/water-droplet-normal.png", kSpark = "textures/spark-streak.png";
constexpr std::array<std::string_view, 7> kTextures = {kFlame, kSmoke, kSmokePos, kSmokeNeg, kDroplet, kDropletNormal, kSpark};

Value parse(std::string_view text) {
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) return Value();
    return v;
}

// One batch of edit operations; every call returns the "$k" reference of the operation it added.
struct Ops {
    Array ops;
    std::string push(Object o) {
        ops.emplace_back(Value(std::move(o)));
        return "$" + std::to_string(ops.size() - 1);
    }
    std::string context(std::string_view kind, double x, double y, std::string_view settings = "{}") {
        return push({{"op", Value("add_context")}, {"kind", Value(std::string(kind))}, {"x", Value(x)}, {"y", Value(y)}, {"settings", parse(settings)}});
    }
    std::string block(const std::string& ctx, std::string_view kind, std::string_view settings = "{}") {
        return push({{"op", Value("add_block")}, {"context", Value(ctx)}, {"kind", Value(std::string(kind))}, {"settings", parse(settings)}});
    }
    std::string node(std::string_view kind, double x, double y, std::string_view settings = "{}") {
        return push({{"op", Value("add_node")}, {"kind", Value(std::string(kind))}, {"x", Value(x)}, {"y", Value(y)}, {"settings", parse(settings)}});
    }
    void input(const std::string& node, std::string_view port, std::string_view value) {
        (void)push({{"op", Value("set_input")}, {"node", Value(node)}, {"port", Value(std::string(port))}, {"value", parse(value)}});
    }
    void setting(const std::string& node, std::string_view key, Value value) {
        (void)push({{"op", Value("set_setting")}, {"node", Value(node)}, {"key", Value(std::string(key))}, {"value", std::move(value)}});
    }
    void flow(const std::string& from, int from_slot, const std::string& to, int to_slot) {
        (void)push({{"op", Value("connect_flow")}, {"from", Value(Array{Value(from), Value(static_cast<std::int64_t>(from_slot))})},
                    {"to", Value(Array{Value(to), Value(static_cast<std::int64_t>(to_slot))})}});
    }
    void wire(const std::string& from, std::string_view out, const std::string& to, std::string_view in) {
        (void)push({{"op", Value("connect")}, {"from", Value(Array{Value(from), Value(std::string(out))})}, {"to", Value(Array{Value(to), Value(std::string(in))})}});
    }
    void wire_field(const std::string& from, std::string_view out, const std::string& to, std::string_view in, int field) {
        (void)push({{"op", Value("connect")}, {"from", Value(Array{Value(from), Value(std::string(out))})},
                    {"to", Value(Array{Value(to), Value(std::string(in)), Value(static_cast<std::int64_t>(field))})}});
    }
    // an exposed property with its default and range, and the Property operator that reads it
    std::string property(std::string_view type, std::string_view name, std::string_view value, double lo, double hi, double x, double y, bool hdr = false) {
        const std::string p = push({{"op", Value("add_property")}, {"type", Value(std::string(type))}, {"name", Value(std::string(name))}});
        (void)push({{"op", Value("set_property")}, {"property", Value(p)}, {"field", Value("value")}, {"value", parse(value)}});
        if (lo < hi) (void)push({{"op", Value("set_property")}, {"property", Value(p)}, {"field", Value("range")}, {"value", Value(Array{Value(lo), Value(hi)})}});
        if (hdr) (void)push({{"op", Value("set_property")}, {"property", Value(p)}, {"field", Value("hdr")}, {"value", Value(true)}});
        (void)push({{"op", Value("set_property")}, {"property", Value(p)}, {"field", Value("category")}, {"value", Value("Effect")}});
        return node("Property", x, y, "{\"property\": \"" + p + "\"}");
    }
    void tier(std::string_view row, const std::string& node, std::string_view key, Value value) {
        (void)push({{"op", Value("set_tier")}, {"row", Value(std::string(row))}, {"node", Value(node)}, {"key", Value(std::string(key))}, {"value", std::move(value)}});
    }
    // a looping spawn context with a constant rate, its rate an input value or wired from `rate_from`
    std::string spawn(double x, double y, std::string_view rate, const std::string& rate_from = {}, std::string_view out = "value") {
        const std::string s = context("Spawn", x, y);
        const std::string r = block(s, "ConstantRate");
        if (rate_from.empty()) input(r, "rate", rate);
        else wire(rate_from, out, r, "rate");
        return s;
    }
    std::string set(const std::string& ctx, std::string_view attribute, std::string_view value) {
        const std::string b = block(ctx, "SetAttribute", "{\"attribute\": \"" + std::string(attribute) + "\"}");
        input(b, "value", value);
        return b;
    }
    std::string random(const std::string& ctx, std::string_view attribute, std::string_view lo, std::string_view hi, std::string_view composition = "overwrite") {
        const std::string b = block(ctx, "SetAttribute", "{\"attribute\": \"" + std::string(attribute) + "\", \"random\": \"uniform\", \"composition\": \"" + std::string(composition) + "\"}");
        input(b, "min", lo);
        input(b, "max", hi);
        return b;
    }
    // an attribute multiplied by what `from` gives
    void scale_by(const std::string& ctx, std::string_view attribute, const std::string& from, std::string_view out = "value") {
        const std::string b = block(ctx, "SetAttribute", "{\"attribute\": \"" + std::string(attribute) + "\", \"composition\": \"multiply\"}");
        wire(from, out, b, "value");
    }
    void output(const std::string& out, std::string_view settings) {
        const Value s = parse(settings);
        for (const auto& [k, v] : s.as_object()) setting(out, k, v);
    }
};

// The exposed parameters every effect has: Rate, Size, Color, Wind and Strength, in that order.
struct Params { std::string rate, size, color, wind, strength; };
Params params(Ops& o, std::string_view rate, double rate_max, std::string_view color, std::string_view wind) {
    Params p;
    p.rate = o.property("float", "Rate", rate, 0, rate_max, -900, 0);
    p.size = o.property("float", "Size", R"({"value": [1]})", 0.1, 4, -900, 120);
    p.color = o.property("color", "Color", color, 0, 0, -900, 240, true);
    p.wind = o.property("vector3", "Wind", wind, 0, 0, -900, 360);
    p.strength = o.property("float", "Strength", R"({"value": [1]})", 0, 3, -900, 480);
    return p;
}

// Flames from a flipbook rising from a fire bed, an additive glow at its base and embers carried up.
void fire(Ops& o) {
    const Params p = params(o, R"({"value": [44]})", 200, R"({"value": [1, 0.62, 0.32, 1]})", R"({"value": [0, 0, 0]})");
    // flames
    const std::string s = o.spawn(0, 0, "", p.rate);
    const std::string init = o.context("Initialize", 0, 200, R"({"system": "flames", "capacity": 192})");
    o.input(init, "bounds_center", R"({"value": [0, 1.2, 0]})");
    o.input(init, "bounds_size", R"({"value": [4, 4, 4]})");
    o.flow(s, 0, init, 0);
    o.random(init, "lifetime", R"({"value": [0.75]})", R"({"value": [1.15]})");
    const std::string bed = o.block(init, "PositionCircle", R"({"placement": "volume"})");
    o.input(bed, "circle", R"({"value": [0, 0.05, 0, 0, 0, 0, 0.32]})");
    const std::string up = o.block(init, "VelocityDirection", R"({"speed_mode": "random"})");
    o.input(up, "speed", R"({"value": [0.7]})");
    o.input(up, "speed_max", R"({"value": [1.3]})");
    o.scale_by(init, "velocity", p.strength);
    o.random(init, "size", R"({"value": [0.62]})", R"({"value": [0.95]})");
    o.scale_by(init, "size", p.size);
    o.random(init, "angle", R"({"value": [0, 0, -14]})", R"({"value": [0, 0, 14]})");
    o.set(init, "pivot", R"({"value": [0, -0.3, 0]})");
    o.random(init, "texIndex", R"({"value": [0]})", R"({"value": [16]})");
    const std::string update = o.context("Update", 0, 700);
    o.flow(init, 0, update, 0);
    const std::string lift = o.block(update, "Gravity");
    o.input(lift, "force", R"({"value": [0, 1.6, 0], "space": "world"})");
    o.scale_by(update, "velocity", p.strength);
    const std::string wind = o.block(update, "Force");
    o.wire(p.wind, "value", wind, "force");
    const std::string turb = o.block(update, "Turbulence");
    o.input(turb, "intensity", R"({"value": [1.1]})");
    o.input(turb, "frequency", R"({"value": [1.6]})");
    o.input(turb, "octaves", R"({"value": [2]})");
    const std::string drag = o.block(update, "LinearDrag");
    o.input(drag, "drag", R"({"value": [0.9]})");
    const std::string fb = o.block(update, "FlipbookPlayer");
    o.input(fb, "frame_rate", R"({"value": [22]})");
    const std::string out = o.context("OutputQuad", 0, 1100);
    o.flow(update, 0, out, 0);
    const std::string grow = o.block(out, "AttributeFromCurve", R"({"attribute": "size", "composition": "multiply"})");
    o.input(grow, "curve", R"({"curve": [[0, 0.45, 3.2, 3.2], [0.28, 1, 0, 0], [1, 0.4, -0.9, -0.9]]})");
    const std::string heat = o.block(out, "AttributeFromCurve", R"({"attribute": "color"})");
    o.input(heat, "gradient", R"({"gradient": {"colors": [[0, 1, 0.97, 0.86], [0.3, 1, 0.78, 0.48], [0.65, 1, 0.42, 0.16], [1, 0.55, 0.14, 0.05]], "alphas": [[0, 0], [0.08, 1], [0.6, 0.85], [1, 0]]}})");
    o.scale_by(out, "color", p.color);
    o.output(out, R"({"blend": "additive", "texture": "textures/flame-flipbook.png", "flipbook_x": 4, "flipbook_y": 4, "flipbook_blend": true, "soft": true, "brightness": 1.8})");
    o.input(out, "soft_distance", R"({"value": [0.35]})");
    o.tier("low", init, "capacity", Value(std::int64_t{112}));
    o.tier("low", init, "spawn_scale", Value(0.65));
    o.tier("low", out, "soft", Value(false));
    o.tier("low", out, "flipbook_blend", Value(false));
    o.tier("low", out, "max_size_on_screen", Value(0.3));
    // glow
    const std::string gs = o.spawn(400, 0, R"({"value": [16]})");
    const std::string gi = o.context("Initialize", 400, 200, R"({"system": "glow", "capacity": 24})");
    o.input(gi, "bounds_center", R"({"value": [0, 0.4, 0]})");
    o.input(gi, "bounds_size", R"({"value": [3, 2, 3]})");
    o.flow(gs, 0, gi, 0);
    o.random(gi, "lifetime", R"({"value": [0.35]})", R"({"value": [0.6]})");
    const std::string gp = o.block(gi, "PositionSphere", R"({"placement": "volume"})");
    o.input(gp, "sphere", R"({"value": [0, 0.3, 0, 0.12]})");
    o.random(gi, "size", R"({"value": [1.3]})", R"({"value": [1.7]})");
    o.scale_by(gi, "size", p.size);
    o.set(gi, "color", R"({"value": [1, 0.5, 0.16]})");
    o.scale_by(gi, "color", p.color);
    const std::string gu = o.context("Update", 400, 500);
    o.flow(gi, 0, gu, 0);
    const std::string go = o.context("OutputQuad", 400, 700);
    o.flow(gu, 0, go, 0);
    const std::string pulse = o.block(go, "AttributeFromCurve", R"({"attribute": "alpha"})");
    o.input(pulse, "curve", R"({"curve": [[0, 0, 2.4, 2.4], [0.35, 0.42, 0, 0], [1, 0, -0.8, -0.8]]})");
    o.output(go, R"({"blend": "additive", "soft": true, "brightness": 1.3})");
    o.input(go, "soft_distance", R"({"value": [0.6]})");
    o.tier("low", go, "soft", Value(false));
    // embers
    const std::string ember_rate = o.node("Multiply", 400, -150);
    o.wire(p.rate, "value", ember_rate, "a");
    o.input(ember_rate, "b", R"({"value": [0.3]})");
    const std::string es = o.spawn(800, 0, "", ember_rate, "out");
    const std::string ei = o.context("Initialize", 800, 200, R"({"system": "embers", "capacity": 96})");
    o.input(ei, "bounds_center", R"({"value": [0, 2.5, 0]})");
    o.input(ei, "bounds_size", R"({"value": [6, 6, 6]})");
    o.flow(es, 0, ei, 0);
    o.random(ei, "lifetime", R"({"value": [1.2]})", R"({"value": [2.4]})");
    const std::string ep = o.block(ei, "PositionCircle", R"({"placement": "volume"})");
    o.input(ep, "circle", R"({"value": [0, 0.35, 0, 0, 0, 0, 0.3]})");
    const std::string ev = o.block(ei, "VelocityDirection", R"({"speed_mode": "random"})");
    o.input(ev, "speed", R"({"value": [1.2]})");
    o.input(ev, "speed_max", R"({"value": [2.6]})");
    o.scale_by(ei, "velocity", p.strength);
    o.random(ei, "size", R"({"value": [0.035]})", R"({"value": [0.06]})");
    o.scale_by(ei, "size", p.size);
    const std::string eu = o.context("Update", 800, 600);
    o.flow(ei, 0, eu, 0);
    const std::string eturb = o.block(eu, "Turbulence");
    o.input(eturb, "intensity", R"({"value": [3]})");
    o.input(eturb, "frequency", R"({"value": [0.8]})");
    const std::string ewind = o.block(eu, "Force");
    o.wire(p.wind, "value", ewind, "force");
    const std::string edrag = o.block(eu, "LinearDrag");
    o.input(edrag, "drag", R"({"value": [0.6]})");
    const std::string eo = o.context("OutputQuad", 800, 900);
    o.flow(eu, 0, eo, 0);
    const std::string ec = o.block(eo, "AttributeFromCurve", R"({"attribute": "color"})");
    o.input(ec, "gradient", R"({"gradient": {"colors": [[0, 1, 0.85, 0.5], [0.5, 1, 0.45, 0.1], [1, 0.8, 0.15, 0.03]], "alphas": [[0, 0], [0.1, 1], [0.7, 0.9], [1, 0]]}})");
    o.scale_by(eo, "color", p.color);
    o.output(eo, R"({"blend": "additive", "brightness": 4})");
    o.tier("low", ei, "enabled", Value(false));
}

// Dark smoke that rises, billows, spreads and thins out, lit by the scene and soft against it.
void smoke(Ops& o) {
    const Params p = params(o, R"({"value": [12]})", 80, R"({"value": [0.17, 0.16, 0.16, 1]})", R"({"value": [0.6, 0, 0.2]})");
    const std::string s = o.spawn(0, 0, "", p.rate);
    const std::string init = o.context("Initialize", 0, 200, R"({"system": "smoke", "capacity": 96})");
    o.input(init, "bounds_center", R"({"value": [2, 5.5, 0.5]})");
    o.input(init, "bounds_size", R"({"value": [14, 12, 14]})");
    o.flow(s, 0, init, 0);
    o.random(init, "lifetime", R"({"value": [4.2]})", R"({"value": [6]})");
    const std::string src = o.block(init, "PositionSphere", R"({"placement": "volume"})");
    o.input(src, "sphere", R"({"value": [0, 0.25, 0, 0.35]})");
    const std::string up = o.block(init, "VelocityDirection", R"({"speed_mode": "random"})");
    o.input(up, "speed", R"({"value": [0.8]})");
    o.input(up, "speed_max", R"({"value": [1.25]})");
    o.input(up, "direction_blend", R"({"value": [0.18]})");
    o.scale_by(init, "velocity", p.strength);
    o.random(init, "size", R"({"value": [0.6]})", R"({"value": [0.9]})");
    o.scale_by(init, "size", p.size);
    o.random(init, "angle", R"({"value": [0, 0, 0]})", R"({"value": [0, 0, 360]})");
    o.random(init, "angularVelocity", R"({"value": [0, 0, -22]})", R"({"value": [0, 0, 22]})");
    o.random(init, "texIndex", R"({"value": [0]})", R"({"value": [16]})");
    const std::string update = o.context("Update", 0, 700);
    o.flow(init, 0, update, 0);
    const std::string lift = o.block(update, "Gravity");
    o.input(lift, "force", R"({"value": [0, 0.75, 0], "space": "world"})");
    const std::string wind = o.block(update, "Force");
    o.wire(p.wind, "value", wind, "force");
    o.input(wind, "drag", R"({"value": [0.35]})");
    o.setting(wind, "mode", Value("relative"));
    const std::string turb = o.block(update, "Turbulence");
    o.input(turb, "intensity", R"({"value": [0.45]})");
    o.input(turb, "frequency", R"({"value": [0.45]})");
    o.input(turb, "octaves", R"({"value": [2]})");
    const std::string drag = o.block(update, "LinearDrag");
    o.input(drag, "drag", R"({"value": [0.12]})");
    const std::string fb = o.block(update, "FlipbookPlayer");
    o.input(fb, "frame_rate", R"({"value": [2.5]})");
    const std::string out = o.context("OutputQuad", 0, 1100);
    o.flow(update, 0, out, 0);
    const std::string grow = o.block(out, "AttributeFromCurve", R"({"attribute": "size", "composition": "multiply"})");
    o.input(grow, "curve", R"({"curve": [[0, 0.45, 2.4, 2.4], [0.35, 1.25, 1.6, 1.6], [1, 2.9, 1.4, 1.4]]})");
    const std::string tone = o.block(out, "AttributeFromCurve", R"({"attribute": "color"})");
    o.input(tone, "gradient", R"({"gradient": {"colors": [[0, 0.62, 0.58, 0.55], [0.35, 1, 1, 1], [1, 1.35, 1.35, 1.38]], "alphas": [[0, 0], [0.07, 0.82], [0.45, 0.62], [1, 0]]}})");
    o.scale_by(out, "color", p.color);
    o.output(out, R"({"blend": "alpha", "sort": "distance", "shading": "six_way", "texture": "textures/smoke-flipbook.png",)"
                  R"( "positive_lightmap": "textures/smoke-flipbook-pos.png", "negative_lightmap": "textures/smoke-flipbook-neg.png",)"
                  R"( "absorption": 0.35, "ambient": 1, "flipbook_x": 4, "flipbook_y": 4, "flipbook_blend": true, "soft": true, "smoothness": 0.05, "metallic": 0})");
    o.input(out, "soft_distance", R"({"value": [0.8]})");
    o.tier("low", init, "capacity", Value(std::int64_t{56}));
    o.tier("low", init, "spawn_scale", Value(0.6));
    o.tier("low", out, "soft", Value(false));
    o.tier("low", out, "flipbook_blend", Value(false));
    o.tier("low", out, "shading", Value("unlit"));
    o.tier("low", out, "max_size_on_screen", Value(0.35));
}

// A hose's stream: droplets on a parabola that splash where they hit the ground plane or the scene, throwing spray and mist.
void water_jet(Ops& o) {
    const Params p = params(o, R"({"value": [520]})", 1500, R"({"value": [0.8, 0.9, 1, 1]})", R"({"value": [0, 0, 0]})");
    const std::string s = o.spawn(0, 0, "", p.rate);
    const std::string init = o.context("Initialize", 0, 200, R"({"system": "jet", "capacity": 1100})");
    o.input(init, "bounds_center", R"({"value": [0, 0.5, 4.5]})");
    o.input(init, "bounds_size", R"({"value": [5, 5, 12]})");
    o.flow(s, 0, init, 0);
    o.random(init, "lifetime", R"({"value": [1.7]})", R"({"value": [2.1]})");
    const std::string nozzle = o.block(init, "PositionSphere", R"({"placement": "volume"})");
    o.input(nozzle, "sphere", R"({"value": [0, 0, 0, 0.035]})");
    const std::string aim = o.block(init, "VelocityDirection", R"({"speed_mode": "random"})");
    o.input(aim, "direction", R"({"value": [0, 0.34, 0.94]})");
    o.input(aim, "speed", R"({"value": [8.6]})");
    o.input(aim, "speed_max", R"({"value": [9.2]})");
    o.random(init, "velocity", R"({"value": [-0.22, -0.22, -0.22]})", R"({"value": [0.22, 0.22, 0.22]})", "add");
    o.scale_by(init, "velocity", p.strength);
    o.random(init, "size", R"({"value": [0.045]})", R"({"value": [0.075]})");
    o.scale_by(init, "size", p.size);
    o.set(init, "scale", R"({"value": [1, 5.5, 1]})");
    o.set(init, "color", R"({"value": [1, 1, 1]})");
    o.scale_by(init, "color", p.color);
    const std::string update = o.context("Update", 0, 800);
    o.flow(init, 0, update, 0);
    const std::string gravity = o.block(update, "Gravity");
    o.input(gravity, "force", R"({"value": [0, -9.81, 0], "space": "world"})");
    const std::string wind = o.block(update, "Force");
    o.wire(p.wind, "value", wind, "force");
    const std::string drag = o.block(update, "LinearDrag");
    o.input(drag, "drag", R"({"value": [0.12]})");
    const std::string ground = o.block(update, "CollidePlane");
    o.input(ground, "plane", R"({"value": [0, 0, 0, 0, 1, 0], "space": "world"})");
    o.input(ground, "bounce", R"({"value": [0.05]})");
    o.input(ground, "lifetime_loss", R"({"value": [1]})");
    o.input(ground, "radius", R"({"value": [0]})");
    const std::string scene = o.block(update, "CollideDepth");
    o.input(scene, "bounce", R"({"value": [0.05]})");
    o.input(scene, "lifetime_loss", R"({"value": [1]})");
    o.input(scene, "radius", R"({"value": [0]})");
    const std::string spray_hit = o.block(update, "TriggerEventOnCollide");
    o.input(spray_hit, "count", R"({"value": [2]})");
    const std::string mist_hit = o.block(update, "TriggerEventOnCollide");
    const std::string out = o.context("OutputQuad", 0, 1300);
    o.flow(update, 0, out, 0);
    const std::string fade = o.block(out, "AttributeFromCurve", R"({"attribute": "alpha"})");
    o.input(fade, "curve", R"({"curve": [[0, 0.4, 0, 0], [0.04, 0.72, 0, 0], [0.85, 0.65, 0, 0], [1, 0, -5, -5]]})");
    o.output(out, R"({"blend": "alpha", "sort": "off", "orientation": "along_velocity", "shading": "lit", "texture": "textures/water-droplet.png",)"
                  R"( "normal_map": "textures/water-droplet-normal.png", "smoothness": 0.92, "brightness": 1.5})");
    o.tier("low", init, "capacity", Value(std::int64_t{640}));
    o.tier("low", init, "spawn_scale", Value(0.6));
    o.tier("low", out, "shading", Value("unlit"));
    // spray thrown up where a droplet lands
    const std::string se = o.context("GPUEvent", 400, 800);
    (void)o.push({{"op", Value("connect_flow")}, {"from", Value(Array{Value(spray_hit), Value(std::int64_t{0})})}, {"to", Value(Array{Value(se), Value(std::int64_t{0})})}});
    const std::string si = o.context("Initialize", 400, 1000, R"({"system": "spray", "capacity": 512})");
    o.input(si, "bounds_center", R"({"value": [0, 0.5, 6]})");
    o.input(si, "bounds_size", R"({"value": [7, 4, 12]})");
    o.flow(se, 0, si, 0);
    (void)o.block(si, "InheritSource", R"({"attribute": "position"})");
    o.random(si, "lifetime", R"({"value": [0.35]})", R"({"value": [0.7]})");
    const std::string sv = o.block(si, "VelocityRandom", R"({"speed_mode": "random"})");
    o.input(sv, "speed", R"({"value": [0.8]})");
    o.input(sv, "speed_max", R"({"value": [2.2]})");
    o.random(si, "velocity", R"({"value": [0, 1.2, 0]})", R"({"value": [0, 2.6, 0]})", "add");
    o.random(si, "size", R"({"value": [0.025]})", R"({"value": [0.05]})");
    o.scale_by(si, "size", p.size);
    o.set(si, "color", R"({"value": [1, 1, 1]})");
    o.scale_by(si, "color", p.color);
    const std::string su = o.context("Update", 400, 1500);
    o.flow(si, 0, su, 0);
    const std::string sg = o.block(su, "Gravity");
    o.input(sg, "force", R"({"value": [0, -9.81, 0], "space": "world"})");
    const std::string sd = o.block(su, "LinearDrag");
    o.input(sd, "drag", R"({"value": [0.8]})");
    const std::string so = o.context("OutputQuad", 400, 1800);
    o.flow(su, 0, so, 0);
    const std::string sf = o.block(so, "AttributeFromCurve", R"({"attribute": "alpha"})");
    o.input(sf, "curve", R"({"curve": [[0, 0.85, 0, 0], [0.6, 0.7, 0, 0], [1, 0, -2.5, -2.5]]})");
    o.output(so, R"({"blend": "alpha", "sort": "off", "shading": "lit", "texture": "textures/water-droplet.png", "normal_map": "textures/water-droplet-normal.png", "smoothness": 0.92, "brightness": 1.5})");
    o.tier("low", si, "capacity", Value(std::int64_t{256}));
    o.tier("low", so, "shading", Value("unlit"));
    // mist where it lands
    const std::string me = o.context("GPUEvent", 800, 800);
    (void)o.push({{"op", Value("connect_flow")}, {"from", Value(Array{Value(mist_hit), Value(std::int64_t{0})})}, {"to", Value(Array{Value(me), Value(std::int64_t{0})})}});
    const std::string mi = o.context("Initialize", 800, 1000, R"({"system": "mist", "capacity": 96})");
    o.input(mi, "bounds_center", R"({"value": [0, 0.8, 6]})");
    o.input(mi, "bounds_size", R"({"value": [8, 4, 12]})");
    o.flow(me, 0, mi, 0);
    (void)o.block(mi, "InheritSource", R"({"attribute": "position"})");
    o.random(mi, "lifetime", R"({"value": [0.6]})", R"({"value": [1]})");
    const std::string mv = o.block(mi, "VelocityRandom", R"({"speed_mode": "random"})");
    o.input(mv, "speed", R"({"value": [0.2]})");
    o.input(mv, "speed_max", R"({"value": [0.6]})");
    o.random(mi, "velocity", R"({"value": [0, 0.3, 0]})", R"({"value": [0, 0.7, 0]})", "add");
    o.random(mi, "size", R"({"value": [0.18]})", R"({"value": [0.3]})");
    o.scale_by(mi, "size", p.size);
    o.random(mi, "angle", R"({"value": [0, 0, 0]})", R"({"value": [0, 0, 360]})");
    o.random(mi, "texIndex", R"({"value": [0]})", R"({"value": [16]})");
    o.set(mi, "color", R"({"value": [1, 1, 1]})");
    o.scale_by(mi, "color", p.color);
    const std::string mu = o.context("Update", 800, 1500);
    o.flow(mi, 0, mu, 0);
    const std::string md = o.block(mu, "LinearDrag");
    o.input(md, "drag", R"({"value": [1.5]})");
    const std::string mw = o.block(mu, "Force");
    o.wire(p.wind, "value", mw, "force");
    const std::string mo = o.context("OutputQuad", 800, 1800);
    o.flow(mu, 0, mo, 0);
    const std::string mg = o.block(mo, "AttributeFromCurve", R"({"attribute": "size", "composition": "multiply"})");
    o.input(mg, "curve", R"({"curve": [[0, 0.6, 1.6, 1.6], [1, 2, 0.8, 0.8]]})");
    const std::string mf = o.block(mo, "AttributeFromCurve", R"({"attribute": "alpha"})");
    o.input(mf, "curve", R"({"curve": [[0, 0, 2, 2], [0.2, 0.2, 0, 0], [1, 0, -0.3, -0.3]]})");
    o.output(mo, R"({"blend": "alpha", "sort": "distance", "shading": "lit", "texture": "textures/smoke-flipbook.png", "flipbook_x": 4, "flipbook_y": 4, "soft": true, "smoothness": 0.2})");
    o.input(mo, "soft_distance", R"({"value": [0.4]})");
    o.tier("low", mi, "enabled", Value(false));
}

// Fast short streaks thrown from a point in pops and a steady trickle, falling and bouncing off the ground.
void sparks(Ops& o) {
    const Params p = params(o, R"({"value": [50]})", 400, R"({"value": [1, 0.68, 0.36, 1]})", R"({"value": [0, 0, 0]})");
    const std::string s = o.spawn(0, 0, "", p.rate);
    const std::string pops = o.block(s, "PeriodicBurst", R"({"count_mode": "random", "period_mode": "random"})");
    o.input(pops, "count", R"({"value": [12]})");
    o.input(pops, "count_max", R"({"value": [28]})");
    o.input(pops, "period", R"({"value": [0.35]})");
    o.input(pops, "period_max", R"({"value": [0.9]})");
    const std::string init = o.context("Initialize", 0, 200, R"({"system": "sparks", "capacity": 256})");
    o.input(init, "bounds_center", R"({"value": [0, 1.2, 0]})");
    o.input(init, "bounds_size", R"({"value": [7, 5, 7]})");
    o.flow(s, 0, init, 0);
    o.random(init, "lifetime", R"({"value": [0.35]})", R"({"value": [0.85]})");
    const std::string src = o.block(init, "PositionSphere", R"({"placement": "volume"})");
    o.input(src, "sphere", R"({"value": [0, 0.15, 0, 0.1]})");
    const std::string throwv = o.block(init, "VelocityRandom", R"({"speed_mode": "random"})");
    o.input(throwv, "speed", R"({"value": [2.2]})");
    o.input(throwv, "speed_max", R"({"value": [5.5]})");
    o.random(init, "velocity", R"({"value": [0, 1.8, 0]})", R"({"value": [0, 3.6, 0]})", "add");
    o.scale_by(init, "velocity", p.strength);
    o.random(init, "size", R"({"value": [0.045]})", R"({"value": [0.07]})");
    o.scale_by(init, "size", p.size);
    const std::string update = o.context("Update", 0, 800);
    o.flow(init, 0, update, 0);
    const std::string gravity = o.block(update, "Gravity");
    o.input(gravity, "force", R"({"value": [0, -9.81, 0], "space": "world"})");
    const std::string wind = o.block(update, "Force");
    o.wire(p.wind, "value", wind, "force");
    const std::string drag = o.block(update, "LinearDrag");
    o.input(drag, "drag", R"({"value": [0.7]})");
    const std::string turb = o.block(update, "Turbulence");
    o.input(turb, "intensity", R"({"value": [1.5]})");
    o.input(turb, "frequency", R"({"value": [2.5]})");
    const std::string ground = o.block(update, "CollidePlane");
    o.input(ground, "plane", R"({"value": [0, 0, 0, 0, 1, 0], "space": "world"})");
    o.input(ground, "bounce", R"({"value": [0.35]})");
    o.input(ground, "friction", R"({"value": [0.3]})");
    o.input(ground, "lifetime_loss", R"({"value": [0.25]})");
    o.input(ground, "radius", R"({"value": [0]})");
    const std::string out = o.context("OutputQuad", 0, 1300);
    o.flow(update, 0, out, 0);
    // a streak as long as 0.07 s of its flight, at least twice its width
    const std::string vel = o.node("GetAttribute", -400, 1300, R"({"attribute": "velocity"})");
    const std::string speed = o.node("Length", -300, 1300);
    o.wire(vel, "value", speed, "x");
    const std::string size = o.node("GetAttribute", -400, 1420, R"({"attribute": "size"})");
    const std::string travel = o.node("Multiply", -200, 1300);
    o.wire(speed, "out", travel, "a");
    o.input(travel, "b", R"({"value": [0.07]})");
    const std::string ratio = o.node("Divide", -100, 1300);
    o.wire(travel, "out", ratio, "a");
    o.wire(size, "value", ratio, "b");
    const std::string longer = o.node("Maximum", 0, 1450);
    o.wire(ratio, "out", longer, "a");
    o.input(longer, "b", R"({"value": [2]})");
    const std::string stretch = o.block(out, "SetAttribute", R"({"attribute": "scale"})");
    o.input(stretch, "value", R"({"value": [1, 1, 1]})");
    o.wire_field(longer, "out", stretch, "value", 1);
    const std::string heat = o.block(out, "AttributeFromCurve", R"({"attribute": "color"})");
    o.input(heat, "gradient", R"({"gradient": {"colors": [[0, 1, 1, 0.92], [0.35, 1, 0.82, 0.5], [0.75, 1, 0.45, 0.15], [1, 0.75, 0.16, 0.04]], "alphas": [[0, 1], [0.7, 1], [1, 0]]}})");
    o.scale_by(out, "color", p.color);
    o.output(out, R"({"blend": "additive", "orientation": "along_velocity", "texture": "textures/spark-streak.png", "brightness": 5})");
    // a faint halo around each spark
    const std::string halo = o.context("OutputQuad", 400, 1300);
    o.flow(update, 0, halo, 0);
    const std::string wide = o.block(halo, "SetAttribute", R"({"attribute": "size", "composition": "multiply"})");
    o.input(wide, "value", R"({"value": [4]})");
    const std::string hc = o.block(halo, "AttributeFromCurve", R"({"attribute": "color"})");
    o.input(hc, "gradient", R"({"gradient": {"colors": [[0, 1, 0.8, 0.45], [1, 1, 0.35, 0.08]], "alphas": [[0, 0.09], [0.7, 0.06], [1, 0]]}})");
    o.scale_by(halo, "color", p.color);
    o.output(halo, R"({"blend": "additive", "brightness": 1.5})");
    o.tier("low", init, "capacity", Value(std::int64_t{160}));
    o.tier("low", halo, "enabled", Value(false));
    o.tier("low", init, "spawn_scale", Value(0.7));
}

// ---- textures: value noise on an integer lattice, so the same texels on every machine ----

std::uint32_t mix32(std::uint32_t x) noexcept {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
float lattice(std::int32_t x, std::int32_t y, std::int32_t z, std::uint32_t seed) noexcept {
    const std::uint32_t h = mix32(static_cast<std::uint32_t>(x) * 0x8da6b343u ^ static_cast<std::uint32_t>(y) * 0xd8163841u ^ static_cast<std::uint32_t>(z) * 0xcb1ab31fu ^ seed);
    return static_cast<float>(h >> 8) * (1.0f / 16777216.0f);
}
float fade(float t) noexcept { return t * t * (3.0f - 2.0f * t); }
float clamp01(float t) noexcept { return std::clamp(t, 0.0f, 1.0f); }
float smoothstep(float a, float b, float x) noexcept { return fade(clamp01((x - a) / (b - a))); }
std::int32_t wrap(std::int32_t i, std::int32_t period) noexcept { return period > 0 ? ((i % period) + period) % period : i; }
// value noise in [0, 1]; x repeats after `px` lattice cells, y after `py` (0: no repeat)
float vnoise(float x, float y, float z, std::uint32_t seed, std::int32_t px, std::int32_t py) noexcept {
    const float fx = std::floor(x), fy = std::floor(y), fz = std::floor(z);
    const auto ix = core::saturate_cast<std::int32_t>(fx), iy = core::saturate_cast<std::int32_t>(fy), iz = core::saturate_cast<std::int32_t>(fz);
    const float tx = fade(x - fx), ty = fade(y - fy), tz = fade(z - fz);
    float c[2];
    for (int k = 0; k < 2; ++k) {
        const std::int32_t x0 = wrap(ix, px), x1 = wrap(ix + 1, px), y0 = wrap(iy, py), y1 = wrap(iy + 1, py);
        const float a = lattice(x0, y0, iz + k, seed), b = lattice(x1, y0, iz + k, seed), cc = lattice(x0, y1, iz + k, seed), d = lattice(x1, y1, iz + k, seed);
        const float ab = a + (b - a) * tx, cd = cc + (d - cc) * tx;
        c[k] = ab + (cd - ab) * ty;
    }
    return c[0] + (c[1] - c[0]) * tz;
}
float fbm(float x, float y, float z, std::uint32_t seed, int octaves, std::int32_t px, std::int32_t py) noexcept {
    float sum = 0, amp = 0.5f, norm = 0, f = 1;
    for (int o = 0; o < octaves; ++o) {
        sum += amp * vnoise(x * f, y * f, z * f, seed + static_cast<std::uint32_t>(o) * 101u, px * core::saturate_cast<std::int32_t>(f), py * core::saturate_cast<std::int32_t>(f));
        norm += amp;
        amp *= 0.5f;
        f *= 2.0f;
    }
    return sum / norm;
}
std::uint8_t byte(float v) noexcept { return core::saturate_cast<std::uint8_t>(std::floor(clamp01(v) * 255.0f + 0.5f)); }
float lerp(float a, float b, float t) noexcept { return a + (b - a) * t; }

constexpr std::uint32_t kSheet = 512, kFrame = 128, kFrames = 16;

assets::Image blank(std::uint32_t w, std::uint32_t h, bool srgb) {
    assets::Image img;
    img.width = w;
    img.height = h;
    img.srgb = srgb;
    img.pixels.assign(static_cast<std::size_t>(w) * h * 4, 0);
    return img;
}
void put(assets::Image& img, std::uint32_t x, std::uint32_t y, float r, float g, float b, float a) {
    std::uint8_t* p = &img.pixels[(static_cast<std::size_t>(y) * img.width + x) * 4];
    p[0] = byte(r); p[1] = byte(g); p[2] = byte(b); p[3] = byte(a);
}

// a looping 16-frame flame: x from -1 to 1, v from 0 at the bottom to 1 at the top; the noise rises by its period once per loop
float flame_density(float x, float v, float t) noexcept {
    const float rise = t * 2.0f;
    const float sway = fbm(x * 0.7f + 3.0f, v - rise, 0, 7, 2, 0, 2) - 0.5f;
    const float u = x + sway * 1.1f * v;
    const float base = smoothstep(0.0f, 0.22f, v);
    const float width = 0.82f * std::sqrt(clamp01(1.0f - v)) * (0.55f + 0.45f * base);
    const float body = smoothstep(0.0f, 0.75f, clamp01(1.0f - std::fabs(u) / width));
    const float detail = fbm(u * 2.4f + 11.0f, v * 2.0f - rise * 2.0f, 0, 19, 4, 0, 4);
    const float n = clamp01((detail - 0.28f) * 1.9f);
    const float d = body * (0.3f + 0.95f * n) - v * v * 0.9f * (1.0f - n);
    return clamp01(d * 1.5f) * smoothstep(0.0f, 0.06f, v);
}

assets::Image flame_sheet() {
    assets::Image img = blank(kSheet, kSheet, true);
    for (std::uint32_t f = 0; f < kFrames; ++f) {
        const float t = static_cast<float>(f) / static_cast<float>(kFrames);
        const std::uint32_t ox = (f % 4) * kFrame, oy = (f / 4) * kFrame;
        for (std::uint32_t y = 1; y + 1 < kFrame; ++y)
            for (std::uint32_t x = 1; x + 1 < kFrame; ++x) {
                const float fx = (static_cast<float>(x) + 0.5f) / static_cast<float>(kFrame) * 2.0f - 1.0f;
                const float v = 1.0f - (static_cast<float>(y) + 0.5f) / static_cast<float>(kFrame);
                const float d = flame_density(fx, v, t);
                const float heat = clamp01(d * 1.15f - v * 0.35f);
                // dark red at the rim through orange to a pale yellow core
                const float r = lerp(0.5f, 1.0f, smoothstep(0.0f, 0.3f, heat));
                const float g = lerp(0.08f, 0.92f, smoothstep(0.12f, 0.95f, heat));
                const float b = lerp(0.02f, 0.7f, smoothstep(0.65f, 1.0f, heat));
                put(img, ox + x, oy + y, r, g, b, smoothstep(0.02f, 0.6f, d));
            }
    }
    return img;
}

// Looping 3D wispy smoke puff: one noise-perturbed radius fading softly over its outer half, variance-preserving cross-fade across two wide drifts.
float smoke_volume_density(float vx, float vy, float vz, float t) noexcept {
    const float r = std::sqrt(vx * vx + vy * vy + (vz * 1.15f) * (vz * 1.15f));
    const float w0 = 1.0f - t, w1 = t;
    const float inv_var = 1.0f / std::sqrt(w0 * w0 + w1 * w1);
    const float l0 = fbm(vx * 1.35f + 7.0f + t * 1.95f, vy * 1.35f + 3.0f - t * 2.6f, vz * 1.35f + 5.0f + t * 1.55f, 47, 2, 0, 0);
    const float l1 = fbm(vx * 1.35f + 7.0f + (t - 1.0f) * 1.95f, vy * 1.35f + 3.0f - (t - 1.0f) * 2.6f, vz * 1.35f + 5.0f + (t - 1.0f) * 1.55f, 47, 2, 0, 0);
    const float f0 = fbm(vx * 3.1f + 2.0f - t * 2.2f, vy * 3.1f + 9.0f + t * 2.85f, vz * 3.1f + 1.0f - t * 1.8f, 53, 3, 0, 0);
    const float f1 = fbm(vx * 3.1f + 2.0f - (t - 1.0f) * 2.2f, vy * 3.1f + 9.0f + (t - 1.0f) * 2.85f, vz * 3.1f + 1.0f - (t - 1.0f) * 1.8f, 53, 3, 0, 0);
    const float lobes = clamp01(0.5f + (w0 * (l0 - 0.5f) + w1 * (l1 - 0.5f)) * inv_var);
    const float fine = clamp01(0.5f + (w0 * (f0 - 0.5f) + w1 * (f1 - 0.5f)) * inv_var);
    const float edge = r * (1.0f + 1.45f * (0.5f - lobes));
    const float body = smoothstep(1.04f, 0.14f, edge);
    const float border_fade = smoothstep(1.0f, 0.88f, std::max(std::fabs(vx), std::fabs(vy)));
    return clamp01(body * (0.45f + 0.75f * fine) * (0.70f + 0.60f * lobes) * border_fade);
}

struct SmokeBake {
    assets::Image color, pos, neg;
};

// Strict volumetric six-way smoke baker: shared extinction for light and view, energy-conserving directional scatter, thin limit 0.25.
SmokeBake bake_smoke_sheets() {
    SmokeBake out;
    out.color = blank(kSheet, kSheet, true);
    out.pos = blank(kSheet, kSheet, false);
    out.neg = blank(kSheet, kSheet, false);
    constexpr std::uint32_t kVol = 48;
    constexpr std::size_t kVolTotal = static_cast<std::size_t>(kVol) * kVol * kVol;
    constexpr float kStep = 2.0f / static_cast<float>(kVol);
    constexpr float kSigma = 4.6f;
    std::vector<float> rho(kVolTotal, 0.0f);
    std::array<std::vector<float>, 6> trans_axis;
    for (auto& g : trans_axis) g.assign(kVolTotal, 1.0f);
    std::array<std::vector<float>, 6> scatter_axis;
    for (auto& g : scatter_axis) g.assign(kVolTotal, 0.25f);
    const auto idx = [](std::uint32_t x, std::uint32_t y, std::uint32_t z) noexcept -> std::size_t {
        return (static_cast<std::size_t>(z) * kVol + y) * kVol + x;
    };
    const auto bilerp = [&](const std::vector<float>& grid, std::uint32_t z, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1, float fx, float fy) noexcept -> float {
        const std::size_t base = static_cast<std::size_t>(z) * kVol * kVol;
        const float a = grid[base + static_cast<std::size_t>(y0) * kVol + x0];
        const float b = grid[base + static_cast<std::size_t>(y0) * kVol + x1];
        const float c = grid[base + static_cast<std::size_t>(y1) * kVol + x0];
        const float d = grid[base + static_cast<std::size_t>(y1) * kVol + x1];
        return lerp(lerp(a, b, fx), lerp(c, d, fx), fy);
    };
    for (std::uint32_t f = 0; f < kFrames; ++f) {
        const float t = static_cast<float>(f) / static_cast<float>(kFrames);
        for (std::uint32_t z = 0; z < kVol; ++z) {
            const float vz = (static_cast<float>(z) + 0.5f) / static_cast<float>(kVol) * 2.0f - 1.0f;
            for (std::uint32_t y = 0; y < kVol; ++y) {
                const float vy = (static_cast<float>(y) + 0.5f) / static_cast<float>(kVol) * 2.0f - 1.0f;
                for (std::uint32_t x = 0; x < kVol; ++x) {
                    const float vx = (static_cast<float>(x) + 0.5f) / static_cast<float>(kVol) * 2.0f - 1.0f;
                    rho[idx(x, y, z)] = smoke_volume_density(vx, vy, vz, t);
                }
            }
        }
        // exact Beer-Lambert transmittance along +X, -X, +Y, -Y, +Z, -Z via 1D prefix sums using shared kSigma
        for (std::uint32_t z = 0; z < kVol; ++z)
            for (std::uint32_t y = 0; y < kVol; ++y) {
                float acc_p = 0.0f, acc_n = 0.0f;
                for (std::uint32_t i = 0; i < kVol; ++i) {
                    const std::uint32_t xp = kVol - 1 - i;
                    const float rp = rho[idx(xp, y, z)], rn = rho[idx(i, y, z)];
                    trans_axis[0][idx(xp, y, z)] = core::detmath::expf(-(acc_p + 0.5f * rp * kStep) * kSigma);
                    trans_axis[3][idx(i, y, z)] = core::detmath::expf(-(acc_n + 0.5f * rn * kStep) * kSigma);
                    acc_p += rp * kStep;
                    acc_n += rn * kStep;
                }
            }
        for (std::uint32_t z = 0; z < kVol; ++z)
            for (std::uint32_t x = 0; x < kVol; ++x) {
                float acc_p = 0.0f, acc_n = 0.0f;
                for (std::uint32_t i = 0; i < kVol; ++i) {
                    const std::uint32_t yp = kVol - 1 - i;
                    const float rp = rho[idx(x, yp, z)], rn = rho[idx(x, i, z)];
                    trans_axis[1][idx(x, yp, z)] = core::detmath::expf(-(acc_p + 0.5f * rp * kStep) * kSigma);
                    trans_axis[4][idx(x, i, z)] = core::detmath::expf(-(acc_n + 0.5f * rn * kStep) * kSigma);
                    acc_p += rp * kStep;
                    acc_n += rn * kStep;
                }
            }
        for (std::uint32_t y = 0; y < kVol; ++y)
            for (std::uint32_t x = 0; x < kVol; ++x) {
                float acc_p = 0.0f, acc_n = 0.0f;
                for (std::uint32_t i = 0; i < kVol; ++i) {
                    const std::uint32_t zp = kVol - 1 - i;
                    const float rp = rho[idx(x, y, zp)], rn = rho[idx(x, y, i)];
                    trans_axis[2][idx(x, y, zp)] = core::detmath::expf(-(acc_p + 0.5f * rp * kStep) * kSigma);
                    trans_axis[5][idx(x, y, i)] = core::detmath::expf(-(acc_n + 0.5f * rn * kStep) * kSigma);
                    acc_p += rp * kStep;
                    acc_n += rn * kStep;
                }
            }
        // outward optical-depth + billow gradient per voxel: thin wisps approach isotropic 0.25, dense lobes scatter along their lit faces with 0.25..0.28 mean
        static constexpr float kDirs[6][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {-1, 0, 0}, {0, -1, 0}, {0, 0, -1}};
        for (std::uint32_t z = 0; z < kVol; ++z) {
            const std::uint32_t zp = std::min(z + 3u, kVol - 1u), zm = z > 3u ? z - 3u : 0u;
            for (std::uint32_t y = 0; y < kVol; ++y) {
                const std::uint32_t yp = std::min(y + 3u, kVol - 1u), ym = y > 3u ? y - 3u : 0u;
                for (std::uint32_t x = 0; x < kVol; ++x) {
                    const std::uint32_t xp = std::min(x + 3u, kVol - 1u), xm = x > 3u ? x - 3u : 0u;
                    const std::size_t k = idx(x, y, z);
                    const float gx = rho[idx(xm, y, z)] - rho[idx(xp, y, z)];
                    const float gy = rho[idx(x, ym, z)] - rho[idx(x, yp, z)];
                    const float gz = rho[idx(x, y, zm)] - rho[idx(x, y, zp)];
                    const float nx = (trans_axis[0][k] - trans_axis[3][k]) + 0.50f * gx;
                    const float ny = (trans_axis[1][k] - trans_axis[4][k]) + 0.50f * gy;
                    const float nz = (trans_axis[2][k] - trans_axis[5][k]) + 0.50f * gz;
                    const float nlen = std::sqrt(nx * nx + ny * ny + nz * nz);
                    const float ux = nlen > 1.0e-4f ? nx / nlen : 0.0f;
                    const float uy = nlen > 1.0e-4f ? ny / nlen : 0.0f;
                    const float uz = nlen > 1.0e-4f ? nz / nlen : 1.0f;
                    float t_min = 1.0f;
                    for (std::size_t c = 0; c < 6; ++c) t_min = std::min(t_min, trans_axis[c][k]);
                    const float thick = clamp01((1.0f - t_min) * 1.15f);
                    for (std::size_t c = 0; c < 6; ++c) {
                        const float tc = trans_axis[c][k];
                        const float ndl = std::max(0.0f, ux * kDirs[c][0] + uy * kDirs[c][1] + uz * kDirs[c][2]);
                        const float occ = 0.65f + 0.35f * std::sqrt(tc);
                        const float dense = clamp01(0.045f + ndl * occ);
                        scatter_axis[c][k] = clamp01(0.25f * (1.0f - thick) + dense * thick);
                    }
                }
            }
        }
        const std::uint32_t ox = (f % 4) * kFrame, oy = (f / 4) * kFrame;
        for (std::uint32_t py = 0; py < kFrame; ++py) {
            const float vy = 1.0f - (static_cast<float>(py) + 0.5f) / static_cast<float>(kFrame) * 2.0f;
            const float gy = std::clamp((vy + 1.0f) * 0.5f * static_cast<float>(kVol) - 0.5f, 0.0f, static_cast<float>(kVol - 1));
            const std::uint32_t y0 = core::saturate_cast<std::uint32_t>(std::floor(gy));
            const std::uint32_t y1 = std::min(y0 + 1, kVol - 1);
            const float fy = gy - static_cast<float>(y0);
            for (std::uint32_t px = 0; px < kFrame; ++px) {
                const bool border = px == 0 || py == 0 || px + 1 == kFrame || py + 1 == kFrame;
                const float vx = (static_cast<float>(px) + 0.5f) / static_cast<float>(kFrame) * 2.0f - 1.0f;
                float trans = 1.0f;
                float accum[6] = {0, 0, 0, 0, 0, 0};
                if (!border) {
                    const float gx = std::clamp((vx + 1.0f) * 0.5f * static_cast<float>(kVol) - 0.5f, 0.0f, static_cast<float>(kVol - 1));
                    const std::uint32_t x0 = core::saturate_cast<std::uint32_t>(std::floor(gx));
                    const std::uint32_t x1 = std::min(x0 + 1, kVol - 1);
                    const float fx = gx - static_cast<float>(x0);
                    for (std::uint32_t iz = kVol; iz-- > 0;) {
                        const float d = bilerp(rho, iz, x0, x1, y0, y1, fx, fy);
                        if (d <= 0.001f) continue;
                        const float sa = 1.0f - core::detmath::expf(-d * kSigma * kStep);
                        const float w = trans * sa;
                        for (std::size_t c = 0; c < 6; ++c) accum[c] += w * bilerp(scatter_axis[c], iz, x0, x1, y0, y1, fx, fy);
                        trans *= 1.0f - sa;
                        if (trans < 0.004f) break;
                    }
                }
                const float alpha = border ? 0.0f : clamp01(1.0f - trans);
                // empty texels carry the thin limit (0.25) so bilinear filtering, flipbook blending and mips introduce no rim halo
                float lm[6] = {0.25f, 0.25f, 0.25f, 0.25f, 0.25f, 0.25f};
                if (alpha > 1.0e-4f) for (std::size_t c = 0; c < 6; ++c) lm[c] = clamp01(accum[c] / alpha);
                // soft baked shade for the low unlit smoke tier and water-jet mist
                const float shade = 0.72f + 0.28f * clamp01(alpha * 1.25f);
                put(out.color, ox + px, oy + py, shade, shade, shade, alpha);
                put(out.pos, ox + px, oy + py, lm[0], lm[1], lm[2], alpha);
                put(out.neg, ox + px, oy + py, lm[3], lm[4], lm[5], 1.0f);
            }
        }
    }
    return out;
}

const SmokeBake& cached_smoke_sheets() {
    static const SmokeBake baked = bake_smoke_sheets();
    return baked;
}

constexpr std::uint32_t kSmall = 64;

void droplet_sheets(assets::Image& color, assets::Image& normal) {
    color = blank(kSmall, kSmall, true);
    normal = blank(kSmall, kSmall, false);
    for (std::uint32_t y = 0; y < kSmall; ++y)
        for (std::uint32_t x = 0; x < kSmall; ++x) {
            const float fx = (static_cast<float>(x) + 0.5f) / static_cast<float>(kSmall) * 2.0f - 1.0f, fy = (static_cast<float>(y) + 0.5f) / static_cast<float>(kSmall) * 2.0f - 1.0f;
            const float r = std::sqrt(fx * fx + fy * fy) / 0.94f;
            const bool border = x == 0 || y == 0 || x + 1 == kSmall || y + 1 == kSmall;
            const float a = border ? 0.0f : 1.0f - smoothstep(0.62f, 1.0f, r);
            const float rim = smoothstep(0.45f, 0.95f, r);
            const float body = 0.9f + 0.1f * rim;
            put(color, x, y, body, body, body, a);
            const float q = std::min(r, 1.0f);
            const float nz = std::sqrt(std::max(0.0f, 1.0f - q * q));
            const float nx = fx * 0.55f / 0.94f, ny = -fy * 0.55f / 0.94f;
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            put(normal, x, y, nx / len * 0.5f + 0.5f, ny / len * 0.5f + 0.5f, nz / len * 0.5f + 0.5f, 1.0f);
        }
}

// head at the top (where a particle oriented along its velocity heads), a tail that thins and fades
assets::Image spark_streak() {
    assets::Image img = blank(kSmall, kSmall, true);
    for (std::uint32_t y = 1; y + 1 < kSmall; ++y)
        for (std::uint32_t x = 1; x + 1 < kSmall; ++x) {
            const float fx = (static_cast<float>(x) + 0.5f) / static_cast<float>(kSmall) * 2.0f - 1.0f;
            const float s = (static_cast<float>(y) + 0.5f) / static_cast<float>(kSmall);  // 0 head, 1 tail
            const float along = s < 0.12f ? smoothstep(0.0f, 0.12f, s) : (1.0f - smoothstep(0.12f, 1.0f, s)) * (1.0f - 0.35f * s);
            const float width = 0.55f - 0.35f * s;
            const float core = 1.0f - smoothstep(0.0f, width * 0.35f, std::fabs(fx)), glow = 1.0f - smoothstep(0.0f, width, std::fabs(fx));
            const float a = clamp01(along * (0.55f * glow + 0.75f * core));
            const float hot = clamp01(core * 1.2f);
            put(img, x, y, 1.0f, lerp(0.85f, 1.0f, hot), lerp(0.6f, 1.0f, hot), a);
        }
    return img;
}

}  // namespace

std::span<const std::string_view> test_effects() noexcept { return kGraphs; }
std::span<const std::string_view> test_textures() noexcept { return kTextures; }

bool test_effect_ops(std::string_view name, Value& batch) {
    Ops o;
    if (name == "test-fire") fire(o);
    else if (name == "test-smoke") smoke(o);
    else if (name == "test-water-jet") water_jet(o);
    else if (name == "test-sparks") sparks(o);
    else return false;
    batch = Value(Object{{"op", Value("batch")}, {"ops", Value(std::move(o.ops))}});
    return true;
}

bool test_effect(std::string_view name, Graph& out, std::string& error) {
    Value batch;
    if (!test_effect_ops(name, batch)) { error = "no test effect " + std::string(name); return false; }
    Graph g = new_graph(name);
    Value result;
    if (!apply_edit(g, batch, result, error)) { error = std::string(name) + ": " + error; return false; }
    out = std::move(g);
    return true;
}

std::vector<std::string> test_effect_textures(std::string_view name) {
    if (name == "test-fire") return {std::string(kFlame)};
    if (name == "test-smoke") return {std::string(kSmoke), std::string(kSmokePos), std::string(kSmokeNeg)};
    if (name == "test-water-jet") return {std::string(kDroplet), std::string(kDropletNormal), std::string(kSmoke)};
    if (name == "test-sparks") return {std::string(kSpark)};
    return {};
}

bool test_texture(std::string_view path, assets::Image& out) {
    assets::Image a, b;
    if (path == kFlame) out = flame_sheet();
    else if (path == kSmoke || path == kSmokePos || path == kSmokeNeg) {
        const SmokeBake& s = cached_smoke_sheets();
        out = path == kSmoke ? s.color : path == kSmokePos ? s.pos : s.neg;
    }
    else if (path == kDroplet || path == kDropletNormal) { droplet_sheets(a, b); out = std::move(path == kDroplet ? a : b); }
    else if (path == kSpark) out = spark_streak();
    else return false;
    return true;
}

bool write_test_effect(std::string_view name, std::string_view dir, std::string_view stem, std::vector<std::string>& written, std::string& error) {
    Graph g;
    if (!test_effect(name, g, error)) return false;
    Value op(Object{{"op", Value("set_name")}, {"name", Value(std::string(stem))}}), result;
    if (!apply_edit(g, op, result, error)) return false;
    const std::string folder(dir);
    const std::string file = folder + "/" + std::string(stem) + ".vfxgraph.json";
    if (!platform::create_directories(folder + "/textures")) { error = "cannot make " + folder + "/textures"; return false; }
    const std::string text = g.write();
    if (!platform::write_file(file, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()))) { error = "cannot write " + file; return false; }
    written.push_back(file);
    for (const std::string& t : test_effect_textures(name)) {
        assets::Image img;
        if (!test_texture(t, img)) { error = "no test texture " + t; return false; }
        const std::string path = folder + "/" + t;
        if (!platform::write_file(path, assets::encode_png(img))) { error = "cannot write " + path; return false; }
        written.push_back(path);
    }
    return true;
}

}  // namespace jage::vfx::graph
