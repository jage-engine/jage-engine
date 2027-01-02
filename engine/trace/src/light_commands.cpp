// `jage light`: the sky visibility of a scene as a picture and as figures, and how fast this machine traces a scene.
// source: own, manual 62 "Speed"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/trace/scene_of_project.hpp"
#include "jage/trace/sky.hpp"

namespace jage::trace {
namespace {
namespace dm = core::detmath;
using Clock = std::chrono::steady_clock;
double seconds_since(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }

constexpr const char* kUsage =
    "usage: jage light sky <project> <scene> [--out <png>] [--from x,y,z --to x,y,z] [--fov <degrees>] [--size <w>x<h>] [--rays <n>] [--reach <m>] [--all] [--report <json>]\n"
    "       jage light rays [<project> <scene>|<project> --model <asset> [--copies <n>]] [--all] [--seconds <s>]\n";

struct Options {
    std::vector<std::string_view> operands;
    std::string out, report, model;
    std::array<double, 3> from{}, to{};
    bool has_from = false, has_to = false, all = false;
    double fov = 60, reach = std::numeric_limits<double>::infinity(), seconds = 2;
    std::uint32_t width = 1280, height = 720, rays = 256, copies = 100;
};

bool number(std::string_view text, double& out) {
    const std::string s(text);
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return !s.empty() && end == s.c_str() + s.size() && std::isfinite(out);
}
bool whole(std::string_view text, std::uint32_t& out) {
    double v = 0;
    if (!number(text, v) || v < 1 || v > 4294967295.0 || v != std::floor(v)) return false;
    out = static_cast<std::uint32_t>(v);
    return true;
}
bool point(std::string_view text, std::array<double, 3>& out) {
    for (std::size_t c = 0; c < 3; ++c) {
        const std::size_t comma = c < 2 ? text.find(',') : text.size();
        if (comma == std::string_view::npos || !number(text.substr(0, comma), out[c])) return false;
        text = c < 2 ? text.substr(comma + 1) : std::string_view{};
    }
    return true;
}
bool parse(std::span<const std::string_view> args, Options& o, std::string& error) {
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (!a.starts_with("--")) { o.operands.push_back(a); continue; }
        if (a == "--all") { o.all = true; continue; }
        if (i + 1 >= args.size()) { error = "unknown argument " + std::string(a); return false; }
        const std::string_view v = args[++i];
        bool good = true;
        if (a == "--out") o.out = v;
        else if (a == "--report") o.report = v;
        else if (a == "--model") o.model = v;
        else if (a == "--from") good = o.has_from = point(v, o.from);
        else if (a == "--to") good = o.has_to = point(v, o.to);
        else if (a == "--fov") good = number(v, o.fov) && o.fov > 1 && o.fov < 170;
        else if (a == "--reach") good = number(v, o.reach) && o.reach > 0;
        else if (a == "--seconds") good = number(v, o.seconds) && o.seconds > 0;
        else if (a == "--rays") good = whole(v, o.rays);
        else if (a == "--copies") good = whole(v, o.copies);
        else if (a == "--size") { const std::size_t x = v.find('x'); good = x != std::string_view::npos && whole(v.substr(0, x), o.width) && whole(v.substr(x + 1), o.height); }
        else { error = "unknown argument " + std::string(a); return false; }
        if (!good) { error = std::string(a) + " does not take " + std::string(v); return false; }
    }
    if (o.has_from != o.has_to) { error = "--from and --to go together"; return false; }
    return true;
}

Vec3 unit(Vec3 v) { const double l = std::sqrt(dot(v, v)); return l > 0 ? v * (1 / l) : Vec3{0, 1, 0}; }

struct Picture {
    std::vector<Receiver> receivers;     // what the pixels see
    std::vector<std::int64_t> receiver;  // by pixel; -1: the sky
};
// The surfaces a camera sees, nearest hit by nearest hit. Without a place of its own it looks at the whole scene from above.
Picture look(const Scene& scene, const Options& o) {
    Vec3 eye{o.from[0], o.from[1], o.from[2]}, at{o.to[0], o.to[1], o.to[2]};
    if (!o.has_from) {
        const Box& b = scene.bounds();
        const Vec3 lo = wide(b.lo), hi = wide(b.hi);
        at = (lo + hi) * 0.5;
        const Vec3 size = hi - lo;
        eye = at + unit({0.55, 0.6, 0.8}) * (0.9 * std::sqrt(dot(size, size)));
    }
    const Vec3 ahead = unit(at - eye), side = std::fabs(ahead.y) > 0.999 ? Vec3{1, 0, 0} : unit(cross(ahead, {0, 1, 0})), up = cross(side, ahead);
    const double half = dm::tan(o.fov * 0.008726646259971648), wide_half = half * static_cast<double>(o.width) / static_cast<double>(o.height);
    const std::size_t pixels = static_cast<std::size_t>(o.width) * o.height;
    std::vector<Receiver> seen(pixels);
    std::vector<std::uint8_t> met(pixels);
    jobs::Counter done;
    jobs::ParallelForDesc rows;
    rows.name = "trace.look";
    rows.subsystem = "trace";
    rows.count = o.height;
    rows.batch = 4;
    rows.signal = &done;
    rows.fn = [&](std::size_t begin, std::size_t end) {
        for (std::size_t y = begin; y < end; ++y) for (std::size_t x = 0; x < o.width; ++x) {
            const double u = (2 * (static_cast<double>(x) + 0.5) / static_cast<double>(o.width) - 1) * wide_half, v = (1 - 2 * (static_cast<double>(y) + 0.5) / static_cast<double>(o.height)) * half;
            const Vec3 d = unit(ahead + side * u + up * v);
            Hit hit;
            if (!scene.nearest(eye, d, std::numeric_limits<double>::infinity(), hit)) continue;
            const std::size_t i = y * o.width + x;
            const Vec3 n = unit(hit.normal);
            met[i] = 1;
            seen[i] = {eye + d * hit.t, dot(n, d) > 0 ? n * -1.0 : n};
        }
    };
    jobs::parallel_for(std::move(rows));
    jobs::wait(done);
    Picture out;
    out.receiver.assign(pixels, -1);
    for (std::size_t i = 0; i < pixels; ++i) if (met[i] != 0) { out.receiver[i] = static_cast<std::int64_t>(out.receivers.size()); out.receivers.push_back(seen[i]); }
    return out;
}

std::string digest_of(std::span<const SkyLight> light) {
    core::Sha256Stream h;
    for (const SkyLight& l : light)
        for (const float v : {l.open, l.toward[0], l.toward[1], l.toward[2], l.back}) {
            const auto bits = std::bit_cast<std::uint32_t>(v);
            const std::array<std::uint8_t, 4> bytes{static_cast<std::uint8_t>(bits), static_cast<std::uint8_t>(bits >> 8), static_cast<std::uint8_t>(bits >> 16), static_cast<std::uint8_t>(bits >> 24)};
            h.update(std::span<const std::uint8_t>(bytes));
        }
    return h.finish().hex();
}

// A street of 300 m with houses of 18 m on both sides, all from one box: walls, window frames, sills, doors, steps, lamps, kerbs.
void street_of_boxes(Scene& scene) {
    auto box = std::make_shared<TriangleTree>();
    for (std::size_t axis = 0; axis < 3; ++axis) for (const float side : {0.0f, 1.0f}) {
        const std::size_t u = (axis + 1) % 3, v = (axis + 2) % 3;
        const auto p = [&](float a, float b) { std::array<float, 3> q{}; q[axis] = side; q[u] = a; q[v] = b; return q; };
        const bool far = side > 0;
        box->add({p(0, 0), far ? p(1, 0) : p(1, 1), far ? p(1, 1) : p(1, 0)});
        box->add({p(0, 0), far ? p(1, 1) : p(0, 1), far ? p(0, 1) : p(1, 1)});
    }
    box->build();
    const auto block = [&](float x, float y, float z, float w, float h, float d) {
        const std::array<float, 16> m{w, 0, 0, 0, 0, h, 0, 0, 0, 0, d, 0, x, y, z, 1};
        (void)scene.add(box, Placed(m.data()));
    };
    block(-20, -0.5f, -20, 340, 0.5f, 60);
    for (int row = 0; row < 2; ++row) {
        const float face = row == 0 ? 0.0f : 20.0f, out = row == 0 ? 1.0f : -1.0f;
        const auto on_face = [&](float x, float y, float w, float h, float depth) { block(x, y, out > 0 ? face : face - depth, w, h, depth); };
        for (int house = 0; house < 30; ++house) {
            const float x = static_cast<float>(house) * 10;
            block(x, 0, row == 0 ? -12.0f : 20.0f, 10, 17 + static_cast<float>(house % 3), 12);
            on_face(x + 4.4f, 0, 1.2f, 0.15f, 0.6f);
            on_face(x + 4.3f, 2.3f, 1.4f, 0.2f, 0.5f);
            for (int floor = 0; floor < 6; ++floor) for (int window = 0; window < 4; ++window) {
                const float wx = x + 0.8f + static_cast<float>(window) * 2.3f, wy = 0.9f + static_cast<float>(floor) * 2.9f;
                on_face(wx - 0.1f, wy - 0.1f, 1.4f, 0.1f, 0.18f);
                on_face(wx - 0.1f, wy + 1.5f, 1.4f, 0.12f, 0.12f);
                on_face(wx - 0.1f, wy, 0.1f, 1.5f, 0.1f);
                on_face(wx + 1.2f, wy, 0.1f, 1.5f, 0.1f);
            }
            block(x + 2, 0, face + out * 3.5f, 0.12f, 4.5f, 0.12f);
        }
        block(0, 0, row == 0 ? 0.0f : 17.0f, 300, 0.12f, 3);
    }
    scene.build();
}

struct Speeds { double nearest = 0, any = 0, sight = 0; };  // rays a second on one thread
// The rays a bake sends: from the surfaces over the hemisphere, and sight lines of up to 0.87 m from beside them.
Speeds speeds_of(const Scene& scene, std::span<const Receiver> receivers, double seconds) {
    struct Ray { Vec3 o, d; double reach; };
    core::Rng rng = core::Rng::stream(1, "trace.speed");
    std::vector<Ray> rays(1u << 16), lines(1u << 16);
    for (std::size_t i = 0; i < rays.size(); ++i) {
        const Receiver& r = receivers[rng.below(receivers.size())];
        const auto any_way = [&] { const double z = 2 * rng.uniform() - 1, a = 6.283185307179586 * rng.uniform(), w = std::sqrt(1 - z * z); return Vec3{w * dm::cos(a), w * dm::sin(a), z}; };
        Vec3 d = any_way();
        if (dot(d, r.normal) < 0) d = d * -1.0;
        rays[i] = {r.at + r.normal * 0.001, d, std::numeric_limits<double>::infinity()};
        lines[i] = {r.at + r.normal * (0.4 * rng.uniform()), any_way(), 0.25 + 0.62 * rng.uniform()};
    }
    std::uint64_t kept = 0;
    const auto rate = [&](const std::vector<Ray>& of, const auto& ask) {
        for (const Ray& r : of) kept += ask(r) ? 1u : 0u;  // once to warm the caches
        const auto start = Clock::now();
        std::uint64_t n = 0;
        do { for (const Ray& r : of) kept += ask(r) ? 1u : 0u; n += of.size(); } while (seconds_since(start) < seconds);
        return static_cast<double>(n) / seconds_since(start);
    };
    Speeds s;
    s.nearest = rate(rays, [&](const Ray& r) { Hit h; return scene.nearest(r.o, r.d, r.reach, h); });
    s.any = rate(rays, [&](const Ray& r) { return scene.passes(r.o, r.d, r.reach)[0] > 0; });
    s.sight = rate(lines, [&](const Ray& r) { return scene.passes(r.o, r.d, r.reach)[0] > 0; });
    return kept == 0 ? Speeds{} : s;
}

struct Opened { std::unique_ptr<assets::Database> db; ProjectScene scene; double read = 0; };
bool open_scene(const Options& o, Opened& out, std::string& error) {
    scene::Project project;
    if (!project.open(o.operands[0], error)) return false;
    out.db = std::make_unique<assets::Database>(project.resolved_root());
    if (!out.db->open()) { error = "the project's asset database did not open"; return false; }
    out.db->scan();
    const auto start = Clock::now();
    bool ok = false;
    if (!o.model.empty()) {
        const auto record = out.db->find_path(o.model);
        if (record == nullptr) { error = "the project has no asset " + o.model; return false; }
        ok = out.scene.read_copies(*out.db, record->id, o.copies, error);
    } else {
        scene::Document doc, expanded;
        std::vector<scene::Issue> issues;
        if (!project.load_document(o.operands[1], doc, issues, error)) { error = "cannot load scene " + std::string(o.operands[1]) + ": " + error; return false; }
        scene::PrefabCache loaded;
        const scene::PrefabLoader loader = scene::project_prefab_loader(project, loaded);
        (void)scene::expand_prefabs(doc, loader, expanded, issues, loaded);
        ok = out.scene.read(*out.db, expanded, o.all, error);
    }
    out.read = seconds_since(start);
    return ok;
}
void print_scene(const Opened& s) {
    const ProjectSceneReading& r = s.scene.reading();
    std::printf("%u objects, %u parts (%u cut out, %u glass), %llu triangles, %.1f MiB of trees, read in %.2f s\n", r.objects, r.parts, r.cutouts, r.glass,
                static_cast<unsigned long long>(s.scene.scene().triangles()), static_cast<double>(s.scene.scene().bytes()) / 1048576.0, s.read);
    if (r.moving > 0) std::printf("%u objects left out that are not marked static; --all takes them\n", r.moving);
    for (const std::string& i : r.issues) std::printf("%s\n", i.c_str());
}

int cmd_sky(const Options& o) {
    if (o.operands.size() != 2) { std::printf("%s", kUsage); return 2; }
    const jobs::ScopedStart pool;
    Opened s;
    std::string error;
    if (!open_scene(o, s, error)) { std::printf("%s\n", error.c_str()); return 1; }
    print_scene(s);
    const Scene& scene = s.scene.scene();
    const Picture picture = look(scene, o);
    if (picture.receivers.empty()) { std::printf("the picture shows no surface\n"); return 1; }
    SkySettings settings;
    settings.rays = o.rays;
    settings.reach = o.reach;
    std::vector<SkyLight> light(picture.receivers.size());
    const auto start = Clock::now();
    jobs::Counter done;
    trace_sky(scene, picture.receivers, settings, light, done);
    jobs::wait(done);
    const double took = seconds_since(start), rays = static_cast<double>(light.size()) * static_cast<double>(o.rays);
    double mean = 0;
    for (const SkyLight& l : light) mean += static_cast<double>(l.open);
    mean /= static_cast<double>(light.size());
    const std::string digest = digest_of(light);
    std::printf("%zu places, %u rays each: %.2f s, %.2f million rays a second on %u threads; %.1f percent of the sky seen on average\ndigest %s\n", light.size(), o.rays, took, rays / took / 1e6,
                jobs::worker_count(), mean * 100, digest.c_str());
    if (!o.out.empty()) {
        assets::Image image;
        image.width = o.width;
        image.height = o.height;
        image.pixels.resize(picture.receiver.size() * 4);
        for (std::size_t i = 0; i < picture.receiver.size(); ++i) {
            const std::int64_t r = picture.receiver[i];
            const float v = r < 0 ? 0 : std::clamp(assets::linear_to_srgb(light[static_cast<std::size_t>(r)].open), 0.0f, 1.0f);
            const std::array<float, 4> c = r < 0 ? std::array<float, 4>{0.36f, 0.55f, 0.8f, 1} : std::array<float, 4>{v, v, v, 1};
            for (std::size_t k = 0; k < 4; ++k) image.pixels[i * 4 + k] = static_cast<std::uint8_t>(c[k] * 255.0f + 0.5f);
        }
        if (!platform::write_file(o.out, assets::encode_png(image))) { std::printf("cannot write %s\n", o.out.c_str()); return 1; }
        std::printf("%s\n", o.out.c_str());
    }
    if (!o.report.empty()) {
        using core::json::Value;
        const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
        core::json::Object out{{"objects", u(s.scene.reading().objects)}, {"moving", u(s.scene.reading().moving)}, {"triangles", u(scene.triangles())}, {"bytes", u(scene.bytes())}, {"places", u(light.size())},
                               {"rays", u(o.rays)}, {"seconds", Value(took)}, {"threads", u(jobs::worker_count())}, {"mean_open", Value(mean)}, {"digest", Value(digest)}};
        if (!platform::write_text(o.report, core::json::write(Value(std::move(out))) + "\n")) { std::printf("cannot write %s\n", o.report.c_str()); return 1; }
    }
    return 0;
}

int cmd_rays(const Options& o) {
    const bool boxes = o.operands.empty() && o.model.empty();
    if (!boxes && o.operands.size() != (o.model.empty() ? 2u : 1u)) { std::printf("%s", kUsage); return 2; }
    const jobs::ScopedStart pool;
    Opened s;
    Scene street;
    std::string error;
    if (boxes) {
        street_of_boxes(street);
        std::printf("a street of %zu boxes, %llu triangles\n", street.items(), static_cast<unsigned long long>(street.triangles()));
    } else {
        if (!open_scene(o, s, error)) { std::printf("%s\n", error.c_str()); return 1; }
        print_scene(s);
    }
    const Scene& scene = boxes ? street : s.scene.scene();
    const Picture picture = look(scene, o);
    if (picture.receivers.empty()) { std::printf("the picture shows no surface\n"); return 1; }
    const Speeds v = speeds_of(scene, picture.receivers, o.seconds);
    std::printf("million rays a second on one thread: nearest hit %.2f, any hit %.2f, sight lines under a metre %.2f\n", v.nearest / 1e6, v.any / 1e6, v.sight / 1e6);
    return 0;
}

int cmd_light(std::span<const std::string_view> args) {
    Options o;
    std::string error;
    if (args.empty() || (args[0] != "sky" && args[0] != "rays")) { std::printf("%s", kUsage); return 2; }
    if (!parse(args, o, error)) { std::printf("%s\n%s", error.c_str(), kUsage); return 2; }
    return args[0] == "sky" ? cmd_sky(o) : cmd_rays(o);
}

std::size_t operands_of(std::span<const std::string_view> args) {
    std::size_t n = 0;
    while (n < args.size() && !args[n].starts_with("--")) ++n;
    return n;
}

// the sky at the foot of a wide wall is half of it, and a place behind it sees none
bool probe_sky() {
    auto wall = std::make_shared<TriangleTree>();
    for (const float x : {0.0f, 1.0f}) {
        const std::array<std::array<float, 3>, 4> c{{{x, -1e5f, -1e5f}, {x, 1e5f, -1e5f}, {x, 1e5f, 1e5f}, {x, -1e5f, 1e5f}}};
        const auto face = [&](std::size_t a, std::size_t b, std::size_t d) { wall->add(x > 0 ? Corners{c[a], c[b], c[d]} : Corners{c[a], c[d], c[b]}); };
        face(0, 1, 2);
        face(0, 2, 3);
    }
    wall->build();
    Scene scene;
    constexpr std::array<float, 16> kPlace{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    (void)scene.add(wall, Placed(kPlace.data()));
    scene.build();
    SkySettings settings;
    settings.rays = 4096;
    const SkyRays rays(settings.rays);
    const SkyLight foot = sky_at(scene, {{1.001, 0, 0}, {0, 1, 0}}, settings, rays), inside = sky_at(scene, {{0.5, 0, 0}, {}}, settings, rays);
    core::set_probe_metric("open_permille", static_cast<std::uint64_t>(foot.open * 1000));
    if (std::fabs(foot.open - 0.5f) < 2e-3f && inside.open == 0 && inside.back == 1) return true;
    core::emit(core::Severity::Error, "trace", "the sky beside a wall is not the half of it");
    return false;
}

}  // namespace
}  // namespace jage::trace

JAGE_COMMAND("light", "trace", "how much of the sky the places of a scene see, traced without a graphics card, as a picture and as figures; `rays` measures how fast this machine traces a scene",
             "sky <project> <scene> [--out <png>] [--from x,y,z --to x,y,z] [--fov <degrees>] [--size <w>x<h>] [--rays <n>] [--reach <m>] [--all] [--report <json>] | rays [<project> <scene>|<project> --model <asset> [--copies <n>]] [--all] [--seconds <s>]",
             &jage::trace::cmd_light, None, {.values = "from to fov size rays reach seconds copies model", .paths = "out report", .flags = "all", .start = &jage::trace::operands_of});
JAGE_TEST_SCENE_PROBE("sky", "trace", &jage::trace::probe_sky);
