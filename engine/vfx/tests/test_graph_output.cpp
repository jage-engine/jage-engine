// vfx.graph_output: the VFX graph's outputs (manual 49, "Outputs"), one test per acceptance point.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_texture.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/vfx/test_effects.hpp"
#include "jage/vfx/graph_library.hpp"
#include "jage/vfx/graph_run.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/sprites.hpp"
#include "jage/vfx/vfx.hpp"
#include "graph_fixtures.hpp"

namespace v = jage::vfx;
namespace g = jage::vfx::graph;
namespace sc = jage::schema;
using jage::core::json::Value;
using jage::ecs::Entity;
using jage::vfx::test_graphs::Builder;
using jage::vfx::test_graphs::json;

namespace {

struct V3 { float x, y, z; };
double D(float f) { return static_cast<double>(f); }
V3 sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float len(V3 a) { return std::sqrt(dot(a, a)); }
V3 unit(V3 a) { const float l = len(a); return l > 0 ? V3{a.x / l, a.y / l, a.z / l} : a; }
// parallel or opposite within a thousandth of a radian
bool along(V3 a, V3 b) { return std::fabs(dot(unit(a), unit(b))) > 0.9999f; }
V3 pos(const jage::renderer::GpuVertex& vx) { return {vx.px, vx.py, vx.pz}; }

// a camera at `at` looking at `target`: the world matrix the expansion reads, and MainCamera's floats of the CPU form
struct Camera {
    jage::scene::Mat4 world{};
    std::array<float, g::kCameraFloats> floats{};
    V3 at{}, forward{}, up{}, right{};
};
Camera look_from(V3 at, V3 target) {
    Camera c;
    c.at = at;
    c.forward = unit(sub(target, at));
    c.right = unit(cross(c.forward, {0, 1, 0}));
    c.up = cross(c.right, c.forward);
    const float m[16] = {c.right.x, c.right.y, c.right.z, 0, c.up.x, c.up.y, c.up.z, 0, -c.forward.x, -c.forward.y, -c.forward.z, 0, at.x, at.y, at.z, 1};
    std::copy(std::begin(m), std::end(m), c.world.m);
    c.floats = {at.x, at.y, at.z, c.forward.x, c.forward.y, c.forward.z, c.up.x, c.up.y, c.up.z, c.right.x, c.right.y, c.right.z, 60, 0.1f, 1000, 1, 1, 1};
    return c;
}

// one particle of size 1 at `p` with velocity `vel`, its output's settings and blocks as given; the CPU form's first frame
struct OneParticle {
    Builder b;
    g::Program program;
    g::RunPlan plan;
    g::GraphState state;
    explicit OneParticle(std::string_view output_settings) : b("one", R"({"capacity": 4})") {
        std::string error;
        const Value s = json(output_settings);
        for (const auto& [k, val] : s.as_object()) {
            const bool ok = g::set_setting(b.g, b.outputs[0], k, val, error);
            if (!ok) std::printf("    setting %s: %s\n", k.c_str(), error.c_str());
            JAGE_CHECK(ok);
        }
        b.lifetime(R"({"value": [10]})");
        set("size", R"({"value": [1]})");
    }
    void set(std::string_view attribute, std::string_view value) {
        const std::string id = b.block(b.init, "SetAttribute", "{\"attribute\": \"" + std::string(attribute) + "\"}");
        b.input(id, "value", value);
    }
    v::ExpandRecord run(const Camera& cam, std::string_view row = {}) {
        g::CompileOptions co;
        const bool ok = g::compile(b.g, co, program);
        if (!ok) for (const g::Issue& i : program.issues) std::printf("    issue %s: %s\n", i.node.c_str(), i.message.c_str());
        JAGE_CHECK(ok);
        g::RunOptions ro;
        ro.row = row;
        std::string error;
        JAGE_CHECK(g::make_plan(program, b.g, ro, plan, error));
        g::reset(plan, state);
        std::vector<std::vector<g::SpawnRequest>> spawns(plan.systems.size());
        spawns[0].assign(1, g::SpawnRequest{1, {}});
        g::StepInput in;
        in.dt = 1.0f / 60.0f;
        in.seed = 3;
        in.camera = cam.floats;
        in.spawns = spawns;
        in.jobs = false;
        g::step(plan, state, in);
        JAGE_CHECK(state.systems[0].outputs[0].records.size() == 1);
        return state.systems[0].outputs[0].records.empty() ? v::ExpandRecord{} : state.systems[0].outputs[0].records[0];
    }
    const v::GraphOutputDraw& look() const { return plan.systems[0].outputs[0].look; }
};

// one quad through the expansion of the device; the four corners
bool expand(jage::rhi::Device& dev, const v::GraphOutputDraw& look, const Camera& cam, const std::vector<v::ExpandRecord>& records, std::vector<jage::renderer::GpuVertex>& out) {
    v::GraphExpandView view;
    view.camera = cam.world;
    v::ExpandProbe p;
    p.params = v::graph_expand_params(look, view, jage::scene::Mat4{}, static_cast<std::uint32_t>(records.size()));
    p.records = records;
    std::vector<std::uint32_t> indices;
    bool captured = false;
    std::string error;
    const bool ok = v::run_expand_probe(dev, p, out, indices, captured, error);
    if (!ok) std::printf("    expansion: %s\n", error.c_str());
    return ok && out.size() == records.size() * 4;
}

std::unique_ptr<jage::rhi::Device> device() { return jage::test::create_native_device("vfx-tests", true, "the graph outputs' expansion"); }

}  // namespace

// Every orientation of a quad output, by the output's setting and by an Orient block, expands its quad along the axes it names.
JAGE_TEST(graph_output, every_orientation_expands_its_quad_along_its_axes) {
    std::unique_ptr<jage::rhi::Device> dev = device();
    if (!dev) return;
    const V3 p{0, 0, -5}, vel{1, 1, 0};
    const Camera cam = look_from({3, 1, 2}, p);
    struct Case { const char* name; const char* settings; const char* block; V3 x, y, z; };
    const V3 none{0, 0, 0};
    const V3 to_cam = unit(sub(cam.at, p));
    const V3 flat = unit(V3{to_cam.x, 0, to_cam.z});
    const Case cases[] = {
        {"face_camera_plane", R"({"orientation": "face_camera_plane"})", nullptr, cam.right, cam.up, none},
        {"face_camera_position", R"({"orientation": "face_camera_position"})", nullptr, none, none, to_cam},
        {"along_velocity", R"({"orientation": "along_velocity"})", nullptr, none, unit(vel), none},
        {"fixed_axis", R"({"orientation": "fixed_axis"})", nullptr, none, {0, 1, 0}, flat},
        {"look_at_position", R"({"orientation": "look_at_position"})", nullptr, none, none, unit(sub({0, 0, 0}, p))},
        {"advanced", R"({"orientation": "advanced"})", nullptr, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}},
        {"Orient fixed axis (1, 0, 0)", "{}", "fixed_axis", none, {1, 0, 0}, none},
        {"advanced with written axes", R"({"orientation": "advanced"})", "written", {0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
    };
    for (const Case& c : cases) {
        OneParticle one(c.settings);
        one.set("position", R"({"value": [0, 0, -5]})");
        one.set("velocity", R"({"value": [1, 1, 0]})");
        if (c.block != nullptr && std::string_view(c.block) == "written") {
            for (const auto& [attr, value] : {std::pair{"axisX", R"({"value": [0, -1, 0]})"}, {"axisY", R"({"value": [1, 0, 0]})"}, {"axisZ", R"({"value": [0, 0, 1]})"}}) one.set(attr, value);
        } else if (c.block != nullptr) {
            const std::string o = one.b.block(one.b.outputs[0], "Orient", std::string(R"({"mode": ")") + c.block + "\"}");
            one.b.input(o, "up", R"({"value": [1, 0, 0]})");
        }
        // the implicit update moves the particle by velocity dt in its birth frame
        const v::ExpandRecord rec = one.run(cam);
        std::vector<jage::renderer::GpuVertex> vx;
        JAGE_CHECK(expand(*dev, one.look(), cam, {rec}, vx));
        if (vx.size() != 4) continue;
        const V3 x = sub(pos(vx[1]), pos(vx[0])), y = sub(pos(vx[3]), pos(vx[0]));
        const V3 n = {vx[0].nx, vx[0].ny, vx[0].nz};
        const bool ok = std::fabs(len(x) - 1) < 1e-4f && std::fabs(len(y) - 1) < 1e-4f && std::fabs(dot(unit(x), unit(y))) < 1e-4f && along(cross(x, y), n) &&
                        (len(c.x) == 0 || along(x, c.x)) && (len(c.y) == 0 || along(y, c.y)) && (len(c.z) == 0 || along(n, c.z));
        std::printf("    %s: alignment %d, x (%.3f %.3f %.3f), y (%.3f %.3f %.3f), normal (%.3f %.3f %.3f)%s\n", c.name, static_cast<int>(one.look().alignment), D(x.x), D(x.y), D(x.z), D(y.x), D(y.y), D(y.z), D(n.x), D(n.y), D(n.z), ok ? "" : " WRONG");
        JAGE_CHECK(ok);
        // a fixed axis turns to the camera of the view that draws it, not to the one the particles simulated with
        if (std::string_view(c.name) != "fixed_axis") continue;
        const Camera other = look_from({-4, 2, -1}, p);
        std::vector<jage::renderer::GpuVertex> ov;
        JAGE_CHECK(expand(*dev, one.look(), other, {rec}, ov));
        if (ov.size() != 4) continue;
        const V3 oy = sub(pos(ov[3]), pos(ov[0])), on = {ov[0].nx, ov[0].ny, ov[0].nz};
        const V3 to_other = unit(sub(other.at, p));
        const bool faces = along(oy, {0, 1, 0}) && along(on, unit(V3{to_other.x, 0, to_other.z}));
        std::printf("    fixed_axis from a second camera: normal (%.3f %.3f %.3f)%s\n", D(on.x), D(on.y), D(on.z), faces ? "" : " WRONG");
        JAGE_CHECK(faces);
    }
}

// A flipbook's frame index wraps over its frames, its blend is the index's fraction and its last frame blends into its first; the
// module path's sheet keeps its last frame.
JAGE_TEST(graph_output, a_flipbook_wraps_its_frames_and_blends_into_the_next) {
    std::unique_ptr<jage::rhi::Device> dev = device();
    if (!dev) return;
    const Camera cam = look_from({0, 0, 0}, {0, 0, -5});
    v::GraphOutputDraw look;
    look.flipbook_x = 4;
    look.flipbook_y = 4;
    struct Case { float index; int frame, next; float blend; };
    const Case cases[] = {{5.25f, 5, 6, 0.25f}, {15.5f, 15, 0, 0.5f}, {17.75f, 1, 2, 0.75f}, {-0.25f, 15, 0, 0.75f}};
    std::vector<v::ExpandRecord> recs;
    for (const Case& c : cases) {
        g::RecordInputs ri;
        ri.position = {0, 0, -5};
        ri.size = 1;
        ri.tex_index = c.index;
        ri.world = true;
        const std::array<float, 16> r = g::record_of(ri, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
        v::ExpandRecord e;
        std::copy(r.begin(), r.begin() + 4, e.a); std::copy(r.begin() + 4, r.begin() + 8, e.b); std::copy(r.begin() + 8, r.begin() + 12, e.c); std::copy(r.begin() + 12, r.end(), e.d);
        recs.push_back(e);
    }
    std::vector<jage::renderer::GpuVertex> vx;
    JAGE_CHECK(expand(*dev, look, cam, recs, vx));
    auto rect_of = [](int f) { return std::array<float, 4>{static_cast<float>(f % 4) / 4, static_cast<float>(f / 4) / 4, static_cast<float>(f % 4 + 1) / 4, static_cast<float>(f / 4 + 1) / 4}; };
    for (std::size_t i = 0; i < std::size(cases) && vx.size() == recs.size() * 4; ++i) {
        float u0 = 2, v0 = 2, u1 = -1, v1 = -1, n0 = 2, m0 = 2, n1 = -1, m1 = -1;
        for (int k = 0; k < 4; ++k) {
            const jage::renderer::GpuVertex& q = vx[i * 4 + static_cast<std::size_t>(k)];
            u0 = std::min(u0, q.u0); v0 = std::min(v0, q.v0); u1 = std::max(u1, q.u0); v1 = std::max(v1, q.v0);
            n0 = std::min(n0, q.u1); m0 = std::min(m0, q.v1); n1 = std::max(n1, q.u1); m1 = std::max(m1, q.v1);
        }
        const auto a = rect_of(cases[i].frame), b = rect_of(cases[i].next);
        const bool ok = u0 == a[0] && v0 == a[1] && u1 == a[2] && v1 == a[3] && n0 == b[0] && m0 == b[1] && n1 == b[2] && m1 == b[3] && std::fabs(vx[i * 4].anim_blend - cases[i].blend) < 1e-5f;
        std::printf("    texIndex %.2f: frame (%.2f %.2f %.2f %.2f), next (%.2f %.2f %.2f %.2f), blend %.3f%s\n", static_cast<double>(cases[i].index), D(u0), D(v0), D(u1), D(v1), D(n0), D(m0), D(n1), D(m1), static_cast<double>(vx[i * 4].anim_blend), ok ? "" : " WRONG");
        JAGE_CHECK(ok);
    }
    // the module path's sheet (no wrap) keeps its last frame
    v::ExpandProbe p;
    v::GraphExpandView view;
    view.camera = cam.world;
    p.params = v::graph_expand_params(look, view, jage::scene::Mat4{}, 1);
    p.params.sheet[3] = 0;
    p.records = {recs[1]};
    std::vector<std::uint32_t> idx;
    bool captured = false;
    std::string error;
    std::vector<jage::renderer::GpuVertex> mv;
    JAGE_CHECK(v::run_expand_probe(*dev, p, mv, idx, captured, error) && mv.size() == 4);
    if (mv.size() == 4) JAGE_CHECK(std::min({mv[0].u1, mv[1].u1, mv[2].u1, mv[3].u1}) == 0.75f && std::min({mv[0].v1, mv[1].v1, mv[2].v1, mv[3].v1}) == 0.75f);
}

// The pivot attribute moves the quad around the particle's position (in sizes, negated: the pivot is the point of the quad that stands there), packed in the
// record's last word in 1/256 steps; a pivot of 0 is the word 0 the module path writes.
JAGE_TEST(graph_output, a_pivot_moves_the_quad_around_its_position) {
    JAGE_CHECK(g::pack_pivot({0, 0, 0}) == 0u);
    const std::array<float, 3> back = g::unpack_pivot(g::pack_pivot({0.3f, -0.5f, 1.25f}));
    JAGE_CHECK(std::fabs(back[0] - 0.30078125f) < 1e-7f && back[1] == -0.5f && back[2] == 1.25f);
    JAGE_CHECK(g::pack_pivot({std::nanf(""), 0.5f, std::numeric_limits<float>::infinity()}) == g::pack_pivot({0, 0.5f, 0}));
    const std::array<float, 3> clamped = g::unpack_pivot(g::pack_pivot({9, -9, 9}));
    JAGE_CHECK(clamped[0] == 1023.0f / 256 && clamped[1] == -4.0f && clamped[2] == 511.0f / 128);
    std::unique_ptr<jage::rhi::Device> dev = device();
    if (!dev) return;
    const Camera cam = look_from({0, 0, 0}, {0, 0, -5});
    OneParticle one("{}");
    one.set("position", R"({"value": [0, 0, -5]})");
    one.set("pivot", R"({"value": [0, -0.5, 0]})");
    const v::ExpandRecord rec = one.run(cam);
    JAGE_CHECK(std::bit_cast<std::uint32_t>(rec.d[3]) == g::pack_pivot({0, 0.5f, 0}));
    std::vector<jage::renderer::GpuVertex> vx;
    JAGE_CHECK(expand(*dev, one.look(), cam, {rec}, vx));
    if (vx.size() != 4) return;
    float lo = 1e9f, hi = -1e9f;
    for (const auto& q : vx) { lo = std::min(lo, q.py); hi = std::max(hi, q.py); }
    std::printf("    pivot (0, -0.5, 0): the quad spans y %.4f to %.4f around the particle at 0\n", static_cast<double>(lo), static_cast<double>(hi));
    JAGE_CHECK(std::fabs(lo) < 1e-5f && std::fabs(hi - 1) < 1e-5f);
    // the CPU form's bounds hold the moved quad
    const g::OutputRecords& out = one.state.systems[0].outputs[0];
    JAGE_CHECK(out.hi[1] >= 1.0f && out.lo[1] <= 0.0f);
}

// The look: an output's settings with the budget row's overrides (soft, flipbook_blend, shading, max_size_on_screen), the low row on
// tier low, which the low and deck profiles take; the runtime hands the frame's ports through both forms' draws.
JAGE_TEST(graph_output, the_look_follows_the_settings_and_the_rows_overrides) {
    OneParticle one(R"({"motion_vectors": true, "blend": "additive", "shading": "lit", "soft": true, "flipbook_x": 4, "flipbook_y": 2, "flipbook_blend": true, "brightness": 3,
                        "smoothness": 0.7, "metallic": 0.2, "texture": "00000000000000a1", "sorting_layer": "FX", "sorting_order": 3, "orientation": "along_velocity"})");
    one.b.input(one.b.outputs[0], "soft_distance", R"({"value": [0.3]})");
    std::string error;
    for (const auto& [k, val] : {std::pair<const char*, const char*>{"soft", "false"}, {"motion_vectors", "false"}, {"flipbook_blend", "false"}, {"shading", "\"unlit\""}, {"max_size_on_screen", "0.1"}}) {
        const bool ok = g::set_tier(one.b.g, "low", one.b.outputs[0], k, json(val), error);
        if (!ok) std::printf("    tier %s: %s\n", k, error.c_str());
        JAGE_CHECK(ok);
    }
    JAGE_CHECK(!g::set_tier(one.b.g, "low", one.b.outputs[0], "brightness", json("2"), error));
    const Camera cam = look_from({0, 0, 0}, {0, 0, -5});
    (void)one.run(cam, "desktop");
    const v::GraphOutputDraw d = one.look();
    JAGE_CHECK(d.motion_vectors && d.blend == v::GraphBlend::Additive && d.lit && d.soft && d.flipbook_blend && d.flipbook_x == 4 && d.flipbook_y == 2 && d.brightness == 3 &&
               d.smoothness == 0.7f && d.metallic == 0.2f && d.sorting_layer == "FX" && d.sorting_order == 3 && d.alignment == v::GraphAlignment::Velocity);
    JAGE_CHECK(one.plan.systems[0].outputs[0].texture == "00000000000000a1" && one.plan.systems[0].outputs[0].max_size_cap == 1);
    (void)one.run(cam, "low");
    const v::GraphOutputDraw l = one.look();
    JAGE_CHECK(!l.motion_vectors && !l.lit && !l.soft && !l.flipbook_blend && l.blend == v::GraphBlend::Additive && one.plan.systems[0].outputs[0].max_size_cap == 0.1f);
    JAGE_CHECK(v::budget_row("low", "desktop") == "low" && v::budget_row("low", "console") == "low" && v::budget_row("high", "desktop") == "desktop");
    // the runtime: the frame's soft distance and the row's cap reach the CPU form's draw
    if (!jage::jobs::started()) jage::jobs::start();
    for (const char* row : {"desktop", "low"}) {
        jage::ecs::World w;
        v::link_vfx_components();
        const std::uint64_t id = 0x6b00000000000001ull + (row[0] == 'l' ? 1u : 0u);
        JAGE_CHECK(v::bind_graph(id, one.b.g)->ok);
        const Entity e = w.create<jage::scene::Transform, v::ParticleGraph>();
        w.get<v::ParticleGraph>(e)->asset.id = id;
        v::System& sys = v::system_for(w);
        sys.set_budget(v::budget_for(row));
        jage::scene::TransformSystem t;
        for (int f = 0; f < 3; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); }
        const auto& draws = v::graph_cpu_draws(sys);
        JAGE_CHECK(draws.size() == 1);
        if (draws.size() == 1) {
            const v::GraphOutputDraw& x = draws[0].look;
            std::printf("    %s: soft %d over %.2f m, lit %d, sizes on screen %.2f to %.2f\n", row, x.soft ? 1 : 0, static_cast<double>(x.soft_distance), x.lit ? 1 : 0, static_cast<double>(x.min_size), static_cast<double>(x.max_size));
            JAGE_CHECK(x.soft_distance == 0.3f && x.max_size == (row[0] == 'l' ? 0.1f : 1.0f) && x.soft == (row[0] != 'l'));
        }
        v::release_system(w);
    }
    jage::jobs::stop();
}

