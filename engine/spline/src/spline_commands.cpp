// The spline reference curves, the benchmark, the CLI twin (`jage spline`, MCP `cli.spline`) and the test-scene probes (manual 36).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "detail.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::spline {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;
using namespace detail;

std::string hex(std::uint64_t h) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h)); return b; }
Value vec(Vec3d v) { return Value(Array{Value(v.x), Value(v.y), Value(v.z)}); }
Value num(double v) { return Value(v); }
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool has_flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args) if (a == name) return true;
    return false;
}
double number(std::span<const std::string_view> args, std::string_view name, double fallback) {
    const std::string v = option(args, name, "");
    return v.empty() ? fallback : std::strtod(v.c_str(), nullptr);
}

// "x,y,z;x,y,z;..." or one of the reference curves
bool parse_points(std::string_view text, std::vector<Vec3d>& out, bool& closed, std::string& error) {
    out.clear();
    if (text == "reference:s" || text == "reference:loop") {
        const Curve c = text == "reference:s" ? reference_s_curve() : reference_loop();
        out.assign(c.points().begin(), c.points().end());
        closed = c.closed();
        return true;
    }
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find(';', start);
        if (end == std::string_view::npos) end = text.size();
        const std::string item(text.substr(start, end - start));
        if (!item.empty()) {
            double v[3] = {0, 0, 0};
            const char* p = item.c_str();
            for (int i = 0; i < 3; ++i) {
                char* stop = nullptr;
                v[i] = std::strtod(p, &stop);
                if (stop == p) { error = "points: expected x,y,z in '" + item + "'"; return false; }
                p = stop;
                if (i < 2) { if (*p != ',') { error = "points: expected x,y,z in '" + item + "'"; return false; } ++p; }
            }
            out.push_back({v[0], v[1], v[2]});
        }
        start = end + 1;
    }
    if (out.empty()) { error = "points: pass --points x,y,z;x,y,z;..."; return false; }
    return true;
}

bool parse_profile(std::string_view text, std::vector<Vec2>& out, std::string& error) {
    out.clear();
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find(';', start);
        if (end == std::string_view::npos) end = text.size();
        const std::string item(text.substr(start, end - start));
        if (!item.empty()) {
            char* stop = nullptr;
            const double x = std::strtod(item.c_str(), &stop);
            if (stop == item.c_str() || *stop != ',') { error = "profile: expected x,y in '" + item + "'"; return false; }
            const double y = std::strtod(stop + 1, nullptr);
            out.push_back({static_cast<float>(x), static_cast<float>(y)});
        }
        start = end + 1;
    }
    return !out.empty();
}

bool parse_widths(std::string_view text, std::vector<double>& out, std::string& error) {
    out.clear();
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find(';', start);
        if (end == std::string_view::npos) end = text.size();
        const std::string item(text.substr(start, end - start));
        if (!item.empty()) {
            char* stop = nullptr;
            const double w = std::strtod(item.c_str(), &stop);
            if (stop == item.c_str() || *stop != '\0') { error = "widths: expected metres in '" + item + "'"; return false; }
            out.push_back(w);
        }
        start = end + 1;
    }
    return true;
}

Value frame_value(const Frame& f) {
    return Value(Object{{"distance", num(f.distance)}, {"position", vec(f.position)}, {"tangent", vec(f.tangent)}, {"normal", vec(f.normal)}, {"binormal", vec(f.binormal)}});
}
Value validations_value(const std::vector<Validation>& v) {
    Array a;
    for (const Validation& x : v) a.emplace_back(Value(Object{{"code", Value(x.code)}, {"message", Value(x.message)}}));
    return Value(std::move(a));
}

double max_abs(const std::vector<double>& v) {
    double m = 0;
    for (const double x : v) m = std::max(m, std::fabs(x));
    return m;
}

}  // namespace

