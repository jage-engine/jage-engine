// The CLI twin of the CSG tools (`jage csg`, MCP `cli.csg`) and the test-scene probe.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/csg.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/components.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::csg {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string hex(std::uint64_t h) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h)); return b; }
Value vec(const Vec3d& v) { return Value(Array{Value(v.x), Value(v.y), Value(v.z)}); }

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback = {}) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}

// The summary every csg command prints: volume, area, bounds, counts, the submeshes and the mesh hash.
Value summary(const Solid& s, float smoothing, std::string& error) {
    Mesh m;
    if (!s.to_mesh(m, error, smoothing)) return Value();
    const Bounds b = s.bounds();
    Object o;
    o.emplace_back("volume", Value(s.volume()));
    o.emplace_back("area", Value(s.surface_area()));
    o.emplace_back("min", vec(b.min));
    o.emplace_back("max", vec(b.max));
    o.emplace_back("genus", Value(static_cast<std::int64_t>(s.genus())));
    o.emplace_back("triangles", Value(static_cast<std::int64_t>(m.triangle_count())));
    o.emplace_back("vertices", Value(static_cast<std::int64_t>(m.positions.size())));
    Array subs;
    for (std::size_t i = 0; i < m.submeshes.size(); ++i) subs.emplace_back(Value(Object{{"material", Value(static_cast<std::int64_t>(m.materials[i]))}, {"triangles", Value(static_cast<std::int64_t>(m.submeshes[i].size() / 3))}}));
    o.emplace_back("submeshes", Value(std::move(subs)));
    o.emplace_back("hash", Value(hex(m.hash())));
    return Value(std::move(o));
}

bool read_tree(std::string_view arg, Value& tree, std::string& error) {
    std::string text(arg);
    if (!arg.starts_with("{")) { if (!platform::read_text(std::string(arg), text)) { error = "cannot read " + std::string(arg); return false; } }
    core::json::ParseError pe;
    if (!core::json::parse(text, tree, pe)) { error = "not JSON: " + pe.message; return false; }
    return true;
}

// The bench: `carves` spheres subtracted one after another from a wall, as a game carves; time per carve in microseconds.
struct BenchReport { std::vector<double> us; std::size_t triangles = 0; double volume = 0; };
BenchReport bench(int carves, int segments) {
    BenchReport r;
    Solid wall = Solid::box({8, 4, 0.5});
    CutFaces cut;
    cut.material = 1;
    for (int i = 0; i < carves; ++i) {
        const double x = -3.5 + 7.0 * ((i * 37) % 100) / 100.0, y = -1.5 + 3.0 * ((i * 61) % 100) / 100.0;
        const Solid tool = Solid::sphere(0.3, segments).transformed(Mat4d::translation({x, y, 0.25}));
        const std::int64_t t0 = platform::monotonic_ns();
        wall = carve(wall, tool, Op::Subtract, cut, Mat4d::identity());
        Mesh m;
        std::string error;
        (void)wall.to_mesh(m, error);
        r.us.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1000.0);
        r.triangles = m.triangle_count();
    }
    r.volume = wall.volume();
    return r;
}

// The same carves through a CsgBody: queued, run as a job, mesh, collider, mass and events written (the game's whole path).
BenchReport bench_body(int carves, int segments) {
    BenchReport r;
    link_csg_components();
    if (!jobs::started()) jobs::start();
    ecs::World w;
    const ecs::Entity b = w.create<scene::Transform, CsgBody>();
    CsgBody& body = *w.get<CsgBody>(b);
    body.source.kind = CsgShapeKind::Box;
    body.source.size = {8, 4, 0.5f};
    body.density = 2400;
    update(w, true);
    CsgShape tool;
    tool.size = {0.6f, 0.6f, 0.6f};
    tool.segments = static_cast<std::uint32_t>(segments);
    for (int i = 0; i < carves; ++i) {
        const double x = -3.5 + 7.0 * ((i * 37) % 100) / 100.0, y = -1.5 + 3.0 * ((i * 61) % 100) / 100.0;
        const std::int64_t t0 = platform::monotonic_ns();
        (void)carve(w, b, CsgOp::Subtract, tool, Mat4d::translation({x, y, 0.25}));
        update(w, true);
        r.us.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1000.0);
    }
    const Mesh* m = body_mesh(w, b);
    r.triangles = m != nullptr ? m->triangle_count() : 0;
    r.volume = static_cast<double>(w.get<CsgBody>(b)->volume);
    release(w);
    return r;
}

void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }

int cmd_csg(std::span<const std::string_view> args) {
    if (args.empty()) { std::printf("usage: jage csg eval <tree.json|{json}> [--smoothing deg] | check <model> | bench [--carves n] [--segments n] [--body]\n"); return 2; }
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    std::string error;
    if (sub == "eval") {
        if (rest.empty()) { std::printf("usage: jage csg eval <tree.json|{json}> [--smoothing deg]\n"); return 2; }
        Value tree;
        Solid s;
        if (!read_tree(rest[0], tree, error) || !solid_from_json(tree, s, error)) { std::printf("%s\n", error.c_str()); return 1; }
        const float smoothing = static_cast<float>(std::strtod(option(rest, "--smoothing", "-1").c_str(), nullptr));
        const Value out = summary(s, smoothing, error);
        if (out.is_null()) { std::printf("%s\n", error.c_str()); return 1; }
        print(out);
        return 0;
    }
    if (sub == "check") {
        if (rest.empty()) { std::printf("usage: jage csg check <model.gltf|glb|fbx|obj>\n"); return 2; }
        Value tree(Object{{"mesh", Value(std::string(rest[0]))}});
        Solid s;
        if (!solid_from_json(tree, s, error)) { print(Value(Object{{"closed", Value(false)}, {"reason", Value(error)}})); return 1; }
        Value out = summary(s, -1, error);
        out.as_object().insert(out.as_object().begin(), {"closed", Value(true)});
        print(out);
        return 0;
    }
    if (sub == "bench") {
        const int carves = std::max(1, std::atoi(option(rest, "--carves", "100").c_str()));
        const int segments = std::max(3, std::atoi(option(rest, "--segments", "24").c_str()));
        const bool body = std::find(rest.begin(), rest.end(), std::string_view("--body")) != rest.end();
        BenchReport r = body ? bench_body(carves, segments) : bench(carves, segments);
        std::vector<double> sorted = r.us;
        std::sort(sorted.begin(), sorted.end());
        double total = 0;
        for (const double u : r.us) total += u;
        print(Value(Object{{"path", Value(body ? "CsgBody" : "carve")}, {"carves", Value(static_cast<std::int64_t>(carves))}, {"segments", Value(static_cast<std::int64_t>(segments))}, {"mean_us", Value(total / static_cast<double>(carves))},
                           {"median_us", Value(sorted[sorted.size() / 2])}, {"p95_us", Value(sorted[std::min(sorted.size() - 1, sorted.size() * 95 / 100)])}, {"max_us", Value(sorted.back())},
                           {"last_us", Value(r.us.back())}, {"triangles", Value(static_cast<std::int64_t>(r.triangles))}, {"volume", Value(r.volume)}}));
        return 0;
    }
    std::printf("unknown csg command %.*s\n", static_cast<int>(sub.size()), sub.data());
    return 2;
}

// the probe: a box minus a sphere has the expected volume, two runs give the same bytes, an open mesh is refused by name
bool probe_booleans() {
    const Solid s = boolean(Solid::box({2, 2, 2}), Solid::sphere(1, 32).transformed(Mat4d::translation({1, 1, 1})), Op::Subtract);
    const double sphere_eighth = Solid::sphere(1, 32).volume() / 8;
    if (std::fabs(s.volume() - (8 - sphere_eighth)) > 1e-6) { core::emit(core::Severity::Error, "csg", "box minus sphere has the wrong volume"); return false; }
    Mesh a, b;
    std::string error;
    if (!s.to_mesh(a, error) || !boolean(Solid::box({2, 2, 2}), Solid::sphere(1, 32).transformed(Mat4d::translation({1, 1, 1})), Op::Subtract).to_mesh(b, error) || a.hash() != b.hash()) {
        core::emit(core::Severity::Error, "csg", "the boolean is not deterministic");
        return false;
    }
    Mesh open;
    open.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    open.submeshes = {{0, 1, 2}};
    Solid o;
    if (Solid::from_mesh(open, o, error) || !error.starts_with("open edges")) { core::emit(core::Severity::Error, "csg", "an open mesh was not refused by name"); return false; }
    return true;
}

}  // namespace
}  // namespace jage::csg

JAGE_COMMAND("csg", "csg", "constructive solid geometry: evaluate a JSON tree of primitives and booleans, check a model for closed solids, bench carving",
             "eval <tree.json|{json}> [--smoothing deg] | check <model.gltf|glb|fbx|obj> | bench [--carves n] [--segments n] [--body]", &jage::csg::cmd_csg, None,
             {.values = "smoothing carves segments", .flags = "body", .first = 1});
JAGE_TEST_SCENE_PROBE("booleans", "csg", &jage::csg::probe_booleans);