// The output's own material: Particles Lit or Unlit with the look's blend, brightness, flipbook blending, soft fade and surface; an equal
// look is one key, each field another.
JAGE_TEST(graph_output, the_own_material_follows_the_look) {
    namespace rn = jage::renderer;
    v::GraphOutputDraw a;
    const rn::MaterialAsset unlit = v::graph_output_material(a, "", "");
    JAGE_CHECK(unlit.shader == "ParticlesUnlit" && unlit.particle.surface == rn::SurfaceType::Transparent && unlit.particle.blend == rn::BlendMode::Alpha &&
               unlit.particle.cull == rn::RenderFace::Both && !unlit.particle.soft_particles && unlit.textures.at("_BaseMap") == "jage:particle/disc");
    v::GraphOutputDraw b = a;
    b.lit = true; b.blend = v::GraphBlend::Additive; b.soft = true; b.soft_distance = 0.25f; b.flipbook_blend = true; b.brightness = 4; b.smoothness = 0.8f; b.metallic = 0.1f;
    const rn::MaterialAsset lit = v::graph_output_material(b, "fx/fire.png", "fx/fire_n.png");
    JAGE_CHECK(lit.shader == "ParticlesLit" && lit.particle.blend == rn::BlendMode::Additive && lit.particle.soft_particles && std::fabs(lit.particle.soft_particles_far / 0.25f - 1) < 0.022f &&
               lit.particle.flipbook_blending && lit.particle.base_color.r == 4 && lit.particle.smoothness == 0.8f && lit.particle.metallic == 0.1f &&
               lit.textures.at("_BaseMap") == "fx/fire.png" && lit.textures.at("_BumpMap") == "fx/fire_n.png");
    v::GraphOutputDraw c = a;
    c.blend = v::GraphBlend::Premultiplied;
    JAGE_CHECK(v::graph_output_material(c, "", "").particle.blend == rn::BlendMode::Premultiply);
    c.blend = v::GraphBlend::Opaque;
    c.soft = true;
    const rn::MaterialAsset opaque = v::graph_output_material(c, "", "");
    JAGE_CHECK(opaque.particle.surface == rn::SurfaceType::Opaque && !opaque.particle.soft_particles && opaque.particle.alpha_clip && opaque.particle.cutoff == 0.5f);
    // a texture the renderer has not bound: no base map, white, and a key of its own
    v::GraphOutputDraw unbound = a;
    unbound.texture = 0x5a;
    JAGE_CHECK(v::graph_output_material(unbound, "", "").textures.count("_BaseMap") == 0 && v::graph_output_material_key(unbound, "", "") != v::graph_output_material_key(a, "", ""));
    // a soft distance driven every frame: 10 000 values from 0.1 to 1 m take at most 255 keys, the rung's distance within 2.2 percent
    std::vector<std::uint64_t> rungs;
    float worst = 0;
    for (int i = 0; i < 10000; ++i) {
        v::GraphOutputDraw x = a;
        x.soft = true;
        x.soft_distance = 0.1f + 0.9f * static_cast<float>(i) / 9999.0f;
        rungs.push_back(v::graph_output_material_key(x, "", ""));
        worst = std::max(worst, std::fabs(v::graph_output_material(x, "", "").particle.soft_particles_far / x.soft_distance - 1));
    }
    std::sort(rungs.begin(), rungs.end());
    const auto distinct = static_cast<std::size_t>(std::unique(rungs.begin(), rungs.end()) - rungs.begin());
    std::printf("    10 000 soft distances from 0.1 to 1 m: %zu materials, the rung within %.2f percent\n", distinct, D(worst * 100));
    JAGE_CHECK(distinct <= 255 && worst < 0.022f);
    // six-way smoke mode: ParticlesLit with kFeatureSixWaySmoke, lightmap slots, no bump map, alpha from _PositiveLightmap when base empty
    v::GraphOutputDraw sw = a;
    sw.lit = true; sw.six_way = true; sw.absorption = 0.4f; sw.ambient = 1.5f; sw.flipbook_blend = true;
    const rn::MaterialAsset sw_mat = v::graph_output_material(sw, "", "fx/unused_n.png", "fx/smoke_pos.png", "fx/smoke_neg.png");
    JAGE_CHECK(sw_mat.shader == "ParticlesLit" && sw_mat.particle.six_way && std::fabs(sw_mat.particle.six_way_absorption - 0.4f) < 0.002f &&
               std::fabs(sw_mat.particle.six_way_ambient - 1.5f) < 0.002f &&
               sw_mat.textures.find("_BaseMap") == sw_mat.textures.end() && sw_mat.textures.find("_BumpMap") == sw_mat.textures.end() &&
               sw_mat.textures.find("_PositiveLightmap") != sw_mat.textures.end() && sw_mat.textures.find("_PositiveLightmap")->second == "fx/smoke_pos.png" &&
               sw_mat.textures.find("_NegativeLightmap") != sw_mat.textures.end() && sw_mat.textures.find("_NegativeLightmap")->second == "fx/smoke_neg.png");
    const rn::GpuMaterial sw_rec = sw_mat.record();
    JAGE_CHECK((sw_rec.features & rn::GpuMaterial::kFeatureSixWaySmoke) != 0 && std::fabs(sw_rec.detail_albedo_scale - 0.4f) < 0.002f &&
               std::fabs(sw_rec.detail_normal_scale - 1.5f) < 0.002f);
    // the key: equal looks share it, each field changes it, a frame's port value that the material does not take leaves it
    const std::uint64_t k = v::graph_output_material_key(b, "fx/fire.png", "");
    v::GraphOutputDraw same = b;
    same.max_size = 0.2f;
    same.sorting_order = 9;
    JAGE_CHECK(v::graph_output_material_key(same, "fx/fire.png", "") == k);
    std::vector<std::uint64_t> keys{k};
    auto differ = [&](v::GraphOutputDraw x, std::string_view base) { keys.push_back(v::graph_output_material_key(x, base, "")); };
    { v::GraphOutputDraw x = b; x.lit = false; differ(x, "fx/fire.png"); }
    { v::GraphOutputDraw x = b; x.blend = v::GraphBlend::Alpha; differ(x, "fx/fire.png"); }
    { v::GraphOutputDraw x = b; x.soft = false; differ(x, "fx/fire.png"); }
    { v::GraphOutputDraw x = b; x.soft_distance = 0.5f; differ(x, "fx/fire.png"); }
    { v::GraphOutputDraw x = b; x.texture = 7; differ(x, ""); }
    { v::GraphOutputDraw x = b; x.flipbook_blend = false; differ(x, "fx/fire.png"); }
    {
        v::GraphOutputDraw x = b;
        x.motion_vectors = true;
        differ(x, "fx/fire.png");
        const auto translucent = v::graph_output_material(x, "fx/fire.png", "");
        JAGE_CHECK(translucent.temporal_response == jage::renderer::TemporalResponse::SurfaceReactive && translucent.reactive_scale < 0.75f);
        x.material = 1;
        x.motion_seconds = 0.04f;
        JAGE_CHECK(v::graph_expand_params(x, {}, {}, 1).camera_velocity[3] == 0);
        x.material = 0;
        x.blend = v::GraphBlend::Opaque;
        JAGE_CHECK(v::graph_output_material(x, "", "").temporal_response == jage::renderer::TemporalResponse::Surface);
        x.motion_vectors = false;
        JAGE_CHECK(v::graph_output_material(x, "", "").temporal_response == jage::renderer::TemporalResponse::None);
    }
    { v::GraphOutputDraw x = b; x.brightness = 2; differ(x, "fx/fire.png"); }
    { v::GraphOutputDraw x = b; x.smoothness = 0.5f; differ(x, "fx/fire.png"); }
    { v::GraphOutputDraw x = b; x.metallic = 0; differ(x, "fx/fire.png"); }
    differ(b, "fx/smoke.png");
    keys.push_back(v::graph_output_material_key(sw, "", "", "fx/smoke_pos.png", "fx/smoke_neg.png"));
    { v::GraphOutputDraw x = sw; x.absorption = 0.8f; keys.push_back(v::graph_output_material_key(x, "", "", "fx/smoke_pos.png", "fx/smoke_neg.png")); }
    { v::GraphOutputDraw x = sw; x.ambient = 0.5f; keys.push_back(v::graph_output_material_key(x, "", "", "fx/smoke_pos.png", "fx/smoke_neg.png")); }
    keys.push_back(v::graph_output_material_key(sw, "", "", "fx/smoke_pos2.png", "fx/smoke_neg.png"));
    std::sort(keys.begin(), keys.end());
    JAGE_CHECK(std::adjacent_find(keys.begin(), keys.end()) == keys.end());
}