Curve reference_s_curve() {
    const Vec3d p[] = {{0, 0, 0}, {10, 0, 8}, {20, 0, -8}, {30, 0, 0}, {40, 0, 8}, {50, 0, -8}, {60, 0, 0}};
    return Curve::build(p, false, 0.5, 32);
}

Curve reference_loop() {
    const Vec3d p[] = {{20, 0, 0}, {10, 4, 17}, {-10, -4, 17}, {-20, 0, 0}, {-10, 4, -17}, {10, -4, -17}};
    return Curve::build(p, true, 0.5, 32);
}

BenchReport run_bench(std::uint32_t repeats) {
    BenchReport r;
    repeats = std::max<std::uint32_t>(1, repeats);
    // a 1000 m line: 25 points on a gentle S
    std::vector<Vec3d> points;
    for (int i = 0; i <= 24; ++i) points.push_back({static_cast<double>(i) * 40.0, 0.5 * static_cast<double>(i % 3), 12.0 * core::detmath::sin(static_cast<double>(i) * 0.9)});
    auto timed = [&](auto&& fn) {
        const std::int64_t t0 = platform::monotonic_ns();
        for (std::uint32_t i = 0; i < repeats; ++i) fn();
        return static_cast<double>(platform::monotonic_ns() - t0) / 1000.0 / repeats;
    };
    Curve curve;
    r.curve_us = timed([&] { curve = Curve::build(points, false, 0.5, 32); });
    r.length = curve.length();
    std::vector<Frame> frames;
    r.frames_us = timed([&] { frames = build_frames(curve, 1.0); });
    r.frames = static_cast<std::uint32_t>(frames.size());
    r.frames_hash = frames_hash(frames);
    SweepParams sp;
    (void)profile_preset("road", sp.profile, sp.closed);
    SweepMesh mesh;
    r.sweep_us = timed([&] { mesh = sweep_mesh(curve, sp); });
    r.sweep_vertices = static_cast<std::uint32_t>(mesh.positions.size());
    r.sweep_triangles = static_cast<std::uint32_t>(mesh.indices.size() / 3);
    r.sweep_hash = mesh.hash();
    // an edit of one control point away from the ends: the dirty window of the rings it can change
    std::vector<Vec3d> edited = points;
    edited[12].z = -edited[12].z;
    const Curve moved = Curve::build(edited, false, 0.5, 32);
    const auto [from, to] = point_window(moved, 12);
    r.rings = mesh.ring_count;
    r.rebuild_us = timed([&] { r.rebuild_full = rebuild_sweep_range(mesh, moved, sp, from, to).full_rebuild; });
    // the same edit on straight chords keeps both chord lengths, so the rings past it stay: only the window is rebuilt
    std::vector<Vec3d> chords;
    for (int i = 0; i <= 24; ++i) chords.push_back({static_cast<double>(i) * 40.0, 0.0, (i % 2) != 0 ? 12.0 : 0.0});
    const Curve straight = Curve::build(chords, false, 0.0, 32);
    const SweepMesh straight_mesh = sweep_mesh(straight, sp);
    chords[11].z = -chords[11].z;
    const Curve mirrored = Curve::build(chords, false, 0.0, 32);
    const auto [pfrom, pto] = point_window(mirrored, 11);
    r.partial_us = timed([&] { r.partial_rings = rebuild_sweep_range(straight_mesh, mirrored, sp, pfrom, pto).rings_rebuilt; });
    ArrayParams ap;
    ap.interval = 5;
    ap.has_module = true;
    std::vector<Placement> placements;
    r.array_us = timed([&] { placements = array_placements(curve, ap); });
    r.placements = static_cast<std::uint32_t>(placements.size());
    // a 2 km square of 4 m samples, a road bed 8 m wide with a 12 m shoulder along the line
    HeightGrid grid;
    grid.width = grid.depth = 513;
    grid.spacing = 4;
    grid.origin_x = -500;
    grid.origin_z = -1000;
    grid.height_scale = 100;
    grid.u16.assign(grid.size(), 0);
    for (std::size_t i = 0; i < grid.size(); ++i) grid.u16[i] = static_cast<std::uint16_t>(2000 + (core::xxh64(&i, sizeof i) & 0x3FF));
    SplineCorridor corridor;
    const std::vector<CorridorSample> centre = corridor_centreline(curve, corridor);
    CorridorEdit edit;
    r.corridor_us = timed([&] { edit = apply_corridor(std::span<const HeightGrid>(&grid, 1), centre, corridor); });
    r.corridor_hash = core::xxh64(edit.grids[0].u16.data(), edit.grids[0].u16.size() * sizeof(std::uint16_t));
    return r;
}