// Version 1, 2 and 3 documents upgrade to version 4; each refuses keys and enum values introduced in newer versions.
JAGE_TEST(graph_output, version_1_documents_upgrade_and_refuse_the_look_settings) {
    Builder b("v1");
    auto strip_to = [&](int target_ver) {
        Value doc = json(b.g.write());
        *doc.find("version") = Value(std::int64_t{target_ver});
        if (Value* nodes = doc.find("nodes"); nodes != nullptr)
            for (Value& n : nodes->as_array())
                if (Value* st = n.find("settings"); st != nullptr && st->type() == jage::core::json::Type::Object)
                    std::erase_if(st->as_object(), [&](const auto& kv) {
                        if (kv.first == "positive_lightmap" || kv.first == "negative_lightmap" || kv.first == "absorption" || kv.first == "ambient") return true;
                        if (target_ver < 3 && kv.first == "motion_vectors") return true;
                        if (target_ver == 1 && (kv.first == "shading" || kv.first == "texture" || kv.first == "normal_map" || kv.first == "brightness" || kv.first == "smoothness" || kv.first == "metallic")) return true;
                        return false;
                    });
        return jage::core::json::write(doc);
    };
    const std::string text_v1 = strip_to(1), text_v2 = strip_to(2), text_v3 = strip_to(3);
    g::Graph read;
    std::string error;
    JAGE_CHECK(g::read_graph(text_v1, read, error) && read.write() == b.g.write());
    JAGE_CHECK(g::read_graph(text_v2, read, error) && read.write() == b.g.write());
    JAGE_CHECK(g::read_graph(text_v3, read, error) && read.write() == b.g.write());
    auto with_output_setting = [&](const std::string& base_text, const char* name, Value val) {
        Value d = json(base_text);
        for (Value& n : d.find("nodes")->as_array())
            if (const Value* kind = n.find("kind"); kind != nullptr && kind->as_string() == "OutputQuad") {
                Value* st = n.find("settings");
                if (st == nullptr) { n.as_object().emplace_back("settings", Value(jage::core::json::Object{})); st = n.find("settings"); }
                if (Value* cur = st->find(name)) *cur = val;
                else st->as_object().emplace_back(name, val);
            }
        return jage::core::json::write(d);
    };
    // version 1 refuses version 2 and version 4 output keys
    JAGE_CHECK(!g::read_graph(with_output_setting(text_v1, "shading", Value("lit")), read, error) && error.find("version 2") != std::string::npos);
    JAGE_CHECK(!g::read_graph(with_output_setting(text_v1, "absorption", Value(0.3)), read, error) && error.find("version 4") != std::string::npos);
    // version 2 refuses version 3 motion_vectors and version 4 keys
    JAGE_CHECK(!g::read_graph(with_output_setting(text_v2, "motion_vectors", Value(false)), read, error) && error.find("version 3") != std::string::npos);
    JAGE_CHECK(!g::read_graph(with_output_setting(text_v2, "absorption", Value(0.5)), read, error) && error.find("version 4") != std::string::npos);
    // version 3 refuses each version 4 output key and shading six_way naming version 4
    for (const char* k : {"positive_lightmap", "negative_lightmap"})
        JAGE_CHECK(!g::read_graph(with_output_setting(text_v3, k, Value("textures/p.png")), read, error) && error.find("version 4") != std::string::npos);
    JAGE_CHECK(!g::read_graph(with_output_setting(text_v3, "absorption", Value(0.5)), read, error) && error.find("version 4") != std::string::npos);
    JAGE_CHECK(!g::read_graph(with_output_setting(text_v3, "ambient", Value(1.2)), read, error) && error.find("version 4") != std::string::npos);
    JAGE_CHECK(!g::read_graph(with_output_setting(text_v3, "shading", Value("six_way")), read, error) && error.find("version 4") != std::string::npos);
    // cast_shadows and motion_vectors: version 1 drops both, version 2 refuses both, version 3 accepts motion_vectors alone
    for (const char* name : {"cast_shadows", "motion_vectors"}) {
        JAGE_CHECK(g::read_graph(with_output_setting(text_v1, name, Value(false)), read, error) && read.write() == b.g.write());
        JAGE_CHECK(!g::read_graph(with_output_setting(text_v2, name, Value(false)), read, error));
        JAGE_CHECK(g::read_graph(with_output_setting(text_v3, name, Value(false)), read, error) == (std::string_view(name) == "motion_vectors"));
    }
    // tier overrides: version 1 refuses version 2 tier keys, version 2 refuses version 3 motion_vectors, version 3 refuses tier shading six_way
    auto with_tier = [&](const std::string& base_text, const std::string& tier_json) {
        Value d = json(base_text);
        Value* tiers = d.find("tiers");
        if (tiers == nullptr) { d.as_object().emplace_back("tiers", Value(jage::core::json::Array{})); tiers = d.find("tiers"); }
        tiers->as_array().push_back(json(tier_json));
        return jage::core::json::write(d);
    };
    JAGE_CHECK(!g::read_graph(with_tier(text_v1, "{\"row\": \"low\", \"node\": \"" + b.outputs[0] + "\", \"settings\": {\"shading\": \"unlit\"}}"), read, error) && error.find("version 2") != std::string::npos);
    JAGE_CHECK(!g::read_graph(with_tier(text_v2, "{\"row\": \"low\", \"node\": \"" + b.outputs[0] + "\", \"settings\": {\"motion_vectors\": false}}"), read, error) && error.find("version 3") != std::string::npos);
    JAGE_CHECK(!g::read_graph(with_tier(text_v3, "{\"row\": \"desktop\", \"node\": \"" + b.outputs[0] + "\", \"settings\": {\"shading\": \"six_way\"}}"), read, error) && error.find("version 4") != std::string::npos);
}
namespace {

// a 4 x 4 flipbook of 32 x 32 frames from arithmetic alone: a soft blob whose lumps turn with the frame
std::vector<sc::Color> flipbook_pixels(bool flame) {
    std::vector<sc::Color> px(128 * 128);
    for (int fy = 0; fy < 4; ++fy)
        for (int fx = 0; fx < 4; ++fx) {
            const float turn = static_cast<float>(fy * 4 + fx) * 0.39f;
            for (int y = 0; y < 32; ++y)
                for (int x = 0; x < 32; ++x) {
                    const float u = (static_cast<float>(x) + 0.5f) / 16 - 1, w = (static_cast<float>(y) + 0.5f) / 16 - 1;
                    const float r = std::sqrt(u * u + w * w), a = std::atan2(w, u);
                    const float lumps = 0.78f + 0.14f * std::sin(a * 5 + turn) + 0.08f * std::sin(a * 9 - turn * 2);
                    const float edge = flame ? lumps * (0.75f + 0.25f * w) : lumps;
                    const float t = std::clamp(1 - r / edge, 0.0f, 1.0f);
                    const float alpha = x == 0 || y == 0 || x == 31 || y == 31 ? 0 : t * t * (3 - 2 * t);
                    const float core = flame ? std::clamp(1.5f * t, 0.0f, 1.0f) : 0.75f + 0.25f * t;
                    px[static_cast<std::size_t>((fy * 32 + y) * 128 + fx * 32 + x)] = sc::Color{1, flame ? 0.55f + 0.45f * core : core, flame ? 0.25f + 0.75f * core * core : core, alpha};
                }
        }
    return px;
}

std::uint64_t bind_flipbook(jage::renderer::Renderer& rn, std::uint64_t asset, bool flame) {
    const std::uint64_t tex = rn.create_texture(flame ? "graph-flame-sheet" : "graph-smoke-sheet", 128, 128);
    if (jage::renderer::RuntimeTexture* t = rn.runtime_texture(tex)) JAGE_CHECK(t->set_pixels(flipbook_pixels(flame)));
    JAGE_CHECK(rn.apply_texture(tex));
    rn.bind_asset_texture(asset, jage::renderer::Renderer::texture_reference(tex));
    return tex;
}

constexpr const char* kFlameSheet = "0000000000f1a3e5";
constexpr const char* kSmokeSheet = "0000000000530be5";

// 24 still particles in a box beside the test scene's centre, an output of the kind's settings on top
g::Graph kind_effect(std::string_view path, std::string_view output_settings, bool flipbook, bool many = false, bool moving = false, std::string_view output_kind = "OutputQuad") {
    Builder b("kind", std::string("{\"capacity\": ") + (many ? "640" : "64") + ", \"path\": \"" + std::string(path) + "\"}", output_kind == "OutputQuad" ? 1 : 0);
    if (output_kind != "OutputQuad") {
        std::string id, error;
        JAGE_CHECK(g::add_context(b.g, output_kind, 0, 3, Value(), id, error) && g::connect_flow(b.g, b.update, 0, id, 0, error));
        b.outputs.push_back(id);
    }
    b.input(b.burst, "count", many ? R"({"value": [513]})" : R"({"value": [24]})");
    b.lifetime(R"({"value": [30]})");
    const std::string box = b.block(b.init, "PositionBox", R"({"placement": "volume"})");
    b.input(box, "box", R"({"value": [0, 0.9, 0.5, 1.6, 0.9, 0.6]})");
    const std::string col = b.block(b.init, "SetAttribute", R"({"attribute": "color", "random": "uniform"})");
    b.input(col, "min", R"({"value": [0.9, 0.35, 0.1]})");
    b.input(col, "max", R"({"value": [1, 0.8, 0.4]})");
    const std::string size = b.block(b.init, "SetAttribute", R"({"attribute": "size"})");
    b.input(size, "value", R"({"value": [0.55]})");
    const std::string alpha = b.block(b.init, "SetAttribute", R"({"attribute": "alpha"})");
    b.input(alpha, "value", R"({"value": [0.8]})");
    if (moving) {
        const auto velocity = b.block(b.init, "SetAttribute", R"({"attribute": "velocity"})");
        b.input(velocity, "value", R"({"value": [5, 1, -0.5]})");
    }
    if (flipbook) {
        const std::string tex = b.block(b.init, "SetAttribute", R"({"attribute": "texIndex", "random": "uniform"})");
        b.input(tex, "min", R"({"value": [0]})");
        b.input(tex, "max", R"({"value": [16]})");
    }
    std::string error;
    const Value s = json(output_settings);
    for (const auto& [k, val] : s.as_object()) {
        const bool ok = g::set_setting(b.g, b.outputs[0], k, val, error);
        if (!ok) std::printf("    setting %s: %s\n", k.c_str(), error.c_str());
        JAGE_CHECK(ok);
    }
    return b.g;
}

JAGE_TEST(cli, measure_reports_particle_layers_per_covered_pixel_for_a_graph) {
    if (!device()) return;
    const jage::test::TempDir temp("measure-graph");
    const auto path = jage::platform::join(temp.path(), "layers.vfxgraph.json");
    std::string error;
    JAGE_CHECK(g::save_graph(path, kind_effect("cpu", R"({"blend":"alpha"})", false), error));
    const std::string_view args[] = {"vfx", "measure", path, "--frames", "36", "--at", "12", "--size", "320x180"};
    jage::platform::ProcessResult result;
    if (!jage::test::run_process(JAGE_CLI_BINARY, args, result)) { JAGE_CHECK(false); return; }
    const auto report = json(result.stdout_text);
    const auto* pixels = report.find("pixels");
    JAGE_CHECK(pixels && pixels->find("covered_pixels") && pixels->find("covered_pixels")->as_int() > 0);
    JAGE_CHECK(pixels && pixels->find("layers") && pixels->find("layers")->as_double() > 1);
    std::vector<std::string> written;
    JAGE_CHECK(g::write_test_effect("test-sparks", temp.path(), "sparks", written, error));
    const std::string sparks = jage::platform::join(temp.path(), "sparks.vfxgraph.json");
    const std::string_view low_row[] = {"vfx", "measure", sparks, "--profile", "low", "--frames", "36", "--at", "12", "--size", "320x180"};
    if (!jage::test::run_process(JAGE_CLI_BINARY, low_row, result)) { JAGE_CHECK(false); return; }
    const auto low = json(result.stdout_text);
    JAGE_CHECK(low.find("budget_row") && low.find("budget_row")->as_string() == "low");
    JAGE_CHECK(low.find("systems") && low.find("systems")->as_int() > 0);
    JAGE_CHECK(low.find("pixels") && low.find("pixels")->find("covered_pixels") && low.find("pixels")->find("covered_pixels")->as_int() > 0);
}

std::uint64_t g_asset = 0x6c00000000000001ull;

// the warnings of a scope whose message holds `text`, passed on to the sink before it
struct WarningCount {
    std::string text;
    std::size_t count = 0;
    void* prev_user = nullptr;
    jage::core::DiagnosticSink prev = nullptr;
    explicit WarningCount(std::string t) : text(std::move(t)) { prev = jage::core::diagnostic_sink(&prev_user); jage::core::set_diagnostic_sink(&sink, this); }
    ~WarningCount() { jage::core::set_diagnostic_sink(prev, prev_user); }
    WarningCount(const WarningCount&) = delete;
    WarningCount& operator=(const WarningCount&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto* w = static_cast<WarningCount*>(user);
        if (d.message.find(w->text) != std::string_view::npos) ++w->count;
        if (w->prev != nullptr) w->prev(d, w->prev_user);
    }
};

// frames of a world with the test scene and the effect: the CPU form, or the GPU form where the device simulates
bool render_effect(jage::renderer::Renderer& rn, const g::Graph& graph, int frames, const jage::renderer::RenderSettings& settings, std::vector<std::uint8_t>& img, bool& on_gpu, sc::Vec3 at = {0, 0, 0},
                   std::uint64_t cube_mesh = 0, std::uint32_t mesh_index = 0, const std::function<void(int)>& before_frame = {}) {
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    std::string error;
    JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
    if (cube_mesh != 0) rn.bind_mesh(cube_mesh, mesh_index != 0 ? mesh_index : ts.mesh_cube);
    v::link_vfx_components();
    const std::uint64_t id = g_asset++;
    const std::shared_ptr<const v::BoundGraph> b = v::bind_graph(id, graph);
    if (!b->ok) std::printf("    %s: %s\n", graph.name.c_str(), b->error.c_str());
    JAGE_CHECK(b->ok);
    const Entity e = w.create<jage::scene::Transform, v::ParticleGraph>();
    w.get<jage::scene::Transform>(e)->position = at;
    v::ParticleGraph& pg = *w.get<v::ParticleGraph>(e);
    pg.asset.id = id;
    pg.auto_random_seed = false;
    pg.seed = 5;
    v::System& sys = v::system_for(w);
    sys.set_gpu(v::gpu_simulates(rn));
    jage::scene::TransformSystem t;
    bool ok = true;
    for (int f = 0; f < frames; ++f) {
        if (before_frame) before_frame(f);
        (void)t.update(w);
        sys.update(1.0f / 60.0f, 1);
        ok = rn.render_to_image(w, settings, img, error) && ok;
    }
    on_gpu = w.get_read<v::ParticleGraphState>(e)->systems[0].on_gpu;
    v::release_system(w);
    return ok;
}

// Metal's file within four levels at one pixel in 500 (another Apple GPU); D3D12 and Vulkan beyond eight levels in at most one in 50 of the
// pixels the effect changes, where the reference differs from the bare scene this device draws
bool against_reference(std::string_view stem, jage::rhi::Backend backend, const std::vector<std::uint8_t>& pixels, const std::vector<std::uint8_t>& bare) {
    const std::string file = std::string(JAGE_VFX_REFS) + "/vfx/" + std::string(stem) + ".rgba";
    std::vector<std::uint8_t> ref;
    const jage::test::ReferenceLoad loaded = jage::test::load_reference(file, pixels, ref, backend == jage::rhi::Backend::Metal);
    if (!loaded) return loaded.outcome == jage::test::ReferenceOutcome::Written;
    if (ref.size() != pixels.size()) { jage::test::keep_actual(file, pixels); return false; }
    const bool metal = backend == jage::rhi::Backend::Metal;
    std::size_t over = 0, worst = 0, effect = 0;
    for (std::size_t i = 0; i < pixels.size() / 4; ++i) {
        int d = 0, e = 0;
        for (std::size_t c = 0; c < 4; ++c) {
            d = std::max(d, std::abs(static_cast<int>(pixels[i * 4 + c]) - static_cast<int>(ref[i * 4 + c])));
            if (i * 4 + c < bare.size()) e = std::max(e, std::abs(static_cast<int>(ref[i * 4 + c]) - static_cast<int>(bare[i * 4 + c])));
        }
        worst = std::max<std::size_t>(worst, static_cast<std::size_t>(d));
        effect += e > 8 ? 1 : 0;
        if (d > (metal ? 4 : 8)) ++over;
    }
    const bool ok = metal ? over * 500 <= pixels.size() / 4 : over * 50 <= effect;
    std::printf("    %s on %s: %zu pixels over the bound of %zu the effect changes, largest difference %zu\n", std::string(stem).c_str(), std::string(jage::rhi::backend_name(backend)).c_str(), over, effect, worst);
    if (!ok) jage::test::keep_actual(file, pixels);
    return ok;
}

// pixels apart by more than `levels` in any channel
std::size_t apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, int levels) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) {
        int d = 0;
        for (std::size_t c = 0; c < 4; ++c) d = std::max(d, std::abs(static_cast<int>(a[i + c]) - static_cast<int>(b[i + c])));
        n += d > levels ? 1 : 0;
    }
    return n;
}

}  // namespace

// Acceptance: each output kind draws its reference image in the test scene, and the CPU and the GPU form draw it through the one output
// path: the same records give the same pixels on one device.
JAGE_TEST(graph_output, each_output_kind_draws_its_reference_on_both_forms) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the graph outputs' pictures");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    (void)bind_flipbook(rn, 0xf1a3e5, true);
    (void)bind_flipbook(rn, 0x530be5, false);
    jage::assets::Image sw_pos_img, sw_neg_img;
    JAGE_CHECK(g::test_texture("textures/smoke-flipbook-pos.png", sw_pos_img) && g::test_texture("textures/smoke-flipbook-neg.png", sw_neg_img));
    (void)rn.textures().add_image("test/graph-smoke-pos", sw_pos_img);
    (void)rn.textures().add_image("test/graph-smoke-neg", sw_neg_img);
    rn.bind_asset_texture(0x530be6, "test/graph-smoke-pos");
    rn.bind_asset_texture(0x530be7, "test/graph-smoke-neg");
    const bool gpu = v::gpu_simulates(rn);
    const std::string flame = std::string("\"texture\": \"") + kFlameSheet + "\", \"flipbook_x\": 4, \"flipbook_y\": 4";
    const std::string smoke = std::string("\"texture\": \"") + kSmokeSheet + "\", \"flipbook_x\": 4, \"flipbook_y\": 4";
    const std::string six_way = "\"positive_lightmap\": \"0000000000530be6\", \"negative_lightmap\": \"0000000000530be7\", \"absorption\": 0.35, \"ambient\": 1, \"flipbook_x\": 4, \"flipbook_y\": 4";
    struct Kind { const char* stem; std::string settings; bool flipbook; };
    const Kind kinds[] = {
        {"graph-unlit-alpha", R"({"blend": "alpha", "sort": "off"})", false},
        {"graph-additive", R"({"blend": "additive", "brightness": 2})", false},
        {"graph-premultiplied", R"({"blend": "premultiplied", "sort": "off"})", false},
        {"graph-opaque", R"({"blend": "opaque"})", false},
        {"graph-lit", "{\"blend\": \"alpha\", \"sort\": \"off\", \"shading\": \"lit\", " + smoke + "}", true},
        {"graph-six-way", "{\"blend\": \"alpha\", \"sort\": \"off\", \"shading\": \"six_way\", " + six_way + "}", true},
        {"graph-flipbook", "{\"blend\": \"additive\", \"flipbook_blend\": true, " + flame + "}", true},
        {"graph-soft", "{\"blend\": \"alpha\", \"sort\": \"off\", \"soft\": true, " + smoke + "}", true},
        {"graph-axes", R"({"blend": "alpha", "sort": "off", "orientation": "fixed_axis"})", false},
    };
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    std::vector<std::uint8_t> bare;
    {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        JAGE_CHECK(rn.render_to_image(w, settings, bare, error));
    }
    for (const Kind& k : kinds) {
        std::vector<std::uint8_t> cpu_img, gpu_img;
        bool on_cpu_gpu = false, on_gpu = false;
        JAGE_CHECK(render_effect(rn, kind_effect("cpu", k.settings, k.flipbook), 12, settings, cpu_img, on_cpu_gpu));
        JAGE_CHECK(!on_cpu_gpu);
        JAGE_CHECK(against_reference(k.stem, dev->capabilities().backend, cpu_img, bare));
        if (k.flipbook) {
            std::vector<std::uint8_t> tracked;
            const auto enabled = "{\"motion_vectors\":true," + k.settings.substr(1);
            JAGE_CHECK(render_effect(rn, kind_effect("cpu", enabled, true), 12, settings, tracked, on_cpu_gpu));
            const auto changed = apart(cpu_img, tracked, 4);
            std::printf("    motion flipbook: %zu pixels beyond four levels\n", changed);
            JAGE_CHECK(!on_cpu_gpu && tracked.size() == cpu_img.size() && changed * 2000 <= cpu_img.size());
            if (gpu) {
                JAGE_CHECK(render_effect(rn, kind_effect("gpu", enabled, true), 12, settings, tracked, on_gpu));
                JAGE_CHECK(on_gpu && tracked.size() == cpu_img.size() && apart(cpu_img, tracked, 4) * 2000 <= cpu_img.size());
            }
        }
        if (!gpu) continue;
        JAGE_CHECK(render_effect(rn, kind_effect("gpu", k.settings, k.flipbook), 12, settings, gpu_img, on_gpu));
        const std::size_t n = apart(cpu_img, gpu_img, 4);
        std::printf("    %s: the GPU form %zu pixels beyond four levels from the CPU form (on the GPU form %d)\n", k.stem, n, on_gpu ? 1 : 0);
        JAGE_CHECK(on_gpu && n * 1000 <= cpu_img.size() / 4);
    }
    if (gpu) {
        std::vector<std::uint8_t> reference, sorted, unsorted;
        bool on_gpu = false;
        constexpr auto alpha = R"({"blend":"alpha","sort":"distance"})";
        JAGE_CHECK(render_effect(rn, kind_effect("cpu", alpha, false, true), 4, settings, reference, on_gpu) && !on_gpu);
        JAGE_CHECK(render_effect(rn, kind_effect("gpu", R"({"blend":"alpha","sort":"off"})", false, true), 4, settings, unsorted, on_gpu) && on_gpu);
        JAGE_CHECK(render_effect(rn, kind_effect("gpu", R"({"blend":"alpha"})", false, true), 4, settings, sorted, on_gpu) && on_gpu);
        JAGE_CHECK(apart(reference, unsorted, 4) * 1000 > reference.size() / 4);
        JAGE_CHECK(apart(reference, sorted, 4) * 1000 <= reference.size() / 4);
        const auto tied = [&](std::string_view path, std::string_view order) {
            Builder b("tied", std::string("{\"capacity\": 48, \"path\": \"") + std::string(path) + "\"}");
            b.input(b.burst, "count", R"({"value":[0]})");
            b.input(b.block(b.spawn, "ConstantRate"), "rate", R"({"value":[480]})");
            const auto life = b.block(b.init, "SetAttribute", R"({"attribute":"lifetime","random":"uniform"})");
            b.input(life, "min", R"({"value":[0.021]})");
            b.input(life, "max", R"({"value":[0.078]})");
            b.input(b.block(b.init, "SetAttribute", R"({"attribute":"position"})"), "value", R"({"value":[0,0.9,0.5]})");
            b.input(b.block(b.init, "SetAttribute", R"({"attribute":"size"})"), "value", R"({"value":[0.6]})");
            b.input(b.block(b.init, "SetAttribute", R"({"attribute":"alpha"})"), "value", R"({"value":[0.55]})");
            const auto color = b.block(b.init, "SetAttribute", R"({"attribute":"color","random":"uniform"})");
            b.input(color, "min", R"({"value":[0,0,0]})");
            b.input(color, "max", R"({"value":[1,1,1]})");
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "sort", Value(std::string(order)), error));
            return b.g;
        };
        for (auto mode : {v::GpuCompaction::Off, v::GpuCompaction::On}) {
            JAGE_CHECK(v::set_gpu_compaction(rn, mode));
            for (const auto* order : {"distance", "youngest_first"}) {
                JAGE_CHECK(render_effect(rn, tied("cpu", order), 10, settings, reference, on_gpu) && !on_gpu);
                JAGE_CHECK(render_effect(rn, tied("gpu", order), 10, settings, sorted, on_gpu) && on_gpu);
                JAGE_CHECK(apart(reference, bare, 4) > 200);
                std::printf("    tied %s: %zu mismatched pixels\n", order, apart(reference, sorted, 0));
                JAGE_CHECK(apart(reference, sorted, 0) == 0);
            }
        }
        JAGE_CHECK(v::set_gpu_compaction(rn, v::GpuCompaction::Auto));
    }
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// An output's own material holds its texture's bindless index: a texture removed and added again under its key (a scene released and
// loaded again) makes the material again, and the effect never samples the freed slot that another texture took meanwhile.
JAGE_TEST(graph_output, a_texture_removed_and_added_again_draws_as_before) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the graph outputs' textures");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const std::string key = "test/graph-output-sheet";
    std::vector<std::uint8_t> orange(16 * 16 * 4), blue(16 * 16 * 4);
    for (std::size_t i = 0; i < orange.size(); i += 4) {
        orange[i] = 255; orange[i + 1] = 140; orange[i + 2] = 20; orange[i + 3] = 255;
        blue[i] = 20; blue[i + 1] = 60; blue[i + 2] = 255; blue[i + 3] = 255;
    }
    (void)rn.textures().add_rgba8(key, 16, 16, orange, true, jage::rhi::BindlessResidency::Global);
    rn.bind_asset_texture(0x7e57, key);
    const g::Graph graph = kind_effect("cpu", R"({"blend": "alpha", "sort": "off", "texture": "0000000000007e57"})", false);
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    std::vector<std::uint8_t> first, again, bare;
    bool on_gpu = false;
    JAGE_CHECK(render_effect(rn, graph, 6, settings, first, on_gpu));
    JAGE_CHECK(rn.textures().remove(key));
    // frames without the effect let the removal complete; then another texture takes the freed slot and the sheet comes back
    {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        for (int f = 0; f < 4; ++f) JAGE_CHECK(rn.render_to_image(w, settings, bare, error));
    }
    (void)rn.textures().add_rgba8("test/graph-output-other", 16, 16, blue, true, jage::rhi::BindlessResidency::Global);
    (void)rn.textures().add_rgba8(key, 16, 16, orange, true, jage::rhi::BindlessResidency::Global);
    JAGE_CHECK(render_effect(rn, graph, 6, settings, again, on_gpu));
    const std::size_t n = apart(first, again, 0);
    std::printf("    the sheet added again: %zu pixels apart from the first picture\n", n);
    JAGE_CHECK(n == 0);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Sorting against transparent geometry: the camera's transparent order takes an output's sorting layer and order before the depth, so a
// far effect of a higher order draws over a near one.
JAGE_TEST(graph_output, the_sorting_order_puts_a_far_effect_over_a_near_one) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the graph outputs' order");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    auto disc = [&](float r, float gr, float bl, int order) {
        Builder b("disc", R"({"capacity": 4, "path": "cpu"})");
        b.lifetime(R"({"value": [30]})");
        const std::string col = b.block(b.init, "SetAttribute", R"({"attribute": "color"})");
        b.input(col, "value", "{\"value\": [" + std::to_string(r) + ", " + std::to_string(gr) + ", " + std::to_string(bl) + "]}");
        const std::string size = b.block(b.init, "SetAttribute", R"({"attribute": "size"})");
        b.input(size, "value", R"({"value": [1.2]})");
        std::string err;
        JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "sorting_order", Value(static_cast<std::int64_t>(order)), err));
        return b.g;
    };
    auto centre_blue_minus_red = [&](int near_order, int far_order) {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        const sc::Vec3 cam_at = w.get_read<jage::scene::Transform>(ts.camera)->position;
        v::link_vfx_components();
        const g::Graph red = disc(1, 0, 0, near_order), blue = disc(0, 0, 1, far_order);
        const std::uint64_t rid = g_asset++, bid = g_asset++;
        JAGE_CHECK(v::bind_graph(rid, red)->ok && v::bind_graph(bid, blue)->ok);
        // the red one two metres nearer the camera on the line to the blue one
        const sc::Vec3 far_at{0, 1, 0};
        const sc::Vec3 d{cam_at.x - far_at.x, cam_at.y - far_at.y, cam_at.z - far_at.z};
        const float l = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        const sc::Vec3 near_at{far_at.x + d.x / l * 2, far_at.y + d.y / l * 2, far_at.z + d.z / l * 2};
        for (const auto& [id, at] : {std::pair{rid, near_at}, std::pair{bid, far_at}}) {
            const Entity e = w.create<jage::scene::Transform, v::ParticleGraph>();
            w.get<jage::scene::Transform>(e)->position = at;
            w.get<v::ParticleGraph>(e)->asset.id = id;
        }
        v::System& sys = v::system_for(w);
        jage::scene::TransformSystem t;
        std::vector<std::uint8_t> img;
        const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
        for (int f = 0; f < 4; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); JAGE_CHECK(rn.render_to_image(w, settings, img, error)); }
        v::release_system(w);
        // the brightest particle pixel decides: blue over red, or red over blue
        long best = 0;
        for (std::size_t i = 0; i + 3 < img.size(); i += 4) {
            const long diff = static_cast<long>(img[i + 2]) - static_cast<long>(img[i]);
            if (std::abs(diff) > std::abs(best)) best = diff;
        }
        return best;
    };
    const long by_depth = centre_blue_minus_red(0, 0), by_order = centre_blue_minus_red(0, 1);
    std::printf("    the strongest pixel's blue less red: %ld by depth alone, %ld with the far one's order above\n", by_depth, by_order);
    JAGE_CHECK(by_depth < 0 && by_order > 0);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

namespace {

// the test effects of the stills: the tablet game's fire, smoke, sparks and water spray on the outputs of part 6
g::Graph fire_effect() {
    Builder b("still-fire", R"({"capacity": 256, "path": "cpu"})");
    std::string error;
    JAGE_CHECK(g::set_setting(b.g, b.spawn, "loop_duration_mode", Value("infinite"), error) && g::set_setting(b.g, b.spawn, "loop_count_mode", Value("infinite"), error));
    b.input(b.burst, "count", R"({"value": [0]})");
    const std::string rate = b.block(b.spawn, "ConstantRate");
    b.input(rate, "rate", R"({"value": [36]})");
    const std::string life = b.block(b.init, "SetAttribute", R"({"attribute": "lifetime", "random": "uniform"})");
    b.input(life, "min", R"({"value": [0.6]})");
    b.input(life, "max", R"({"value": [1.0]})");
    const std::string sphere = b.block(b.init, "PositionSphere", R"({"placement": "volume"})");
    b.input(sphere, "sphere", R"({"value": [0, 0.1, 0, 0.18]})");
    const std::string vel = b.block(b.init, "VelocityDirection", R"({"speed_mode": "random"})");
    b.input(vel, "speed", R"({"value": [0.9]})");
    b.input(vel, "speed_max", R"({"value": [1.5]})");
    const std::string angle = b.block(b.init, "SetAttribute", R"({"attribute": "angle", "random": "uniform"})");
    b.input(angle, "min", R"({"value": [0, 0, -25]})");
    b.input(angle, "max", R"({"value": [0, 0, 25]})");
    const std::string pivot = b.block(b.init, "SetAttribute", R"({"attribute": "pivot"})");
    b.input(pivot, "value", R"({"value": [0, -0.3, 0]})");
    b.block(b.update, "LinearDrag");
    const std::string size = b.block(b.update, "AttributeFromCurve", R"({"attribute": "size"})");
    b.input(size, "curve", R"({"curve": [[0, 0.3, 1.5, 1.5], [0.35, 0.6, 0, 0], [1, 0.2, -1, -1]]})");
    const std::string colour = b.block(b.update, "AttributeFromCurve", R"({"attribute": "color"})");
    b.input(colour, "gradient", R"({"gradient": {"colors": [[0, 1, 0.85, 0.5], [0.4, 1, 0.45, 0.08], [1, 0.6, 0.12, 0.03]], "alphas": [[0, 0], [0.12, 1], [0.7, 0.8], [1, 0]]}})");
    const std::string fb = b.block(b.update, "FlipbookPlayer");
    b.input(fb, "frame_rate", R"({"value": [18]})");
    for (const auto& [k, val] : {std::pair<const char*, Value>{"blend", Value("additive")}, {"texture", Value(kFlameSheet)}, {"flipbook_x", Value(std::int64_t{4})}, {"flipbook_y", Value(std::int64_t{4})},
                                 {"flipbook_blend", Value(true)}, {"soft", Value(true)}, {"brightness", Value(1.6)}})
        JAGE_CHECK(g::set_setting(b.g, b.outputs[0], k, val, error));
    b.input(b.outputs[0], "soft_distance", R"({"value": [0.3]})");
    return b.g;
}

g::Graph smoke_effect() {
    Builder b("still-smoke", R"({"capacity": 128, "path": "cpu"})");
    std::string error;
    JAGE_CHECK(g::set_setting(b.g, b.spawn, "loop_duration_mode", Value("infinite"), error) && g::set_setting(b.g, b.spawn, "loop_count_mode", Value("infinite"), error));
    b.input(b.burst, "count", R"({"value": [0]})");
    const std::string rate = b.block(b.spawn, "ConstantRate");
    b.input(rate, "rate", R"({"value": [20]})");
    const std::string life = b.block(b.init, "SetAttribute", R"({"attribute": "lifetime", "random": "uniform"})");
    b.input(life, "min", R"({"value": [2.6]})");
    b.input(life, "max", R"({"value": [3.6]})");
    const std::string sphere = b.block(b.init, "PositionSphere", R"({"placement": "volume"})");
    b.input(sphere, "sphere", R"({"value": [0, 0.6, 0, 0.25]})");
    const std::string vel = b.block(b.init, "VelocityDirection", R"({"speed_mode": "random"})");
    b.input(vel, "speed", R"({"value": [0.5]})");
    b.input(vel, "speed_max", R"({"value": [0.9]})");
    const std::string spin = b.block(b.init, "SetAttribute", R"({"attribute": "angle", "random": "uniform"})");
    b.input(spin, "min", R"({"value": [0, 0, 0]})");
    b.input(spin, "max", R"({"value": [0, 0, 360]})");
    const std::string turn = b.block(b.init, "SetAttribute", R"({"attribute": "angularVelocity", "random": "uniform"})");
    b.input(turn, "min", R"({"value": [0, 0, -30]})");
    b.input(turn, "max", R"({"value": [0, 0, 30]})");
    const std::string frame = b.block(b.init, "SetAttribute", R"({"attribute": "texIndex", "random": "uniform"})");
    b.input(frame, "min", R"({"value": [0]})");
    b.input(frame, "max", R"({"value": [16]})");
    const std::string turb = b.block(b.update, "Turbulence");
    b.input(turb, "intensity", R"({"value": [0.4]})");
    b.block(b.update, "LinearDrag");
    const std::string size = b.block(b.update, "AttributeFromCurve", R"({"attribute": "size"})");
    b.input(size, "curve", R"({"curve": [[0, 0.7, 1.5, 1.5], [1, 2.2, 0.6, 0.6]]})");
    const std::string colour = b.block(b.update, "AttributeFromCurve", R"({"attribute": "color"})");
    b.input(colour, "gradient", R"({"gradient": {"colors": [[0, 0.42, 0.41, 0.4], [1, 0.26, 0.26, 0.28]], "alphas": [[0, 0], [0.12, 0.85], [0.6, 0.6], [1, 0]]}})");
    for (const auto& [k, val] : {std::pair<const char*, Value>{"blend", Value("alpha")}, {"sort", Value("distance")}, {"shading", Value("lit")}, {"texture", Value(kSmokeSheet)},
                                 {"flipbook_x", Value(std::int64_t{4})}, {"flipbook_y", Value(std::int64_t{4})}, {"soft", Value(true)}})
        JAGE_CHECK(g::set_setting(b.g, b.outputs[0], k, val, error));
    b.input(b.outputs[0], "soft_distance", R"({"value": [0.5]})");
    return b.g;
}

g::Graph sparks_effect() {
    Builder b("still-sparks", R"({"capacity": 256, "path": "cpu"})");
    std::string error;
    JAGE_CHECK(g::set_setting(b.g, b.spawn, "loop_duration_mode", Value("infinite"), error) && g::set_setting(b.g, b.spawn, "loop_count_mode", Value("infinite"), error));
    b.input(b.burst, "count", R"({"value": [0]})");
    const std::string rate = b.block(b.spawn, "ConstantRate");
    b.input(rate, "rate", R"({"value": [90]})");
    const std::string life = b.block(b.init, "SetAttribute", R"({"attribute": "lifetime", "random": "uniform"})");
    b.input(life, "min", R"({"value": [0.5]})");
    b.input(life, "max", R"({"value": [1.1]})");
    const std::string sphere = b.block(b.init, "PositionSphere", R"({"placement": "volume"})");
    b.input(sphere, "sphere", R"({"value": [0, 0.3, 0, 0.1]})");
    const std::string vel = b.block(b.init, "VelocityRandom", R"({"speed_mode": "random"})");
    b.input(vel, "speed", R"({"value": [2.5]})");
    b.input(vel, "speed_max", R"({"value": [5]})");
    const std::string lift = b.block(b.init, "SetAttribute", R"({"attribute": "velocity", "composition": "add"})");
    b.input(lift, "value", R"({"value": [0, 3, 0]})");
    const std::string size = b.block(b.init, "SetAttribute", R"({"attribute": "size"})");
    b.input(size, "value", R"({"value": [0.05]})");
    const std::string scale = b.block(b.init, "SetAttribute", R"({"attribute": "scale"})");
    b.input(scale, "value", R"({"value": [1, 5, 1]})");
    b.block(b.update, "Gravity");
    const std::string drag = b.block(b.update, "LinearDrag");
    b.input(drag, "drag", R"({"value": [0.6]})");
    const std::string colour = b.block(b.update, "AttributeFromCurve", R"({"attribute": "color"})");
    b.input(colour, "gradient", R"({"gradient": {"colors": [[0, 1, 0.95, 0.7], [0.5, 1, 0.55, 0.12], [1, 0.9, 0.2, 0.05]], "alphas": [[0, 1], [0.6, 1], [1, 0]]}})");
    for (const auto& [k, val] : {std::pair<const char*, Value>{"blend", Value("additive")}, {"orientation", Value("along_velocity")}, {"brightness", Value(6.0)}})
        JAGE_CHECK(g::set_setting(b.g, b.outputs[0], k, val, error));
    return b.g;
}

g::Graph water_effect() {
    Builder b("still-water", R"({"capacity": 512, "path": "cpu"})");
    std::string error;
    JAGE_CHECK(g::set_setting(b.g, b.spawn, "loop_duration_mode", Value("infinite"), error) && g::set_setting(b.g, b.spawn, "loop_count_mode", Value("infinite"), error));
    b.input(b.burst, "count", R"({"value": [0]})");
    const std::string rate = b.block(b.spawn, "ConstantRate");
    b.input(rate, "rate", R"({"value": [260]})");
    const std::string life = b.block(b.init, "SetAttribute", R"({"attribute": "lifetime", "random": "uniform"})");
    b.input(life, "min", R"({"value": [1.2]})");
    b.input(life, "max", R"({"value": [1.6]})");
    const std::string sphere = b.block(b.init, "PositionSphere", R"({"placement": "volume"})");
    b.input(sphere, "sphere", R"({"value": [0, 0.2, 0, 0.04]})");
    const std::string vel = b.block(b.init, "VelocityDirection", R"({"speed_mode": "random"})");
    b.input(vel, "direction", R"({"value": [0.75, 0.66, 0]})");
    b.input(vel, "speed", R"({"value": [5.5]})");
    b.input(vel, "speed_max", R"({"value": [6.5]})");
    const std::string spread = b.block(b.init, "SetAttribute", R"({"attribute": "velocity", "composition": "add", "random": "per_component"})");
    b.input(spread, "min", R"({"value": [-0.35, -0.35, -0.35]})");
    b.input(spread, "max", R"({"value": [0.35, 0.35, 0.35]})");
    const std::string size = b.block(b.init, "SetAttribute", R"({"attribute": "size", "random": "uniform"})");
    b.input(size, "min", R"({"value": [0.06]})");
    b.input(size, "max", R"({"value": [0.13]})");
    const std::string scale = b.block(b.init, "SetAttribute", R"({"attribute": "scale"})");
    b.input(scale, "value", R"({"value": [1, 2.2, 1]})");
    const std::string colour = b.block(b.init, "SetAttribute", R"({"attribute": "color"})");
    b.input(colour, "value", R"({"value": [0.75, 0.88, 1]})");
    b.block(b.update, "Gravity");
    const std::string drag = b.block(b.update, "LinearDrag");
    b.input(drag, "drag", R"({"value": [0.25]})");
    const std::string fade = b.block(b.update, "AttributeFromCurve", R"({"attribute": "alpha"})");
    b.input(fade, "curve", R"({"curve": [[0, 0.85, 0, 0], [0.7, 0.8, 0, 0], [1, 0, -3, -3]]})");
    for (const auto& [k, val] : {std::pair<const char*, Value>{"blend", Value("alpha")}, {"sort", Value("distance")}, {"orientation", Value("along_velocity")}, {"brightness", Value(1.1)}})
        JAGE_CHECK(g::set_setting(b.g, b.outputs[0], k, val, error));
    return b.g;
}

}  // namespace