namespace {

int cmd_spline(std::span<const std::string_view> args) {
    if (args.empty()) {
        std::fputs(core::usage_text(*core::find_command("spline")).c_str(), stdout);
        return 2;
    }
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "info") {
        const Curve s = reference_s_curve();
        print(Value(Object{{"components", Value(Array{Value("Spline"), Value("SplineSweep"), Value("SplineArray"), Value("SplineCorridor"), Value("SplineFollower"), Value("GroundPatch")})},
                           {"presets", Value(Array{Value("road"), Value("river"), Value("pipe"), Value("rail")})},
                           {"tension", Value("0.5 is Catmull-Rom, 0 straight chords")}, {"max_sweep_rings", whole(kMaxSweepRings)},
                           {"reference_s_length", num(s.length())}, {"frames_hash", Value(hex(frames_hash(build_frames(s, 0.5))))}}));
        return 0;
    }
    if (sub == "bench") {
        const BenchReport r = run_bench(static_cast<std::uint32_t>(std::max(1.0, number(rest, "--repeats", 20))));
        print(Value(Object{{"length_m", num(r.length)}, {"frames", whole(r.frames)}, {"curve_us", num(r.curve_us)}, {"frames_us", num(r.frames_us)}, {"sweep_vertices", whole(r.sweep_vertices)},
                           {"sweep_triangles", whole(r.sweep_triangles)}, {"sweep_us", num(r.sweep_us)}, {"rebuild_us", num(r.rebuild_us)}, {"rebuild_full", Value(r.rebuild_full)}, {"rings", whole(r.rings)}, {"partial_us", num(r.partial_us)}, {"partial_rings", whole(r.partial_rings)}, {"placements", whole(r.placements)}, {"array_us", num(r.array_us)},
                           {"corridor_us", num(r.corridor_us)}, {"frames_hash", Value(hex(r.frames_hash))}, {"sweep_hash", Value(hex(r.sweep_hash))}, {"corridor_hash", Value(hex(r.corridor_hash))}}));
        return 0;
    }
    std::vector<Vec3d> points;
    bool closed = has_flag(rest, "--closed");
    std::string error;
    if (sub == "frames" || sub == "sweep" || sub == "corridor") {
        bool from_reference = false;
        const std::string text = option(rest, "--points", "");
        if (text.rfind("reference:", 0) == 0) from_reference = true;
        if (!parse_points(text, points, closed, error)) { std::printf("%s\n", error.c_str()); return 2; }
        if (!from_reference) closed = has_flag(rest, "--closed");
    }
    const double tension = number(rest, "--tension", 0.5);
    if (sub == "frames") {
        const Curve curve = Curve::build(points, closed, tension, static_cast<std::uint32_t>(number(rest, "--samples", 32)));
        const double step = number(rest, "--step", 1);
        const std::vector<Frame> frames = build_frames(curve, step);
        Object o{{"length", num(curve.length())}, {"closed", Value(curve.closed())}, {"frames", whole(frames.size())}, {"max_twist", num(max_abs(frame_twists(frames)))}, {"hash", Value(hex(frames_hash(frames)))}};
        if (curve.closed() && frames.size() > 1) {
            const Frame &a = frames.front(), &b = frames.back();
            o.push_back({"seam_angle", num(std::fabs(core::detmath::atan2(dot(cross(b.normal, a.normal), b.tangent), dot(b.normal, a.normal))))});
        }
        if (!frames.empty()) { o.push_back({"first", frame_value(frames.front())}); o.push_back({"last", frame_value(frames.back())}); }
        if (has_flag(rest, "--full")) { Array all; for (const Frame& f : frames) all.emplace_back(frame_value(f)); o.push_back({"list", Value(std::move(all))}); }
        print(Value(std::move(o)));
        return 0;
    }
    if (sub == "sweep") {
        const Curve curve = Curve::build(points, closed, tension, 32);
        SweepParams sp;
        const std::string preset = option(rest, "--preset", "");
        if (!preset.empty()) {
            if (!profile_preset(preset, sp.profile, sp.closed)) { std::printf("unknown preset %s: road, river, pipe or rail\n", preset.c_str()); return 2; }
        } else if (const std::string pr = option(rest, "--profile", ""); !pr.empty()) {
            if (!parse_profile(pr, sp.profile, error)) { std::printf("%s\n", error.c_str()); return 2; }
            sp.closed = has_flag(rest, "--profile-closed");
        }
        sp.step = number(rest, "--step", 1);
        sp.u_scale = number(rest, "--u-scale", 1);
        sp.v_scale = number(rest, "--v-scale", 1);
        sp.start = number(rest, "--from", 0);
        sp.end = number(rest, "--to", 0);
        sp.caps = has_flag(rest, "--caps");
        if (!parse_widths(option(rest, "--widths", ""), sp.widths, error)) { std::printf("%s\n", error.c_str()); return 2; }
        if (!parse_widths(option(rest, "--rolls", ""), sp.rolls, error)) { std::printf("%s\n", error.c_str()); return 2; }
        const std::vector<Validation> issues = validate_sweep(curve, sp);
        const SweepMesh mesh = sweep_mesh(curve, sp);
        Object o{{"length", num(curve.length())}, {"rings", whole(mesh.ring_count)}, {"ring_stride", whole(mesh.ring_stride)}, {"vertices", whole(mesh.positions.size())}, {"triangles", whole(mesh.indices.size() / 3)},
                 {"hash", Value(hex(mesh.hash()))}, {"validations", validations_value(issues)}};
        const std::string out = option(rest, "--out", "");
        if (!out.empty()) {
            Array p, n, uv, idx;
            for (const Vec3& v : mesh.positions) { p.emplace_back(Value(static_cast<double>(v.x))); p.emplace_back(Value(static_cast<double>(v.y))); p.emplace_back(Value(static_cast<double>(v.z))); }
            for (const Vec3& v : mesh.normals) { n.emplace_back(Value(static_cast<double>(v.x))); n.emplace_back(Value(static_cast<double>(v.y))); n.emplace_back(Value(static_cast<double>(v.z))); }
            for (const Vec2& v : mesh.uvs) { uv.emplace_back(Value(static_cast<double>(v.x))); uv.emplace_back(Value(static_cast<double>(v.y))); }
            for (const std::uint32_t i : mesh.indices) idx.emplace_back(Value(static_cast<std::int64_t>(i)));
            const Value doc(Object{{"positions", Value(std::move(p))}, {"normals", Value(std::move(n))}, {"uvs", Value(std::move(uv))}, {"indices", Value(std::move(idx))}, {"ring_stride", whole(mesh.ring_stride)}, {"ring_count", whole(mesh.ring_count)}});
            if (!platform::write_text(out, core::json::write(doc))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
            o.push_back({"out", Value(out)});
        }
        print(Value(std::move(o)));
        return issues.empty() ? 0 : 1;
    }
    if (sub == "corridor") {
        const Curve curve = Curve::build(points, closed, tension, 32);
        HeightGrid grid;
        if (!read_height_png(option(rest, "--heightmap", ""), grid, error)) { std::printf("%s\n", error.c_str()); return 1; }
        const std::string origin = option(rest, "--origin", "0,0");
        grid.origin_x = std::strtod(origin.c_str(), nullptr);
        const std::size_t comma = origin.find(',');
        grid.origin_z = comma == std::string::npos ? 0 : std::strtod(origin.c_str() + comma + 1, nullptr);
        grid.spacing = number(rest, "--spacing", 1);
        grid.height_scale = number(rest, "--height-scale", 256);
        grid.height_offset = number(rest, "--height-offset", 0);
        SplineCorridor c;
        c.width = static_cast<float>(number(rest, "--width", static_cast<double>(c.width)));
        c.shoulder = static_cast<float>(number(rest, "--shoulder", static_cast<double>(c.shoulder)));
        c.depth = static_cast<float>(number(rest, "--depth", static_cast<double>(c.depth)));
        c.side_slope = static_cast<float>(number(rest, "--side-slope", static_cast<double>(c.side_slope)));
        c.step = static_cast<float>(number(rest, "--step", static_cast<double>(c.step)));
        const std::string mode = option(rest, "--mode", "flatten"), shape = option(rest, "--shape", "smooth");
        c.mode = mode == "carve" ? CorridorMode::Carve : mode == "raise" ? CorridorMode::Raise : CorridorMode::Flatten;
        c.shape = shape == "linear" ? CorridorShape::Linear : shape == "sharp" ? CorridorShape::Sharp : CorridorShape::Smooth;
        const std::pair<const char*, schema::Buffer<float, kInlinePoints>*> lists[] = {{"--widths", &c.widths}, {"--depths", &c.depths}, {"--shoulders", &c.shoulders}, {"--side-slopes", &c.side_slopes}, {"--bowls", &c.bowls}, {"--leans", &c.leans}, {"--drops", &c.drops}};
        for (const auto& [name, list] : lists) {
            std::vector<double> values;
            if (!parse_widths(option(rest, name, ""), values, error)) { std::printf("%s\n", error.c_str()); return 2; }
            for (const double v : values) list->push_back(static_cast<float>(v));
        }
        const std::vector<CorridorSample> centre = corridor_centreline(curve, c);
        std::vector<Validation> issues = validate_corridor(centre, std::span<const HeightGrid>(&grid, 1), c);
        for (Validation& v : validate_corridor_points(points.size(), c, nullptr)) issues.push_back(std::move(v));
        if (!issues.empty()) { print(Value(Object{{"validations", validations_value(issues)}})); return 1; }
        const CorridorEdit first = apply_corridor(std::span<const HeightGrid>(&grid, 1), centre, c);
        const CorridorEdit second = apply_corridor(first.grids, centre, c);
        const std::string out = option(rest, "--out", "");
        if (out.empty()) { std::printf("corridor: pass --out out.png\n"); return 2; }
        if (!write_height_png(out, first.grids[0], error)) { std::printf("%s\n", error.c_str()); return 1; }
        const GridRect& r = first.dirty[0];
        print(Value(Object{{"changed", whole(first.changed)}, {"dirty", Value(Array{whole(static_cast<std::uint64_t>(std::max(0, r.x0))), whole(static_cast<std::uint64_t>(std::max(0, r.z0))), whole(static_cast<std::uint64_t>(std::max(0, r.x1))), whole(static_cast<std::uint64_t>(std::max(0, r.z1)))})},
                           {"fixed_point", Value(second.grids[0] == first.grids[0])}, {"out", Value(out)}}));
        return 0;
    }
    std::printf("unknown spline command %.*s\n", static_cast<int>(sub.size()), sub.data());
    return 2;
}

// spline/frames: an S-curve is framed without a flip and a non-planar loop's seam meets, in two identical runs
bool probe_frames() {
    const Curve s = reference_s_curve();
    const std::vector<Frame> a = build_frames(s, 0.5), b = build_frames(s, 0.5);
    if (frames_hash(a) != frames_hash(b)) { core::emit(core::Severity::Error, "spline", "two runs of the S-curve frames differ"); return false; }
    if (max_abs(frame_twists(a)) > 1e-6) { core::emit(core::Severity::Error, "spline", "the S-curve frames twist"); return false; }
    for (std::size_t i = 1; i < a.size(); ++i)
        if (dot(a[i - 1].normal, a[i].normal) < 0.9) { core::emit(core::Severity::Error, "spline", "a frame flipped on the S-curve"); return false; }
    const Curve loop = reference_loop();
    const std::vector<Frame> l = build_frames(loop, 0.5);
    const double seam = std::fabs(core::detmath::atan2(dot(cross(l.back().normal, l.front().normal), l.back().tangent), dot(l.back().normal, l.front().normal)));
    if (seam > 1e-6) { core::emit(core::Severity::Error, "spline", "the closed loop's seam does not meet"); return false; }
    return true;
}

// spline/sweep: a pipe swept along the S-curve has metre-accurate V, faces outward and is the same bytes twice
bool probe_sweep() {
    const Curve s = reference_s_curve();
    SweepParams p;
    (void)profile_preset("pipe", p.profile, p.closed);
    p.step = 0.5;
    const SweepMesh a = sweep_mesh(s, p), b = sweep_mesh(s, p);
    if (a.empty() || a.hash() != b.hash()) { core::emit(core::Severity::Error, "spline", "two sweeps of the S-curve differ"); return false; }
    if (std::fabs(static_cast<double>(a.uvs[a.ring_stride].y) - 0.5) > 1e-6) { core::emit(core::Severity::Error, "spline", "V is not metres downstream"); return false; }
    for (std::size_t t = 0; t + 2 < a.indices.size(); t += 3) {
        const Vec3 &p0 = a.positions[a.indices[t]], &p1 = a.positions[a.indices[t + 1]], &p2 = a.positions[a.indices[t + 2]];
        const Vec3d e1{static_cast<double>(p1.x - p0.x), static_cast<double>(p1.y - p0.y), static_cast<double>(p1.z - p0.z)}, e2{static_cast<double>(p2.x - p0.x), static_cast<double>(p2.y - p0.y), static_cast<double>(p2.z - p0.z)};
        const Vec3 &n = a.normals[a.indices[t]];
        if (dot(cross(e1, e2), to_double(n)) <= 0) { core::emit(core::Severity::Error, "spline", "a sweep triangle faces inward"); return false; }
    }
    return true;
}

}  // namespace
}  // namespace jage::spline