// The four effects the tablet game's artists need play on the outputs with finite records; with JAGE_VFX_GRAPH_STILLS set to a folder
// outside the tree each is also kept there as a 1280 x 720 still at full resolution.
JAGE_TEST(graph_output, fire_smoke_sparks_and_water_spray_draw) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the graph outputs' stills");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    (void)bind_flipbook(rn, 0xf1a3e5, true);
    (void)bind_flipbook(rn, 0x530be5, false);
    const char* stills = std::getenv("JAGE_VFX_GRAPH_STILLS");
    jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    if (stills != nullptr && stills[0] != 0) { settings.width = 1280; settings.height = 720; }
    std::vector<std::uint8_t> none, img;
    bool on_gpu = false;
    {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        JAGE_CHECK(rn.render_to_image(w, settings, none, error));
    }
    // on the floor between the camera (0, 2.2, 6.5) and the test scene's row of shapes, the spray thrown across from the left
    struct Still { const char* name; g::Graph graph; sc::Vec3 at; };
    const Still effects[] = {{"fire", fire_effect(), {0, 0, 3.2f}}, {"smoke", smoke_effect(), {0, 0, 3.2f}}, {"sparks", sparks_effect(), {0, 0, 3.2f}}, {"water-spray", water_effect(), {-1.8f, 0, 3.2f}}};
    for (const auto& [name, graph, at] : effects) {
        JAGE_CHECK(render_effect(rn, graph, 150, settings, img, on_gpu, at));
        const std::size_t changed = apart(img, none, 12);
        std::printf("    %s: %zu pixels changed after 150 frames\n", name, changed);
        JAGE_CHECK(changed > 300);
        if (stills == nullptr || stills[0] == 0) continue;
        jage::assets::Image png;
        png.width = settings.width;
        png.height = settings.height;
        png.channels = 4;
        png.pixels = img;
        const std::string file = std::string(stills) + "/graph-" + name + ".png";
        JAGE_CHECK(jage::platform::write_file(file, jage::assets::encode_png(png)));
        std::printf("    kept %s\n", file.c_str());
    }
    v::detach_renderer(rn);
    jage::jobs::stop();
}

JAGE_TEST(graph_output, only_motion_enabled_moving_particles_write_their_velocity) {
    namespace rn = jage::renderer;
    auto dev = jage::test::create_native_device("vfx-motion", true, "particle motion");
    if (!dev) return;
    if (const auto why = rn::feature_refusal(dev->capabilities(), "aa.method"); !why.empty()) { std::printf("    %s\n", std::string(why).c_str()); return; }
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    v::attach_renderer(renderer);
    auto s = rn::test_scene_settings();
    s.msaa = 1;
    s.aa_method = rn::AaMethod::Temporal;
    s.debug_view = rn::kMotionDebugView;
    for (bool gpu : {false, true}) {
        if (gpu && !v::gpu_simulates(renderer)) continue;
        auto sample = [&](bool motion, bool moving) {
            const auto graph = kind_effect(gpu ? "gpu" : "cpu", motion ? R"({"motion_vectors":true,"sort":"off"})" : R"({"sort":"off"})", false, false, moving);
            std::vector<std::uint8_t> image;
            bool on_gpu = false;
            JAGE_CHECK(render_effect(renderer, graph, 4, s, image, on_gpu));
            JAGE_CHECK(on_gpu == gpu && !image.empty());
            return image;
        };
        const auto off = sample(false, true), still = sample(true, false), moving = sample(true, true);
        const auto quiet = apart(off, still, 4), changed = apart(off, moving, 4);
        std::printf("    motion %s: still %zu moving %zu\n", gpu ? "gpu" : "cpu", quiet, changed);
        JAGE_CHECK(quiet == 0 && changed > 100);
        for (int scenario : {0, 1, 2}) {
            jage::ecs::World w;
            rn::TestScene scene;
            JAGE_CHECK(rn::build_test_scene(renderer, w, scene, error));
            auto* camera = w.get<rn::Camera>(scene.camera);
            camera->orthographic = true;
            camera->ortho_size = 4.5f;
            camera->msaa = 1;
            auto* tr = w.get<jage::scene::Transform>(scene.camera);
            tr->rotation = {};
            tr->position = {0, 0, 6};
            Builder b("motion", gpu ? R"({"path":"gpu"})" : R"({"path":"cpu"})");
            b.input(b.burst, "count", R"({"value":[1]})");
            b.lifetime(R"({"value":[30]})");
            b.input(b.block(b.init, "SetAttribute", R"({"attribute":"size"})"), "value", R"({"value":[2]})");
            b.input(b.block(b.init, "SetAttribute", R"({"attribute":"alpha"})"), "value", scenario == 2 ? R"({"value":[0]})" : R"({"value":[1]})");
            if (scenario != 1) b.input(b.block(b.init, "SetAttribute", R"({"attribute":"velocity"})"), "value", R"({"value":[5,0,0]})");
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "motion_vectors", Value(true), error));
            const auto id = g_asset++;
            const auto bound = v::bind_graph(id, b.g);
            JAGE_CHECK(bound->ok);
            const auto entity = w.create<jage::scene::Transform, v::ParticleGraph>();
            w.get<v::ParticleGraph>(entity)->asset.id = id;
            auto& sys = v::system_for(w);
            sys.set_gpu(v::gpu_simulates(renderer));
            jage::scene::TransformSystem transforms;
            for (int step = 0; step < 4; ++step) {
                if (step < 3) {
                    w.get<jage::scene::Transform>(entity)->position = {scenario == 1 ? 0.2f * static_cast<float>(step) : 0.0f, 0, 3};
                    (void)transforms.update(w);
                    sys.update(0.04f, 1);
                }
                std::vector<float> pixels;
                JAGE_CHECK(renderer.render_to_float(w, s, pixels, error));
                if (step < 2 || pixels.empty()) continue;
                const auto at = (s.height / 2 * s.width + s.width / 2 + 10) * 4;
                const float dx = (pixels[at] - 0.5f) * 16;
                const float dy = (pixels[at + 1] - 0.5f) * 16;
                std::printf("    %s scenario %d step %d motion %.3f %.3f px\n", gpu ? "gpu" : "cpu", scenario, step, static_cast<double>(dx), static_cast<double>(dy));
                JAGE_CHECK(std::abs(dx - (step == 2 && scenario != 2 ? 4.0f : 0.0f)) < 0.12f && std::abs(dy) < 0.12f);
            }
            v::release_system(w);
        }
    }
    v::detach_renderer(renderer);
    jage::jobs::stop();
}

// Six-way shading responds to all six frame directions (with and without motion_vectors), matches lit under flat ambient at 64/255, and applies absorption.
JAGE_TEST(graph_output, six_way_lighting_responds_to_each_of_six_directions_and_absorption_and_ambient) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "six-way directional smoke shading");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    // synthetic linear 6-way lightmaps with six distinct channel values: +X 0.95, +Y 0.78, +Z 0.62, -Z 0.46, -Y 0.30, -X 0.14
    auto solid_linear = [](std::uint8_t r, std::uint8_t gr, std::uint8_t b, std::uint8_t a) {
        jage::assets::Image img;
        img.width = img.height = 8;
        img.srgb = false;
        img.pixels.resize(8 * 8 * 4);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4) { img.pixels[i] = r; img.pixels[i + 1] = gr; img.pixels[i + 2] = b; img.pixels[i + 3] = a; }
        return img;
    };
    (void)rn.textures().add_image("test/sixway-pos", solid_linear(242, 199, 158, 255));
    (void)rn.textures().add_image("test/sixway-neg", solid_linear(36, 77, 117, 255));
    (void)rn.textures().add_image("test/sixway-quarter", solid_linear(64, 64, 64, 255));
    (void)rn.textures().add_image("test/sixway-white", solid_linear(255, 255, 255, 255));
    rn.bind_asset_texture(0x660001, "test/sixway-pos");
    rn.bind_asset_texture(0x660002, "test/sixway-neg");
    rn.bind_asset_texture(0x660003, "test/sixway-quarter");
    rn.bind_asset_texture(0x660004, "test/sixway-white");
    jage::renderer::RenderSettings settings;
    settings.width = 64;
    settings.height = 64;
    auto centre_rgb = [&](sc::Vec3 light_pos, bool has_light, float roll_deg, sc::Vec3 color, float absorption, float ambient, bool motion_vectors, bool flat_ambient, bool lit_mode, bool quarter_maps) {
        jage::ecs::World w;
        jage::renderer::link_renderer_components();
        jage::scene::link_builtin_components();
        v::link_vfx_components();
        // camera at (0, 0, 3) looking along -Z -> billboard T=+X, B=+Y, N=+Z
        const Entity cam = w.create<jage::scene::Transform, jage::renderer::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {0, 0, 3};
        jage::renderer::Camera* c = w.get<jage::renderer::Camera>(cam);
        c->fov = 45; c->layers = 1; c->clear_color = {0, 0, 0, 1}; c->msaa = 1;
        if (flat_ambient) {
            const Entity env = w.create<jage::renderer::Environment>();
            auto* e = w.get<jage::renderer::Environment>(env);
            e->ambient_mode = jage::renderer::AmbientMode::Flat;
            e->ambient_sky_color = {0.45f, 0.45f, 0.45f, 1.0f};
            e->reflection_intensity = 0.0f;
        }
        if (has_light) {
            const Entity l = w.create<jage::scene::Transform, jage::renderer::Light>();
            w.get<jage::scene::Transform>(l)->position = light_pos;
            jage::renderer::Light* li = w.get<jage::renderer::Light>(l);
            li->kind = jage::renderer::LightKind::Point;
            li->range = 30;
            li->color = {1, 1, 1, 1};
            jage::renderer::set_reference_intensity(*li, 22.0f);
            li->shadows = false;
        }
        Builder b("sw-probe", R"({"capacity": 4, "path": "cpu"})");
        b.input(b.burst, "count", R"({"value": [1]})");
        b.lifetime(R"({"value": [30]})");
        const std::string sz = b.block(b.init, "SetAttribute", R"({"attribute": "size"})");
        b.input(sz, "value", R"({"value": [1.8]})");
        const std::string col = b.block(b.init, "SetAttribute", R"({"attribute": "color"})");
        b.input(col, "value", "{\"value\": [" + std::to_string(color.x) + ", " + std::to_string(color.y) + ", " + std::to_string(color.z) + "]}");
        const std::string ang = b.block(b.init, "SetAttribute", R"({"attribute": "angle"})");
        b.input(ang, "value", "{\"value\": [0, 0, " + std::to_string(roll_deg) + "]}");
        std::string err;
        JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "blend", Value("alpha"), err));
        JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "sort", Value("off"), err));
        JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "motion_vectors", Value(motion_vectors), err));
        if (lit_mode) {
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "shading", Value("lit"), err));
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "texture", Value("0000000000660004"), err));
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "smoothness", Value(0.0), err));
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "metallic", Value(0.0), err));
        } else {
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "shading", Value("six_way"), err));
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "positive_lightmap", Value(quarter_maps ? "0000000000660003" : "0000000000660001"), err));
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "negative_lightmap", Value(quarter_maps ? "0000000000660003" : "0000000000660002"), err));
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "absorption", Value(static_cast<double>(absorption)), err));
            JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "ambient", Value(static_cast<double>(ambient)), err));
        }
        const std::uint64_t id = g_asset++;
        JAGE_CHECK(v::bind_graph(id, b.g)->ok);
        const Entity pe = w.create<jage::scene::Transform, v::ParticleGraph>();
        w.get<v::ParticleGraph>(pe)->asset.id = id;
        v::System& sys = v::system_for(w);
        sys.set_gpu(false);
        jage::scene::TransformSystem ts;
        std::vector<std::uint8_t> img;
        for (int f = 0; f < 3; ++f) { (void)ts.update(w); sys.update(1.0f / 60.0f, 1); JAGE_CHECK(rn.render_to_image(w, settings, img, err)); }
        v::release_system(w);
        const std::size_t off = (32u * 64u + 32u) * 4u;
        return std::array<int, 3>{img[off], img[off + 1], img[off + 2]};
    };
    for (bool motion : {false, true}) {
        const auto px = centre_rgb({5, 0, 0}, true, 0, {1, 1, 1}, 0, 0, motion, false, false, false);
        const auto py = centre_rgb({0, 5, 0}, true, 0, {1, 1, 1}, 0, 0, motion, false, false, false);
        const auto pz = centre_rgb({0, 0, 5}, true, 0, {1, 1, 1}, 0, 0, motion, false, false, false);
        const auto nz = centre_rgb({0, 0, -5}, true, 0, {1, 1, 1}, 0, 0, motion, false, false, false);
        const auto ny = centre_rgb({0, -5, 0}, true, 0, {1, 1, 1}, 0, 0, motion, false, false, false);
        const auto nx = centre_rgb({-5, 0, 0}, true, 0, {1, 1, 1}, 0, 0, motion, false, false, false);
        std::printf("    six directions (motion=%d) centre R: +X=%d +Y=%d +Z=%d -Z=%d -Y=%d -X=%d\n", motion ? 1 : 0, px[0], py[0], pz[0], nz[0], ny[0], nx[0]);
        JAGE_CHECK(px[0] > py[0] + 10 && py[0] > pz[0] + 10 && pz[0] > nz[0] + 10 && nz[0] > ny[0] + 10 && ny[0] > nx[0] + 10 && nx[0] > 5);
        // rolling the quad 90 degrees rotates T onto +Y, so a +Y world light samples pos.r (+X) even with motion_vectors packed into tangent.w
        const auto py_rolled = centre_rgb({0, 5, 0}, true, 90, {1, 1, 1}, 0, 0, motion, false, false, false);
        std::printf("    rolled 90 deg (motion=%d) +Y light R=%d (unrolled +X=%d, +Y=%d)\n", motion ? 1 : 0, py_rolled[0], px[0], py[0]);
        JAGE_CHECK(std::abs(py_rolled[0] - px[0]) <= 4 && py_rolled[0] > py[0] + 10);
    }
    // chromatic absorption deepens low-transmittance colours: warm orange smoke under -X dims blue much faster than red
    const auto abs0 = centre_rgb({-5, 0, 0}, true, 0, {0.9f, 0.45f, 0.2f}, 0.0f, 0, false, false, false, false);
    const auto abs1 = centre_rgb({-5, 0, 0}, true, 0, {0.9f, 0.45f, 0.2f}, 0.9f, 0, false, false, false, false);
    std::printf("    absorption 0=(%d,%d,%d) vs 0.9=(%d,%d,%d)\n", abs0[0], abs0[1], abs0[2], abs1[0], abs1[1], abs1[2]);
    JAGE_CHECK(abs1[0] < abs0[0] && abs1[2] < abs0[2] && abs1[2] * abs0[0] < abs0[2] * abs1[0]);
    // ambient parity: solid 64/255 lightmaps under flat ambient match a lit quad of the same colour within 10 percent
    const auto amb0 = centre_rgb({0, 0, 0}, false, 0, {1, 1, 1}, 0, 0.0f, false, true, false, true);
    const auto amb_sw = centre_rgb({0, 0, 0}, false, 0, {1, 1, 1}, 0, 1.0f, false, true, false, true);
    const auto amb_lit = centre_rgb({0, 0, 0}, false, 0, {1, 1, 1}, 0, 1.0f, false, true, true, false);
    std::printf("    flat ambient parity: amb0=(%d,%d,%d) six_way(64/255)=(%d,%d,%d) lit=(%d,%d,%d)\n",
                amb0[0], amb0[1], amb0[2], amb_sw[0], amb_sw[1], amb_sw[2], amb_lit[0], amb_lit[1], amb_lit[2]);
    JAGE_CHECK(amb0[0] == 0 && amb0[1] == 0 && amb0[2] == 0);
    JAGE_CHECK(amb_lit[0] > 80 && std::abs(amb_sw[0] - amb_lit[0]) * 10 <= amb_lit[0]);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Output normal maps and six-way lightmaps bind as linear textures when their import leaves sRGB unset, while base textures bind sRGB.
JAGE_TEST(graph_output, output_normal_and_six_way_maps_bind_as_linear_textures) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "linear texture binding");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir tmp("vfx-linear-maps");
    const std::string root = tmp.path();
    namespace pf = jage::platform;
    JAGE_CHECK(pf::create_directories(pf::join(root, "assets/vfx")));
    JAGE_CHECK(pf::write_text(pf::join(root, "project.json"), R"({"format": "jage-project", "version": 1, "name": "Lin", "documents": [], "settings": {}})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [
        {"id": "0000000000770001", "path": "vfx/lin.vfxgraph.json", "licence": "proprietary", "settings": {}},
        {"id": "0000000000770002", "path": "vfx/base.png", "licence": "proprietary", "settings": {}},
        {"id": "0000000000770003", "path": "vfx/norm.png", "licence": "proprietary", "settings": {}},
        {"id": "0000000000770004", "path": "vfx/pos.png", "licence": "proprietary", "settings": {}},
        {"id": "0000000000770005", "path": "vfx/neg.png", "licence": "proprietary", "settings": {}}]})"));
    jage::assets::Image png;
    png.width = png.height = 4;
    png.pixels.assign(4 * 4 * 4, 128);
    const std::vector<std::uint8_t> encoded = jage::assets::encode_png(png);
    for (const char* name : {"base.png", "norm.png", "pos.png", "neg.png"})
        JAGE_CHECK(pf::write_file(pf::join(root, std::string("assets/vfx/") + name), encoded));
    Builder b("lin");
    std::string error;
    JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "shading", Value("six_way"), error));
    JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "texture", Value("base.png"), error));
    JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "normal_map", Value("norm.png"), error));
    JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "positive_lightmap", Value("pos.png"), error));
    JAGE_CHECK(g::set_setting(b.g, b.outputs[0], "negative_lightmap", Value("neg.png"), error));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets/vfx/lin.vfxgraph.json"), b.g.write()));
    jage::scene::Project project;
    JAGE_CHECK(project.open(root, error));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    jage::scene::Document doc;
    doc.create("fx", jage::scene::LocalId{}).components["ParticleGraph"] = Value(jage::core::json::Object{{"asset", Value("0000000000770001")}});
    jage::renderer::Renderer rn(*dev);
    JAGE_CHECK(rn.init(error));
    JAGE_CHECK(jage::renderer::bind_project_assets(rn, project, db, doc, error) && error.empty());
    const auto fmt = [&](std::uint64_t id) { return rn.textures().format(rn.asset_texture_key(id)); };
    JAGE_CHECK(fmt(0x770002) != jage::rhi::Format::Unknown && jage::rhi::format_is_srgb(fmt(0x770002)));
    for (std::uint64_t id : {0x770003ull, 0x770004ull, 0x770005ull})
        JAGE_CHECK(fmt(id) != jage::rhi::Format::Unknown && !jage::rhi::format_is_srgb(fmt(id)));
    jage::jobs::stop();
}

namespace {

// a probe mesh of three arms from its origin, one along each axis: vertex 1 is +x, 2 is +y, 3 is +z
void arm_mesh(v::ExpandProbe& p, V3 normal = {0, 0, 1}, V3 tangent = {1, 0, 0}) {
    const float at[4][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    for (const auto& a : at) {
        jage::renderer::GpuVertex gv{};
        gv.px = a[0]; gv.py = a[1]; gv.pz = a[2];
        gv.nx = normal.x; gv.ny = normal.y; gv.nz = normal.z; gv.tx = tangent.x; gv.ty = tangent.y; gv.tz = tangent.z; gv.tw = 1;
        gv.color = 0xffffffffu;
        p.mesh.push_back(gv);
    }
    p.mesh_indices = {0, 1, 2, 0, 2, 3};
}

// an OutputMesh's expansion of `count` records from ring slot `first` of `slots`: the mesh's vertices per record
bool expand_mesh(jage::rhi::Device& dev, const v::GraphOutputDraw& look, const Camera& cam, const std::vector<v::ExpandRecord>& records, std::uint32_t first, std::uint32_t count, std::vector<jage::renderer::GpuVertex>& out,
                 V3 normal = {0, 0, 1}, V3 tangent = {1, 0, 0}) {
    v::GraphExpandView view;
    view.camera = cam.world;
    v::ExpandProbe p;
    p.params = v::graph_expand_params(look, view, jage::scene::Mat4{}, count);
    arm_mesh(p, normal, tangent);
    v::graph_mesh_params(p.params, static_cast<std::uint32_t>(p.mesh.size()), static_cast<std::uint32_t>(p.mesh_indices.size()));
    p.params.ring[0] = first;
    p.params.ring[1] = static_cast<std::uint32_t>(records.size());
    p.records = records;
    std::vector<std::uint32_t> indices;
    bool captured = false;
    std::string error;
    const bool ok = v::run_expand_probe(dev, p, out, indices, captured, error);
    if (!ok) std::printf("    mesh expansion: %s\n", error.c_str());
    return ok && out.size() == static_cast<std::size_t>(count) * 4 && indices.size() == static_cast<std::size_t>(count) * 6;
}

}  // namespace

// Acceptance (mesh output): an OutputMesh turns its mesh by the output's alignment as a quad of that alignment turns, the particle's
// angle within it; it reads its records from the ring as the GPU form lays them out, and a dead slot's mesh collapses to its position.
JAGE_TEST(graph_output, an_output_mesh_turns_by_its_alignment_and_reads_the_ring) {
    std::unique_ptr<jage::rhi::Device> dev = device();
    if (!dev) return;
    const V3 p{0, 0, -5}, vel{1, 1, 0};
    const Camera cam = look_from({3, 1, 2}, p);
    const V3 none{0, 0, 0};
    const V3 to_cam = unit(sub(cam.at, p));
    const V3 flat = unit(V3{to_cam.x, 0, to_cam.z});
    const V3 back{-cam.forward.x, -cam.forward.y, -cam.forward.z};
    struct Case { const char* name; const char* settings; const char* angle; V3 x, y, z; };
    const Case cases[] = {
        {"face_camera_plane", R"({"orientation": "face_camera_plane"})", nullptr, cam.right, cam.up, back},
        {"face_camera_plane, angle z 90", R"({"orientation": "face_camera_plane"})", R"({"value": [0, 0, 90]})", cam.up, {-cam.right.x, -cam.right.y, -cam.right.z}, back},
        {"face_camera_position", R"({"orientation": "face_camera_position"})", nullptr, none, none, to_cam},
        {"along_velocity", R"({"orientation": "along_velocity"})", nullptr, none, unit(vel), none},
        {"fixed_axis", R"({"orientation": "fixed_axis"})", nullptr, none, {0, 1, 0}, flat},
        {"look_at_position", R"({"orientation": "look_at_position"})", nullptr, none, none, unit(sub({0, 0, 0}, p))},
        {"advanced", R"({"orientation": "advanced"})", nullptr, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}},
        {"advanced, angle y 90", R"({"orientation": "advanced"})", R"({"value": [0, 90, 0]})", {0, 0, -1}, {0, 1, 0}, {1, 0, 0}},
    };
    for (const Case& c : cases) {
        OneParticle one(c.settings);
        one.set("position", R"({"value": [0, 0, -5]})");
        one.set("velocity", R"({"value": [1, 1, 0]})");
        if (c.angle != nullptr) one.set("angle", c.angle);
        const v::ExpandRecord rec = one.run(cam);
        v::GraphOutputDraw look = one.look();
        look.mesh_output = true;
        // the live record in ring slot 2 of 3, the window starting there
        v::ExpandRecord dead{};
        std::vector<jage::renderer::GpuVertex> vx;
        JAGE_CHECK(expand_mesh(*dev, look, cam, {dead, dead, rec}, 2, 1, vx));
        if (vx.size() != 4) continue;
        const V3 x = sub(pos(vx[1]), pos(vx[0])), y = sub(pos(vx[2]), pos(vx[0])), z = sub(pos(vx[3]), pos(vx[0]));
        const bool ok = std::fabs(len(x) - 1) < 1e-4f && std::fabs(len(y) - 1) < 1e-4f && std::fabs(len(z) - 1) < 1e-4f && std::fabs(dot(unit(x), unit(y))) < 1e-4f &&
                        along(cross(x, y), z) && dot(cross(x, y), z) > 0 && (len(c.x) == 0 || along(x, c.x)) && (len(c.y) == 0 || along(y, c.y)) && (len(c.z) == 0 || along(z, c.z));
        std::printf("    %s: x (%.3f %.3f %.3f), y (%.3f %.3f %.3f), z (%.3f %.3f %.3f)%s\n", c.name, D(x.x), D(x.y), D(x.z), D(y.x), D(y.y), D(y.z), D(z.x), D(z.y), D(z.z), ok ? "" : " WRONG");
        JAGE_CHECK(ok);
        // the window wraps: its second particle reads slot 0, a dead one, whose mesh is its position alone
        std::vector<jage::renderer::GpuVertex> wrap;
        JAGE_CHECK(expand_mesh(*dev, look, cam, {dead, dead, rec}, 2, 2, wrap));
        if (wrap.size() != 8) continue;
        bool collapsed = true;
        for (int k = 5; k < 8; ++k) collapsed = collapsed && len(sub(pos(wrap[static_cast<std::size_t>(k)]), pos(wrap[4]))) == 0;
        JAGE_CHECK(collapsed && len(sub(pos(wrap[1]), pos(vx[1]))) < 1e-5f);
    }
}

// Acceptance (mesh output on the GPU form): an OutputMesh draws the test scene's cube per particle, turned by its angle and shaded by
// its own lit material, its reference image on the CPU form and the CPU form's picture on the GPU form.
JAGE_TEST(graph_output, an_output_mesh_draws_its_reference_on_both_forms) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the graph mesh output's picture");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    constexpr std::uint64_t kCube = 0xc0be;
    auto effect = [&](std::string_view path, std::string_view mesh = "000000000000c0be") {
        g::Graph graph = kind_effect(path, "{\"blend\": \"opaque\", \"shading\": \"lit\", \"mesh\": \"" + std::string(mesh) + "\"}", false, false, false, "OutputMesh");
        std::string init, error2;
        for (const g::Node& n : graph.nodes) if (n.kind == "Initialize") init = n.id;
        std::string angle;
        JAGE_CHECK(g::add_block(graph, init, "SetAttribute", -1, json(R"({"attribute": "angle", "random": "per_component"})"), angle, error2));
        JAGE_CHECK(g::set_input(graph, angle, "min", json(R"({"value": [0, 0, 0]})"), error2) && g::set_input(graph, angle, "max", json(R"({"value": [360, 360, 360]})"), error2));
        std::string size;
        for (const g::Node& n : graph.nodes) if (n.kind == "SetAttribute" && n.setting("attribute") == "size") size = n.id;
        JAGE_CHECK(g::set_input(graph, size, "value", json(R"({"value": [0.3]})"), error2));
        return graph;
    };
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    std::vector<std::uint8_t> bare, cpu_img, gpu_img;
    {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        JAGE_CHECK(rn.render_to_image(w, settings, bare, error));
    }
    bool on_gpu = false;
    JAGE_CHECK(render_effect(rn, effect("cpu"), 12, settings, cpu_img, on_gpu, {0, 0, 0}, kCube));
    JAGE_CHECK(!on_gpu);
    const std::size_t drawn = apart(cpu_img, bare, 8);
    std::printf("    the cubes change %zu pixels of the bare scene\n", drawn);
    JAGE_CHECK(drawn > 500);
    JAGE_CHECK(against_reference("graph-mesh", dev->capabilities().backend, cpu_img, bare));
    if (v::gpu_simulates(rn)) {
        JAGE_CHECK(render_effect(rn, effect("gpu"), 12, settings, gpu_img, on_gpu, {0, 0, 0}, kCube));
        const std::size_t n = apart(cpu_img, gpu_img, 4);
        std::printf("    graph-mesh: the GPU form %zu pixels beyond four levels from the CPU form (on the GPU form %d)\n", n, on_gpu ? 1 : 0);
        JAGE_CHECK(on_gpu && n * 1000 <= cpu_img.size() / 4);
    }
    // a mesh the renderer has not bound draws nothing, and says so once when it is still missing after 8 frames
    std::vector<std::uint8_t> unbound;
    {
        WarningCount warned("000000000000dead is not bound");
        JAGE_CHECK(render_effect(rn, effect("cpu", "000000000000dead"), 4, settings, unbound, on_gpu));
        JAGE_CHECK(apart(unbound, bare, 0) == 0 && warned.count == 0);
        JAGE_CHECK(render_effect(rn, effect("cpu", "000000000000dead"), 12, settings, unbound, on_gpu));
        std::printf("    an unbound mesh: %zu warnings\n", warned.count);
        JAGE_CHECK(apart(unbound, bare, 0) == 0 && warned.count == 1);
    }
    v::detach_renderer(rn);
    jage::jobs::stop();
}