JAGE_COMMAND("spline", "spline", "splines: rotation-minimising frames, sweeps, corridors on a height grid and the benchmark",
             "info | frames --points x,y,z;... [--closed] [--tension t] [--samples n] [--step m] [--full] | sweep --points x,y,z;... [--closed] [--tension t] "
             "[--samples n] [--preset road|river|pipe|rail | --profile x,y;... [--profile-closed]] [--step m] [--u-scale m] [--v-scale m] [--from m] [--to m] "
             "[--caps] [--widths w;w;...] [--rolls deg;deg;...] [--out mesh.json] | corridor --heightmap in.png --origin x,z --spacing m --points x,y,z;... [--closed] [--tension t] [--samples n] --out "
             "out.png [--height-scale m] [--height-offset m] [--width m] [--shoulder m] [--depth m] [--side-slope s] [--step m] [--mode flatten|carve|raise] "
             "[--shape smooth|linear|sharp] [--widths m;m;...] [--depths m;m;...] [--shoulders m;m;...] [--side-slopes s;s;...] [--bowls 0..1;...] [--leans -1..1;...] [--drops 0|1;...] | bench [--repeats n]", &jage::spline::cmd_spline, None,
             {.values = "points tension samples step preset profile u-scale v-scale from to widths rolls origin spacing height-scale height-offset width shoulder depth "
                          "side-slope mode shape depths shoulders side-slopes bowls drops repeats leans",
              .paths = "out heightmap",
              .flags = "closed full profile-closed caps"});
JAGE_TEST_SCENE_PROBE("frames", "spline", &jage::spline::probe_frames);
JAGE_TEST_SCENE_PROBE("sweep", "spline", &jage::spline::probe_sweep);