namespace {

// an unlit additive shader graph: the particle's vertex colour times its _Tint property, white by default
constexpr const char* kTintGraph = R"({
  "format": "jage-shadergraph", "version": 1, "name": "VfxTint", "kind": "shader",
  "target": {"material": "unlit", "surface": "transparent", "alpha_mode": "additive", "render_face": "both", "alpha_clip": false, "cast_shadows": false, "receive_shadows": false},
  "properties": [{"id": "p_tint", "name": "Tint", "reference": "_Tint", "type": "color", "value": [1, 1, 1, 1], "hdr": true, "exposed": true, "declaration": "per_material"}],
  "fragment_blocks": ["b_base", "b_alpha"],
  "nodes": [
    {"id": "b_alpha", "kind": "Block", "position": [320, 80], "settings": {"descriptor": "SurfaceDescription.Alpha"}},
    {"id": "b_base", "kind": "Block", "position": [320, 0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
    {"id": "n_mul", "kind": "Multiply", "position": [120, 0]},
    {"id": "n_split", "kind": "Split", "position": [200, 80]},
    {"id": "n_tint", "kind": "Property", "position": [0, 80], "settings": {"property": "p_tint"}},
    {"id": "n_vc", "kind": "VertexColor", "position": [0, 0]}
  ],
  "edges": [
    {"from": ["n_vc", 0], "to": ["n_mul", 0]}, {"from": ["n_tint", 0], "to": ["n_mul", 1]},
    {"from": ["n_mul", 2], "to": ["b_base", 0]}, {"from": ["n_mul", 2], "to": ["n_split", 0]}, {"from": ["n_split", 4], "to": ["b_alpha", 0]}
  ]
})";
constexpr std::uint64_t kTintMaterial = 0x7147;

// a graph's material under an asset id, kept for the outputs' copies as a scene's bind keeps it; again under one id: a new binding
bool bind_graph_material(jage::renderer::Renderer& rn, const jage::test::TempDir& dir, std::string_view stem, std::string_view text, std::uint64_t asset = kTintMaterial) {
    const std::string file = std::string(stem) + ".shadergraph.json", key = "vfx-test/" + std::string(stem);
    JAGE_CHECK(jage::platform::write_text(dir.child(file), text));
    Value mat;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse("{\"shader\": \"ShaderGraph\", \"graph\": \"" + file + "\", \"properties\": {}}", mat, perr));
    std::vector<std::string> issues;
    jage::renderer::GraphMaterialLayout layout;
    const jage::renderer::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    const std::uint32_t index = jage::renderer::load_graph_material(rn.materials(), rn.textures(), key, mat, dir.path(), none, issues, {}, &layout);
    for (const std::string& i : issues) std::printf("    %s material: %s\n", std::string(stem).c_str(), i.c_str());
    auto source = std::make_shared<jage::renderer::GraphMaterialSource>();
    source->assets_dir = dir.path();
    std::string error;
    const bool loaded = jage::shadergraph::load_graph(dir.child(file), source->graph, error);
    if (!loaded) std::printf("    %s graph: %s\n", std::string(stem).c_str(), error.c_str());
    if (index == 0xFFFFFFFFu || !issues.empty() || !loaded) return false;
    rn.bind_material(asset, index);
    rn.bind_graph_material_asset(asset, std::move(source), mat, key, index, std::move(layout));
    return true;
}

bool bind_tint_material(jage::renderer::Renderer& rn, const jage::test::TempDir& dir) { return bind_graph_material(rn, dir, "vfx_tint", kTintGraph); }

// the kind effect drawn with the tint material, its _Tint set from the exposed colour property Tint through a ShaderGraphProperty
g::Graph tint_effect(std::string_view path) {
    g::Graph graph = kind_effect(path, R"({"blend": "additive", "material": "0000000000007147"})", false);
    std::string out, prop, get, block, error;
    for (const g::Node& n : graph.nodes) if (n.kind == "OutputQuad") out = n.id;
    JAGE_CHECK(g::add_property(graph, "color", "Tint", prop, error));
    JAGE_CHECK(g::set_property(graph, prop, "value", json(R"({"value": [1, 0.3, 0.1, 1]})"), error));
    JAGE_CHECK(g::add_node(graph, "Property", 0, 0, json("{\"property\": \"" + prop + "\"}"), get, error));
    JAGE_CHECK(g::add_block(graph, out, "ShaderGraphProperty", -1, json(R"({"reference": "_Tint", "type": "color"})"), block, error));
    JAGE_CHECK(g::connect(graph, g::PortRef{get, "value"}, g::PortRef{block, "value"}, error));
    return graph;
}

// the mean of a channel over the pixels an effect changed
double mean_changed(const std::vector<std::uint8_t>& img, const std::vector<std::uint8_t>& bare, std::size_t channel) {
    double sum = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < img.size() && i + 3 < bare.size(); i += 4) {
        int d = 0;
        for (std::size_t c = 0; c < 3; ++c) d = std::max(d, std::abs(static_cast<int>(img[i + c]) - static_cast<int>(bare[i + c])));
        if (d <= 8) continue;
        sum += static_cast<double>(img[i + channel]) - static_cast<double>(bare[i + channel]);
        ++n;
    }
    return n > 0 ? sum / static_cast<double>(n) : 0.0;
}

}  // namespace

// Acceptance (shader-graph outputs): a named graph material draws, its ShaderGraphProperty set per output copy from frame values;
// the property's default draws the reference, an entity's override its own colour, on both forms alike.
JAGE_TEST(graph_output, a_shader_graph_output_takes_its_properties_per_entity) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the graph shader graph output's picture");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const jage::test::TempDir dir("vfx-graph-shadergraph");
    JAGE_CHECK(bind_tint_material(rn, dir));
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    std::vector<std::uint8_t> bare, plain, tinted, blue, gpu_img;
    {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        JAGE_CHECK(rn.render_to_image(w, settings, bare, error));
    }
    bool on_gpu = false;
    // the material alone: white _Tint
    JAGE_CHECK(render_effect(rn, kind_effect("cpu", R"({"blend": "additive", "material": "0000000000007147"})", false), 12, settings, plain, on_gpu));
    JAGE_CHECK(render_effect(rn, tint_effect("cpu"), 12, settings, tinted, on_gpu));
    JAGE_CHECK(against_reference("graph-shadergraph", dev->capabilities().backend, tinted, bare));
    // an entity's override of the exposed property reaches its copy of the material alone
    const g::Graph blue_graph = tint_effect("cpu");
    {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        v::link_vfx_components();
        const std::uint64_t id = g_asset++;
        JAGE_CHECK(v::bind_graph(id, blue_graph)->ok);
        const Entity e = w.create<jage::scene::Transform, v::ParticleGraph>();
        v::ParticleGraph& pg = *w.get<v::ParticleGraph>(e);
        pg.asset.id = id;
        pg.auto_random_seed = false;
        pg.seed = 5;
        const double value[4] = {0.1, 0.4, 1, 1};
        JAGE_CHECK(v::set_graph_property(w, e, "Tint", value));
        v::System& sys = v::system_for(w);
        sys.set_gpu(v::gpu_simulates(rn));
        jage::scene::TransformSystem t;
        for (int f = 0; f < 12; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); JAGE_CHECK(rn.render_to_image(w, settings, blue, error)); }
        v::release_system(w);
    }
    const double plain_red = mean_changed(plain, bare, 0), plain_blue = mean_changed(plain, bare, 2);
    const double red = mean_changed(tinted, bare, 0), green = mean_changed(tinted, bare, 1), blue_of_red = mean_changed(tinted, bare, 2);
    const double override_red = mean_changed(blue, bare, 0), override_blue = mean_changed(blue, bare, 2);
    std::printf("    mean change red / blue: white tint %.1f / %.1f, the property's default %.1f / %.1f (green %.1f), the override %.1f / %.1f\n", plain_red, plain_blue, red, blue_of_red, green, override_red, override_blue);
    JAGE_CHECK(apart(plain, tinted, 8) > 300 && blue_of_red < plain_blue * 0.5 && override_blue > override_red && override_red < red * 0.5);
    if (v::gpu_simulates(rn)) {
        JAGE_CHECK(render_effect(rn, tint_effect("gpu"), 12, settings, gpu_img, on_gpu));
        const std::size_t n = apart(tinted, gpu_img, 4);
        std::printf("    graph-shadergraph: the GPU form %zu pixels beyond four levels from the CPU form (on the GPU form %d)\n", n, on_gpu ? 1 : 0);
        JAGE_CHECK(on_gpu && n * 1000 <= tinted.size() / 4);
    }
    v::detach_renderer(rn);
    jage::jobs::stop();
}

namespace {

// one particle of size 1 at its entity drawing `mesh` with the world's axes, on the form of `path`
g::Graph one_mesh_effect(std::string_view path, std::string_view mesh, std::uint32_t capacity = 4, std::uint32_t count = 1) {
    Builder b("one-mesh", "{\"capacity\": " + std::to_string(capacity) + ", \"path\": \"" + std::string(path) + "\"}", 0);
    std::string out, error;
    JAGE_CHECK(g::add_context(b.g, "OutputMesh", 0, 3, Value(), out, error) && g::connect_flow(b.g, b.update, 0, out, 0, error));
    b.outputs.push_back(out);
    b.input(b.burst, "count", "{\"value\": [" + std::to_string(count) + "]}");
    b.lifetime(R"({"value": [30]})");
    b.input(b.block(b.init, "SetAttribute", R"({"attribute": "size"})"), "value", R"({"value": [1]})");
    const Value settings = json("{\"blend\": \"opaque\", \"orientation\": \"advanced\", \"mesh\": \"" + std::string(mesh) + "\"}");
    for (const auto& [k, val] : settings.as_object()) JAGE_CHECK(g::set_setting(b.g, out, k, val, error));
    return b.g;
}

// a world of the test scene and effects at their places, stepped and drawn a frame at a time
struct EffectWorld {
    jage::renderer::Renderer& rn;
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    std::vector<Entity> effects;
    jage::scene::TransformSystem transforms;
    EffectWorld(jage::renderer::Renderer& r, const std::vector<std::pair<g::Graph, sc::Vec3>>& placed) : rn(r) {
        std::string error;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        v::link_vfx_components();
        for (const auto& [graph, at] : placed) {
            const std::uint64_t id = g_asset++;
            JAGE_CHECK(v::bind_graph(id, graph)->ok);
            const Entity e = w.create<jage::scene::Transform, v::ParticleGraph>();
            w.get<jage::scene::Transform>(e)->position = at;
            v::ParticleGraph& pg = *w.get<v::ParticleGraph>(e);
            pg.asset.id = id;
            pg.auto_random_seed = false;
            pg.seed = 5;
            effects.push_back(e);
        }
        v::system_for(w).set_gpu(v::gpu_simulates(rn));
    }
    ~EffectWorld() { v::release_system(w); }
    EffectWorld(const EffectWorld&) = delete;
    EffectWorld& operator=(const EffectWorld&) = delete;
    bool frame(const jage::renderer::RenderSettings& settings, std::vector<std::uint8_t>& img) {
        std::string error;
        (void)transforms.update(w);
        v::system_for(w).update(1.0f / 60.0f, 1);
        return rn.render_to_image(w, settings, img, error);
    }
};

// GPU milliseconds per frame of the passes named `pass` over `frames` frames after `warm` ones
double pass_ms(jage::rhi::Device& dev, EffectWorld& ew, const jage::renderer::RenderSettings& settings, std::string_view pass, std::uint32_t warm, std::uint32_t frames) {
    namespace r = jage::rhi;
    jage::rendergraph::Graph graph(dev);
    graph.set_gpu_timing(jage::rendergraph::GpuTiming::On);
    r::TextureDesc td;
    td.width = settings.width;
    td.height = settings.height;
    const bool hdr = dev.capabilities().hdr_targets && dev.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
    td.format = hdr ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "vfx-tests-timed-target";
    const r::TextureHandle target = dev.create_texture(td);
    double ms = 0;
    for (std::uint32_t f = 0; f < warm + frames; ++f) {
        (void)ew.transforms.update(ew.w);
        v::system_for(ew.w).update(1.0f / 60.0f, 1);
        dev.begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId tid = graph.import_texture(target, r::ResourceState::Common, "vfx-tests-timed-target");
        ew.rn.render(ew.w, graph, tid, settings);
        graph.export_resource(tid, r::ResourceState::Common);
        const bool ok = graph.compile();
        JAGE_CHECK(ok);
        if (ok) graph.execute();
        dev.end_frame();
        if (ok && f >= warm)
            for (const jage::rendergraph::PassStats& p : graph.frame_data().passes)
                if (p.name == pass) ms += static_cast<double>(p.gpu_ns) / 1e6 / frames;
    }
    dev.wait_idle();
    dev.destroy(target);
    return ms;
}

// the test scene with nothing in it
std::vector<std::uint8_t> bare_scene(jage::renderer::Renderer& rn, const jage::renderer::RenderSettings& settings) {
    std::vector<std::uint8_t> bare;
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    std::string error;
    JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
    JAGE_CHECK(rn.render_to_image(w, settings, bare, error));
    return bare;
}

// mean_changed over the left or the right half of the picture
double mean_changed_half(const std::vector<std::uint8_t>& img, const std::vector<std::uint8_t>& bare, std::size_t channel, std::uint32_t width, bool left) {
    std::vector<std::uint8_t> a = img, b = bare;
    for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4)
        if (((i / 4) % width < width / 2) != left) for (std::size_t c = 0; c < 4; ++c) a[i + c] = b[i + c];
    return mean_changed(a, b, channel);
}

// an unlit additive graph that draws the vertex colour times its _Mask texture
constexpr const char* kMaskGraph = R"({
  "format": "jage-shadergraph", "version": 1, "name": "VfxMask", "kind": "shader",
  "target": {"material": "unlit", "surface": "transparent", "alpha_mode": "additive", "render_face": "both", "alpha_clip": false, "cast_shadows": false, "receive_shadows": false},
  "properties": [{"id": "p_mask", "name": "Mask", "reference": "_Mask", "type": "texture2d", "value": [1, 1, 1, 1], "exposed": true, "declaration": "per_material"}],
  "fragment_blocks": ["b_base", "b_alpha"],
  "nodes": [
    {"id": "b_alpha", "kind": "Block", "position": [320, 80], "settings": {"descriptor": "SurfaceDescription.Alpha"}},
    {"id": "b_base", "kind": "Block", "position": [320, 0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
    {"id": "n_mask", "kind": "Property", "position": [0, 80], "settings": {"property": "p_mask"}},
    {"id": "n_mul", "kind": "Multiply", "position": [120, 0]},
    {"id": "n_sample", "kind": "SampleTexture2D", "position": [60, 80]},
    {"id": "n_split", "kind": "Split", "position": [200, 80]},
    {"id": "n_vc", "kind": "VertexColor", "position": [0, 0]}
  ],
  "edges": [
    {"from": ["n_mask", 0], "to": ["n_sample", 1]}, {"from": ["n_vc", 0], "to": ["n_mul", 0]}, {"from": ["n_sample", 0], "to": ["n_mul", 1]},
    {"from": ["n_mul", 2], "to": ["b_base", 0]}, {"from": ["n_mul", 2], "to": ["n_split", 0]}, {"from": ["n_split", 4], "to": ["b_alpha", 0]}
  ]
})";

}  // namespace

// Bug: the GPU form sized a mesh output's vertices by the system's capacity, so one live particle of a 4096-slot system took 4096 meshes
// of vertices; and nothing bounded particles times the mesh's vertices and indices, whose 32-bit products wrapped.
JAGE_TEST(graph_output, a_mesh_output_takes_vertices_for_its_window_and_draws_nothing_over_the_limit) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the mesh output's vertex arena");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    const std::vector<std::uint8_t> bare = bare_scene(rn, settings);
    constexpr std::uint64_t kSphere = 0x5bea, kGrid = 0x691d;
    if (v::gpu_simulates(rn)) {
        std::vector<std::uint8_t> img;
        bool on_gpu = false;
        const std::uint32_t sphere = rn.meshes().add_primitive("test/vfx-sphere", jage::renderer::make_sphere(0.5f, 32, 16));
        JAGE_CHECK(render_effect(rn, one_mesh_effect("gpu", "0000000000005bea", 4096), 6, settings, img, on_gpu, {0, 1, 0}, kSphere, sphere));
        const v::ParticleArenaBytes bytes = v::particle_arena_bytes(rn);
        const std::uint32_t vertices = rn.meshes().mesh(sphere)->lods[0].vertex_count;
        const std::uint64_t window = 64ull * vertices * sizeof(jage::renderer::GpuVertex) * 2;
        std::printf("    one live particle of 4096 slots, a mesh of %u vertices: %llu vertex bytes (the 64-slot window's twice %llu), %zu pixels\n", vertices, static_cast<unsigned long long>(bytes.vertices),
                    static_cast<unsigned long long>(window), apart(img, bare, 8));
        JAGE_CHECK(on_gpu && apart(img, bare, 8) > 50 && bytes.vertices < window);
    }
    // the cost of 4096 meshes on the GPU form
    if (v::gpu_simulates(rn)) {
        const std::uint32_t round = rn.meshes().add_primitive("test/vfx-round", jage::renderer::make_sphere(0.5f, 39, 24));
        constexpr std::uint64_t kCube = 0xc0be, kRound = 0x3e8;
        for (const auto& [id, name, index] : {std::tuple{kCube, "000000000000c0be", 0u}, std::tuple{kRound, "00000000000003e8", round}}) {
            EffectWorld ew(rn, {{one_mesh_effect("gpu", name, 4096, 4096), sc::Vec3{0, 1, 0}}});
            rn.bind_mesh(id, index != 0 ? index : ew.ts.mesh_cube);
            const double ms = pass_ms(*dev, ew, settings, "vfx-expand", 8, 30);
            const std::uint32_t vertices = rn.meshes().mesh(index != 0 ? index : ew.ts.mesh_cube)->lods[0].vertex_count;
            std::printf("    4096 particles of a mesh of %u vertices: vfx-expand %.3f ms, %.1f MB of vertices\n", vertices, ms, static_cast<double>(v::particle_arena_bytes(rn).vertices) / 1e6);
        }
    }
    // 64 particles of a grid of 257 x 257 vertices pass the limit: the output draws nothing and says so once
    const std::uint32_t grid = rn.meshes().add_primitive("test/vfx-grid", jage::renderer::make_plane(1, 256));
    const std::uint32_t grid_vertices = rn.meshes().mesh(grid)->lods[0].vertex_count;
    const auto over = static_cast<std::uint32_t>(v::kGraphMeshVertexLimit / grid_vertices + 1);
    WarningCount warned("exceed the limit of 4194304 vertices");
    std::vector<std::uint8_t> img;
    bool on_gpu = false;
    JAGE_CHECK(render_effect(rn, one_mesh_effect("cpu", "000000000000691d", over, over), 4, settings, img, on_gpu, {0, 1, 0}, kGrid, grid));
    std::printf("    %u particles of %u vertices: %zu pixels, %zu warnings\n", over, grid_vertices, apart(img, bare, 0), warned.count);
    JAGE_CHECK(!on_gpu && apart(img, bare, 0) == 0 && warned.count == 1);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Bug: the CPU form's bounds held a unit cube about each particle, so a mesh reaching further was culled while it was in view.
JAGE_TEST(graph_output, a_mesh_output_beside_the_view_draws_what_reaches_into_it) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the mesh output's bounds");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    const std::vector<std::uint8_t> bare = bare_scene(rn, settings);
    // a plate of 14 m: its particle and its unit-cube box 5 m beyond the view's left edge, its right edge about 1 m inside
    const std::uint32_t plate = rn.meshes().add_primitive("test/vfx-plate", jage::renderer::make_plane(14, 1));
    std::vector<std::uint8_t> img;
    bool on_gpu = false;
    JAGE_CHECK(render_effect(rn, one_mesh_effect("cpu", "000000000000a1a7"), 4, settings, img, on_gpu, {-12, 0.5f, 0}, 0xa1a7, plate));
    const std::size_t drawn = apart(img, bare, 8);
    std::printf("    the plate beside the view changes %zu pixels\n", drawn);
    JAGE_CHECK(!on_gpu && drawn > 100);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Bug: a lit mesh stretched by a scale that is not uniform kept the unstretched mesh's normals and tangents.
JAGE_TEST(graph_output, a_stretched_mesh_output_turns_its_normals_by_the_inverse_stretch) {
    std::unique_ptr<jage::rhi::Device> dev = device();
    if (!dev) return;
    const V3 p{0, 0, -5};
    const Camera cam = look_from({0, 0, 0}, p);
    OneParticle one(R"({"orientation": "advanced"})");
    one.set("position", R"({"value": [0, 0, -5]})");
    one.set("scale", R"({"value": [4, 1, 1]})");
    const v::ExpandRecord rec = one.run(cam);
    v::GraphOutputDraw look = one.look();
    look.mesh_output = true;
    const float h = std::sqrt(0.5f);
    std::vector<jage::renderer::GpuVertex> vx;
    JAGE_CHECK(expand_mesh(*dev, look, cam, {rec}, 0, 1, vx, {h, h, 0}, {h, -h, 0}));
    if (vx.size() != 4) return;
    // the normal by the inverse of (4, 1, 1), the tangent by (4, 1, 1)
    const V3 n{vx[1].nx, vx[1].ny, vx[1].nz}, t{vx[1].tx, vx[1].ty, vx[1].tz};
    const V3 want_n = unit({0.25f, 1, 0}), want_t = unit({4, -1, 0});
    std::printf("    normal (%.3f %.3f %.3f) want (%.3f %.3f %.3f), tangent (%.3f %.3f %.3f) want (%.3f %.3f %.3f)\n", D(n.x), D(n.y), D(n.z), D(want_n.x), D(want_n.y), D(want_n.z), D(t.x), D(t.y), D(t.z),
                D(want_t.x), D(want_t.y), D(want_t.z));
    JAGE_CHECK(len(sub(n, want_n)) < 1e-3f && len(sub(t, want_t)) < 1e-3f);
}

// Bug: a mesh output's copy of the mesh was kept by its store index, so another mesh at that index drew the old vertices.
JAGE_TEST(graph_output, a_mesh_output_copies_a_mesh_again_when_its_store_entry_changes) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the mesh output's mesh copy");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    const std::uint32_t large = rn.meshes().add_primitive("test/vfx-large", jage::renderer::make_cube(1.5f));
    const std::uint32_t swapped = rn.meshes().add_primitive("test/vfx-swapped", jage::renderer::make_cube(0.5f));
    const jage::renderer::GpuLod big = rn.meshes().mesh(large)->lods[0];
    std::vector<std::uint8_t> want, got;
    bool on_gpu = false;
    // the large cube's picture, then the small cube whose store entry takes the large cube's vertices after 6 frames
    JAGE_CHECK(render_effect(rn, one_mesh_effect("cpu", "000000000000ca5e"), 12, settings, want, on_gpu, {0, 1, 0}, 0xca5e, large));
    JAGE_CHECK(render_effect(rn, one_mesh_effect("cpu", "000000000000ca5e"), 12, settings, got, on_gpu, {0, 1, 0}, 0xca5e, swapped, [&](int f) {
        if (f == 6) (void)rn.meshes().set_procedural(swapped, "test/vfx-swapped", big.vertices, big.vertex_count, big.indices, big.index_count, big.vertex_offset, big.index_offset, big.index_type);
    }));
    const std::size_t n = apart(want, got, 4);
    std::printf("    after the swap: %zu pixels beyond four levels from the large cube's picture\n", n);
    JAGE_CHECK(n * 1000 <= want.size() / 4);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// A mesh with an odd number of triangles has an odd number of 16-bit indices: its copy takes whole words, and its last triangle draws.
JAGE_TEST(graph_output, a_mesh_output_draws_a_mesh_with_an_odd_number_of_triangles) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the mesh output's odd index copy");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    jage::assets::MeshPrimitive odd = jage::renderer::make_cube(1.5f), even;
    std::rotate(odd.indices.begin(), odd.indices.begin() + 18, odd.indices.end());  // the last triangle is the top face's
    odd.indices.insert(odd.indices.begin(), {0, 0, 0});
    even = odd;
    even.indices.insert(even.indices.begin(), {0, 0, 0});
    const std::uint32_t odd_mesh = rn.meshes().add_primitive("test/vfx-odd", odd), even_mesh = rn.meshes().add_primitive("test/vfx-even", even);
    const jage::renderer::GpuLod& lod = rn.meshes().mesh(odd_mesh)->lods[0];
    JAGE_CHECK(lod.index_type == jage::rhi::IndexType::UInt16 && lod.index_count % 2 == 1);
    JAGE_CHECK(lod.index_bytes() == lod.index_count * 2u + 2u && rn.meshes().mesh(even_mesh)->lods[0].index_count % 2 == 0);
    for (const char* path : {"cpu", "gpu"}) {
        std::vector<std::uint8_t> want, got;
        bool on_gpu = false;
        JAGE_CHECK(render_effect(rn, one_mesh_effect(path, "000000000000e7e2"), 4, settings, want, on_gpu, {0, 1, 0}, 0xe7e2, even_mesh));
        JAGE_CHECK(render_effect(rn, one_mesh_effect(path, "000000000000e7e2"), 4, settings, got, on_gpu, {0, 1, 0}, 0xe7e2, odd_mesh));
        const std::size_t n = apart(want, got, 0);
        std::printf("    %s: %zu pixels apart between %u and %u indices\n", path, n, lod.index_count, rn.meshes().mesh(even_mesh)->lods[0].index_count);
        JAGE_CHECK(n == 0 && dev->gpu_errors() == 0);
    }
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Acceptance (per entity): two entities of one effect in one world, one with an override, draw both colours in one picture.
JAGE_TEST(graph_output, two_entities_of_one_shader_graph_effect_draw_their_own_colours) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "two copies of one shader graph output");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const jage::test::TempDir dir("vfx-graph-two-copies");
    JAGE_CHECK(bind_tint_material(rn, dir));
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    const std::vector<std::uint8_t> bare = bare_scene(rn, settings);
    std::vector<std::uint8_t> img;
    {
        EffectWorld ew(rn, {{tint_effect("cpu"), {-1.6f, 0, 0}}, {tint_effect("cpu"), {1.6f, 0, 0}}});
        const double value[4] = {0.1, 0.4, 1, 1};
        JAGE_CHECK(v::set_graph_property(ew.w, ew.effects[1], "Tint", value));
        for (int f = 0; f < 12; ++f) JAGE_CHECK(ew.frame(settings, img));
    }
    const double left_red = mean_changed_half(img, bare, 0, settings.width, true), left_blue = mean_changed_half(img, bare, 2, settings.width, true);
    const double right_red = mean_changed_half(img, bare, 0, settings.width, false), right_blue = mean_changed_half(img, bare, 2, settings.width, false);
    std::printf("    mean change red / blue: the default %.1f / %.1f, the override %.1f / %.1f\n", left_red, left_blue, right_red, right_blue);
    JAGE_CHECK(left_red > 2 * left_blue && right_blue > right_red && left_red > 10 && right_blue > 10);
    // the cost of 20 new copies: the frame that makes and records them against the frames after it
    {
        std::vector<std::pair<g::Graph, sc::Vec3>> twenty;
        for (int k = 0; k < 20; ++k) twenty.emplace_back(tint_effect("cpu"), sc::Vec3{static_cast<float>(k % 5) - 2.0f, 0, -static_cast<float>(k / 5)});
        EffectWorld ew(rn, twenty);
        const auto ms = [&] { const auto t0 = std::chrono::steady_clock::now(); JAGE_CHECK(ew.frame(settings, img)); dev->wait_idle(); return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); };
        const double first = ms();
        double later = 0;
        for (int f = 0; f < 8; ++f) later += ms() / 8;
        std::printf("    20 new copies: the first frame %.2f ms, the frames after it %.2f ms\n", first, later);
    }
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Bug: a copy unused for 8 frames out of view was destroyed with its store record left behind, and its successor drew a frame with the
// named material's own values; the copy now lives while its effect plays, and is made before the first frame that draws it.
JAGE_TEST(graph_output, a_shader_graph_copy_outlives_frames_out_of_view_with_its_one_record) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the shader graph copy's lifetime");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const jage::test::TempDir dir("vfx-graph-copy-life");
    JAGE_CHECK(bind_tint_material(rn, dir));
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    const std::vector<std::uint8_t> bare = bare_scene(rn, settings);
    std::vector<std::uint8_t> plain, first, back;
    bool on_gpu = false;
    JAGE_CHECK(render_effect(rn, kind_effect("cpu", R"({"blend": "additive", "material": "0000000000007147"})", false), 12, settings, plain, on_gpu));
    std::size_t records = 0;
    {
        EffectWorld ew(rn, {{tint_effect("cpu"), {0, 0, 0}}});
        JAGE_CHECK(ew.frame(settings, first));
        records = rn.materials().live_count();
        for (int f = 0; f < 6; ++f) JAGE_CHECK(ew.frame(settings, first));
        auto& camera = ew.w.get<jage::scene::Transform>(ew.ts.camera)->position;
        const sc::Vec3 home = camera;
        camera = {0, 2.2f, -40};
        for (int f = 0; f < 12; ++f) JAGE_CHECK(ew.frame(settings, back));
        JAGE_CHECK(apart(back, bare, 8) > 0);
        ew.w.get<jage::scene::Transform>(ew.ts.camera)->position = home;
        JAGE_CHECK(ew.frame(settings, back));
    }
    const double plain_blue = mean_changed(plain, bare, 2), first_blue = mean_changed(first, bare, 2), back_blue = mean_changed(back, bare, 2);
    std::printf("    store records %zu before, %zu after; mean blue change: white tint %.1f, tinted %.1f, the first frame back %.1f\n", records, rn.materials().live_count(), plain_blue, first_blue, back_blue);
    JAGE_CHECK(rn.materials().live_count() == records && first_blue < plain_blue * 0.5 && back_blue < plain_blue * 0.5 && apart(first, back, 8) * 100 <= first.size() / 4);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Bug: a copy kept the graph and the property list of its first frame, so a new binding of its material (a graph saved again) never
// reached it, and a property added to the graph after its warning stayed unset.
JAGE_TEST(graph_output, a_shader_graph_copy_follows_a_new_binding_of_its_material) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the shader graph copy's rebinding");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const jage::test::TempDir dir("vfx-graph-copy-rebind");
    // the graph without _Tint first: its copy warns once and draws white
    std::string tone = kTintGraph;
    tone.replace(tone.find("\"_Tint\""), 7, "\"_Tone\"");
    JAGE_CHECK(bind_graph_material(rn, dir, "vfx_tone", tone));
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    const std::vector<std::uint8_t> bare = bare_scene(rn, settings);
    std::vector<std::uint8_t> white, tinted;
    WarningCount warned("has no shader graph property _Tint");
    {
        EffectWorld ew(rn, {{tint_effect("cpu"), {0, 0, 0}}});
        for (int f = 0; f < 6; ++f) JAGE_CHECK(ew.frame(settings, white));
        JAGE_CHECK(bind_tint_material(rn, dir));
        for (int f = 0; f < 6; ++f) JAGE_CHECK(ew.frame(settings, tinted));
    }
    const double white_blue = mean_changed(white, bare, 2), tinted_blue = mean_changed(tinted, bare, 2);
    std::printf("    mean blue change: before the new binding %.1f, after %.1f; %zu warnings\n", white_blue, tinted_blue, warned.count);
    JAGE_CHECK(warned.count == 1 && tinted_blue < white_blue * 0.5 && apart(white, tinted, 8) > 300);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Bug: a texture value whose texture was not bound at the copy's first write was never written again, and a texture value of none
// erased the texture the material itself names.
JAGE_TEST(graph_output, a_shader_graph_texture_value_reaches_its_copy_when_the_texture_binds) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "the shader graph texture value");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const jage::test::TempDir dir("vfx-graph-texture-value");
    JAGE_CHECK(bind_graph_material(rn, dir, "vfx_mask", kMaskGraph, 0x7148));
    jage::assets::Image blue;
    blue.width = blue.height = 4;
    blue.pixels.resize(4 * 4 * 4);
    for (std::size_t i = 0; i < blue.pixels.size(); i += 4) { blue.pixels[i] = 0; blue.pixels[i + 1] = 0; blue.pixels[i + 2] = 255; blue.pixels[i + 3] = 255; }
    (void)rn.textures().add_image("test/vfx-blue", blue);
    g::Graph graph = kind_effect("cpu", R"({"blend": "additive", "material": "0000000000007148"})", false);
    std::string out, prop, get, block;
    for (const g::Node& n : graph.nodes) if (n.kind == "OutputQuad") out = n.id;
    JAGE_CHECK(g::add_property(graph, "texture2d", "Mask", prop, error));
    JAGE_CHECK(g::set_property(graph, prop, "value", json(R"({"asset": "0000000000007e58"})"), error));
    JAGE_CHECK(g::add_node(graph, "Property", 0, 0, json("{\"property\": \"" + prop + "\"}"), get, error));
    JAGE_CHECK(g::add_block(graph, out, "ShaderGraphProperty", -1, json(R"({"reference": "_Mask", "type": "texture2d"})"), block, error));
    JAGE_CHECK(g::connect(graph, g::PortRef{get, "value"}, g::PortRef{block, "value"}, error));
    const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    const std::vector<std::uint8_t> bare = bare_scene(rn, settings);
    std::vector<std::uint8_t> unbound, bound;
    {
        EffectWorld ew(rn, {{graph, {0, 0, 0}}});
        for (int f = 0; f < 4; ++f) JAGE_CHECK(ew.frame(settings, unbound));
        rn.bind_asset_texture(0x7e58, "test/vfx-blue");
        for (int f = 0; f < 4; ++f) JAGE_CHECK(ew.frame(settings, bound));
    }
    const double unbound_red = mean_changed(unbound, bare, 0), bound_red = mean_changed(bound, bare, 0), bound_blue = mean_changed(bound, bare, 2);
    std::printf("    mean red change: the mask unbound %.1f, bound %.1f (blue %.1f)\n", unbound_red, bound_red, bound_blue);
    JAGE_CHECK(unbound_red > 10 && bound_red < unbound_red * 0.25);
    v::detach_renderer(rn);
    jage::jobs::stop();
}
