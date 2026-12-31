// The CLI twin `jage terrain` (MCP `cli.terrain`) and the test-scene probes (manual 42).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/terrain/terrain.hpp"

namespace jage::terrain {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool has_flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args) if (a == name) return true;
    return false;
}
// the positional arguments after the subcommand, options and their values skipped
std::vector<std::string> positional(std::span<const std::string_view> args) {
    std::vector<std::string> out;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--json") continue;
        if (args[i].starts_with("--")) { ++i; continue; }
        out.emplace_back(args[i]);
    }
    return out;
}
bool number(std::span<const std::string_view> args, std::string_view name, double& out) {
    const std::string v = option(args, name, "");
    if (v.empty()) return true;
    char* end = nullptr;
    out = std::strtod(v.c_str(), &end);
    return end != v.c_str() && *end == 0 && std::isfinite(out);
}

Value report_json(const ValidateReport& r) {
    Array errors;
    for (const std::string& e : r.errors) errors.emplace_back(e);
    return Value(Object{{"ok", Value(r.ok())}, {"terrain", Value(r.terrain)}, {"chunks", whole(r.chunks)}, {"tiles", whole(r.tiles)}, {"paint", whole(r.paint)}, {"holes", whole(r.holes)}, {"hole_quads", whole(r.hole_quads)},
                        {"borders", Value(Object{{"expected", whole(r.borders_expected)}, {"compared", whole(r.borders_compared)}, {"equal", whole(r.borders_equal)}})},
                        {"corners", Value(Object{{"expected", whole(r.corners_expected)}, {"compared", whole(r.corners_compared)}, {"equal", whole(r.corners_equal)}})},
                        {"samples_compared", whole(r.samples_compared)}, {"samples_differing", whole(r.samples_differing)}, {"off_grid", whole(r.off_grid)},
                        {"min_height", Value(static_cast<double>(r.min_height))}, {"max_height", Value(static_cast<double>(r.max_height))}, {"seconds", Value(r.seconds)}, {"workers", whole(r.workers)}, {"errors", Value(std::move(errors))}});
}

Value tiles_json(const TileReport& r) {
    return Value(Object{{"tiles", whole(r.tiles)}, {"absent", whole(r.absent)}, {"paint", whole(r.paint)}, {"holes", whole(r.holes)}, {"hole_quads", whole(r.hole_quads)}, {"bytes", whole(r.bytes)}, {"off_grid", whole(r.off_grid)},
                        {"seconds", Value(r.seconds)}, {"workers", whole(r.workers)}});
}

void print_validation(const ValidateReport& r, bool json) {
    if (json) { std::printf("%s\n", core::json::write(report_json(r)).c_str()); return; }
    std::printf("terrain %s: %s\n", r.ok() ? "valid" : "invalid", summary(r).c_str());
    for (std::size_t i = 0; i < r.errors.size() && i < 20; ++i) std::printf("  %s\n", r.errors[i].c_str());
    if (r.errors.size() > 20) std::printf("  and %zu more\n", r.errors.size() - 20);
}

std::string seam_summary(const SeamReport& r) {
    char text[400];
    std::snprintf(text, sizeof text, "%u tiles built as physics builds them (%.1f ms of builds), %u of %u borders and %u of %u corners compared, %u and %u decode bit-equal, %llu shared samples (%llu differ, by up to %.9g m) in %.3f s on %u workers",
                  r.tiles, r.build_ms, r.borders_compared, r.borders_expected, r.corners_compared, r.corners_expected, r.borders_equal, r.corners_equal, static_cast<unsigned long long>(r.samples_compared),
                  static_cast<unsigned long long>(r.samples_differing), r.max_difference, r.seconds, r.workers);
    return text;
}

void print_seams(const SeamReport& r, bool json) {
    if (json) {
        using core::json::Object;
        using core::json::Value;
        const auto u = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
        core::json::Array errors;
        for (const std::string& e : r.errors) errors.push_back(Value(e));
        const Value v(Object{{"ok", Value(r.ok())}, {"tiles", u(r.tiles)}, {"borders_expected", u(r.borders_expected)}, {"borders_compared", u(r.borders_compared)}, {"borders_equal", u(r.borders_equal)},
                             {"corners_expected", u(r.corners_expected)}, {"corners_compared", u(r.corners_compared)}, {"corners_equal", u(r.corners_equal)}, {"samples_compared", u(r.samples_compared)},
                             {"samples_differing", u(r.samples_differing)}, {"max_difference_m", Value(r.max_difference)}, {"build_ms", Value(r.build_ms)}, {"seconds", Value(r.seconds)},
                             {"workers", u(r.workers)}, {"errors", Value(std::move(errors))}});
        std::printf("%s\n", core::json::write(v).c_str());
        return;
    }
    std::printf("seams %s: %s\n", r.ok() ? "equal" : "differ", seam_summary(r).c_str());
    for (std::size_t i = 0; i < r.errors.size() && i < 20; ++i) std::printf("  %s\n", r.errors[i].c_str());
}

bool open(const std::vector<std::string>& pos, scene::Project& project, std::string& error) {
    if (pos.size() < 2) { error = "name the project and the world"; return false; }
    return project.open(pos[0], error);
}

RenderCommand g_render_command = nullptr;

int cmd_terrain(std::span<const std::string_view> args) {
    const std::string_view sub = args.empty() ? std::string_view{} : args[0];
    if (sub == "render") {
        if (g_render_command != nullptr) return g_render_command(args);
        std::printf("jage terrain render draws through the renderer, which this profile does not have\n");
        return 2;
    }
    const bool json = has_flag(args, "--json");
    const std::vector<std::string> pos = positional(args);
    const auto workers = static_cast<unsigned>(std::strtoul(option(args, "--workers", "0").c_str(), nullptr, 10));
    scene::Project project;
    std::string error;
    if (sub == "validate") {
        if (!open(pos, project, error)) { std::printf("%s\n", error.c_str()); return 2; }
        ValidateReport r;
        if (!validate_world(project, pos[1], workers, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
        print_validation(r, json);
        return r.ok() ? 0 : 1;
    }
    if (sub == "seams") {
        if (!open(pos, project, error)) { std::printf("%s\n", error.c_str()); return 2; }
        SeamReport r;
        if (!check_seams(project, pos[1], workers, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
        print_seams(r, json);
        return r.ok() ? 0 : 1;
    }
    if (sub == "info") {
        if (!open(pos, project, error)) { std::printf("%s\n", error.c_str()); return 2; }
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (project.document(pos[1]) == nullptr || !project.load_document(pos[1], doc, issues, error) || doc.kind() != scene::DocumentKind::World) { std::printf("no world named %s\n", pos[1].c_str()); return 1; }
        for (const scene::Issue& i : issues)
            if (i.field == "terrain") { std::printf("%s\n", i.text().c_str()); return 1; }
        const scene::WorldTerrain& t = doc.terrain();
        const scene::WorldGrid& g = doc.grid();
        std::uint32_t tiles = 0, paint = 0, holes = 0, blend = 0;
        std::uint64_t quads = 0, soft = 0;
        for (std::uint32_t k = 0; t.set && k < g.count_x * g.count_z; ++k) {
            const std::string chunk = pos[1] + "/" + g.key_of(k % g.count_x, k / g.count_x);
            std::string heights_path, paint_path, holes_path, blend_path;
            if (!project.scene_path(chunk, scene::kBlendFile, blend_path, error) || !project.scene_path(chunk, scene::kTerrainFile, heights_path, error) || !project.scene_path(chunk, scene::kPaintFile, paint_path, error) || !project.scene_path(chunk, scene::kHolesFile, holes_path, error)) { std::printf("%s\n", error.c_str()); return 1; }
            tiles += platform::exists(heights_path) ? 1u : 0u;
            paint += platform::exists(paint_path) ? 1u : 0u;
            std::vector<std::uint8_t> bytes, cut;
            std::uint32_t count = 0;
            if (platform::read_file(holes_path, bytes) && scene::check_holes(bytes, t.samples - 1, cut, count, error)) { ++holes; quads += count; }
            std::vector<std::uint16_t> second;
            if (platform::read_file(blend_path, bytes) && scene::check_blend(bytes, t.samples - 1, 0, second, error)) { ++blend; for (const std::uint16_t w : second) soft += w != 0 ? 1u : 0u; }
        }
        const std::uint64_t s = t.samples, q = s == 0 ? 0 : s - 1;
        const std::uint64_t bytes = tiles * (64 + 4 * s * s) + paint * (16 + q * q) + holes * (16 + (q * q + 7) / 8) + blend * (16 + 2 * q * q);
        if (json) {
            Array layers;
            for (const std::string& l : t.layers) layers.emplace_back(l);
            std::printf("%s\n", core::json::write(Value(Object{{"terrain", Value(t.set)}, {"samples", whole(t.samples)}, {"base", Value(t.base)}, {"quantum", Value(t.quantum)}, {"top", Value(t.base + t.quantum * 65535.0)},
                                                               {"layers", Value(std::move(layers))}, {"chunks", whole(std::uint64_t{g.count_x} * g.count_z)}, {"tiles", whole(tiles)}, {"paint", whole(paint)}, {"holes", whole(holes)},
                                                               {"hole_quads", whole(quads)}, {"blend", whole(blend)}, {"blend_quads", whole(soft)}, {"bytes", whole(bytes)}})).c_str());
            return 0;
        }
        if (!t.set) { std::printf("world %s has no terrain block\n", pos[1].c_str()); return 0; }
        std::printf("world %s terrain: %u samples per tile over %.9g m cells (%.9g m spacing), u16 grid from %.9g m in steps of %.9g m up to %.9g m, %zu layers; %u of %u chunks with heights, %u with paint, %u with soft borders (%llu quads), %u with holes (%llu quads), %llu bytes\n",
                    pos[1].c_str(), t.samples, g.cell, g.cell / static_cast<double>(t.samples - 1), t.base, t.quantum, t.base + t.quantum * 65535.0, t.layers.size(), tiles, g.count_x * g.count_z, paint, blend, static_cast<unsigned long long>(soft), holes,
                    static_cast<unsigned long long>(quads), static_cast<unsigned long long>(bytes));
        return 0;
    }
    if (sub == "import" || sub == "export") {
        if (pos.size() < 3) { std::printf("name the project, the world and the tile folder\n"); return 2; }
        if (!project.open(pos[0], error)) { std::printf("%s\n", error.c_str()); return 2; }
        if (sub == "import" && !platform::check_project_engine_pin(pos[0], "terrain import", error)) { std::printf("%s\n", error.c_str()); return 1; }
        const std::string f = option(args, "--format", "raw");
        if (f != "raw" && f != "png16") { std::printf("--format is raw or png16\n"); return 2; }
        const TileFormat format = f == "raw" ? TileFormat::Raw : TileFormat::Png16;
        TileReport r;
        if (sub == "export") {
            if (!export_tiles(project, pos[1], pos[2], format, workers, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
            if (json) std::printf("%s\n", core::json::write(tiles_json(r)).c_str());
            else std::printf("exported %u tiles (%u with paint, %u with holes of %llu quads, %u chunks without terrain), %llu bytes, %llu heights between two codes, in %.3f s on %u threads\n", r.tiles, r.paint, r.holes,
                             static_cast<unsigned long long>(r.hole_quads), r.absent, static_cast<unsigned long long>(r.bytes), static_cast<unsigned long long>(r.off_grid), r.seconds, r.workers);
            return 0;
        }
        ImportOptions o;
        o.format = format;
        o.ext = option(args, "--ext", "");
        o.workers = workers;
        o.layers = static_cast<std::uint32_t>(std::strtoul(option(args, "--layers", "0").c_str(), nullptr, 10));
        o.samples = static_cast<std::uint32_t>(std::strtoul(option(args, "--samples", "0").c_str(), nullptr, 10));
        double range = 0;
        if (!number(args, "--base", o.base) || !number(args, "--quantum", o.quantum) || !number(args, "--range", range)) { std::printf("--base, --quantum and --range are numbers of metres\n"); return 2; }
        if (range != 0) o.quantum = range / 65535.0;
        if (!import_tiles(project, pos[1], pos[2], o, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
        ValidateReport v;
        if (!validate_world(project, pos[1], workers, v, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (json) std::printf("%s\n", core::json::write(Value(Object{{"import", tiles_json(r)}, {"validation", report_json(v)}})).c_str());
        else {
            std::printf("imported %u tiles (%u with paint, %u with holes of %llu quads, %u chunks without a tile), %llu bytes, in %.3f s on %u threads\n", r.tiles, r.paint, r.holes, static_cast<unsigned long long>(r.hole_quads), r.absent,
                        static_cast<unsigned long long>(r.bytes), r.seconds, r.workers);
            print_validation(v, false);
        }
        return v.ok() ? 0 : 1;
    }
    std::printf("unknown terrain command %.*s: import, export, validate, seams, info or render\n", static_cast<int>(sub.size()), sub.data());
    return 2;
}

// a 4 x 4 world of 64 m cells with 9 x 9 samples a tile, 3 paint layers and one hole
bool probe_world(const std::string& folder, scene::Project& project) {
    scene::WorldSpec spec;
    spec.count_x = spec.count_z = 4;
    spec.cell = 64;
    spec.entities = scene::Distribution{1, 1, 1, 1, 16};
    spec.colliders = scene::Distribution{1, 1, 1, 1, 16};
    spec.terrain = 9;
    spec.paint = 3;
    spec.holes = 1;
    scene::WorldReport report;
    std::string error;
    if (!scene::generate_synthetic_world(folder, spec, report, error) || !project.open(folder, error)) { core::emit(core::Severity::Error, "terrain", "probe world: " + error); return false; }
    return true;
}

// terrain/seams: built as physics builds them, the probe world's 24 borders and 9 corners decode bit-equal
bool probe_seams() {
    platform::ScopedTempDir folder_temp("terrain-seams");
    const std::string& folder = folder_temp.path();
    scene::Project project;
    std::string error;
    SeamReport r;
    const bool ok = probe_world(folder, project) && check_seams(project, "world", 2, r, error) && r.ok() && r.tiles == 16 && r.borders_compared == 24 && r.corners_compared == 9;
    if (!ok) core::emit(core::Severity::Error, "terrain", "terrain/seams: " + (error.empty() ? seam_summary(r) : error));
    return ok;
}

// terrain/validate: 24 borders and 9 corners compared equal; one changed border sample is one error naming both chunks; a missing tile fails
bool probe_validate() {
    platform::ScopedTempDir folder_temp("terrain-validate");
    const std::string& folder = folder_temp.path();
    scene::Project project;
    std::string error;
    ValidateReport r;
    bool ok = probe_world(folder, project) && validate_world(project, "world", 2, r, error);
    ok = ok && r.ok() && r.borders_compared == 24 && r.corners_compared == 9 && r.tiles == 16 && r.paint == 16 && r.holes == 1 && r.hole_quads == 24;
    std::string file;
    ok = ok && project.scene_path("world/001_001", scene::kTerrainFile, file, error);
    std::vector<std::uint8_t> bytes;
    if (ok && platform::read_file(file, bytes)) {
        float h;
        std::memcpy(&h, bytes.data() + 64 + (4 * 9 + 8) * 4, 4);
        h = h > 32.0f ? h - 1.0f : h + 1.0f;
        std::memcpy(bytes.data() + 64 + (4 * 9 + 8) * 4, &h, 4);
        ok = platform::write_file(file, bytes) && validate_world(project, "world", 2, r, error);
        ok = ok && r.errors.size() == 1 && r.errors[0].find("001_001 | 002_001") != std::string::npos && r.borders_compared == 24;
        ok = ok && platform::remove_file(file) && validate_world(project, "world", 2, r, error) && !r.ok() && r.borders_compared == 20 && r.corners_compared == 5;
    } else {
        ok = false;
    }
    if (!ok) core::emit(core::Severity::Error, "terrain", "terrain/validate: " + (error.empty() ? summary(r) : error));
    return ok;
}

// terrain/tiles: raw and png16 exports import into a second world byte for byte, paint and holes included
bool probe_tiles() {
    platform::ScopedTempDir a_temp("terrain-tiles-a"), b_temp("terrain-tiles-b"), tiles_temp("terrain-tiles-out");
    const std::string &a = a_temp.path(), &b = b_temp.path(), &tiles = tiles_temp.path();
    scene::Project pa, pb;
    std::string error;
    bool ok = probe_world(a, pa) && probe_world(b, pb);
    for (const TileFormat f : {TileFormat::Raw, TileFormat::Png16}) {
        TileReport r;
        (void)tiles_temp.remove_now();
        (void)tiles_temp.create();
        ImportOptions o;
        o.format = f;
        ok = ok && export_tiles(pa, "world", tiles, f, 2, r, error) && r.tiles == 16 && r.holes == 1;
        ok = ok && import_tiles(pb, "world", tiles, o, r, error) && r.tiles == 16 && r.paint == 16 && r.hole_quads == 24;
        for (std::uint32_t k = 0; ok && k < 16; ++k) {
            const std::string key = scene::WorldGrid{}.key_of(k % 4, k / 4);
            for (const std::string_view name : {scene::kTerrainFile, scene::kPaintFile, scene::kHolesFile}) {
                std::vector<std::uint8_t> x, y;
                std::string fx, fy;
                const bool has_x = pa.scene_path("world/" + key, name, fx, error) && platform::read_file(fx, x);
                const bool has_y = pb.scene_path("world/" + key, name, fy, error) && platform::read_file(fy, y);
                if (name == scene::kTerrainFile && has_x && has_y && x.size() == y.size()) {
                    // the generator's heights lie between codes: the import writes each one's code height
                    scene::WorldTerrain t;
                    t.quantum = 1.0 / 1024.0;
                    for (std::size_t i = 64; i < x.size(); i += 4) {
                        float hx, hy;
                        std::memcpy(&hx, x.data() + i, 4);
                        std::memcpy(&hy, y.data() + i, 4);
                        if (hy != code_height(t, height_code(t, hx))) ok = false;
                    }
                    ok = ok && std::memcmp(x.data(), y.data(), 64) == 0;
                } else {
                    ok = ok && has_x == has_y && x == y;
                }
            }
        }
    }
    if (!ok) core::emit(core::Severity::Error, "terrain", "terrain/tiles: " + error);
    return ok;
}

}  // namespace

void set_render_command(RenderCommand command) noexcept { g_render_command = command; }

}  // namespace jage::terrain

JAGE_COMMAND("terrain", "terrain", "world terrain: import and export tiles (raw u16 with index map and hole mask, or 16-bit PNG), validate every shared border and corner, check that physics decodes them alike, print the terrain block, render it with its layer material (captures, the crack, twin, normals and grazing-sun checks, the cost)",
             "import <project> <world> <folder> [--format raw|png16] [--ext <suffix>] [--base <m>] [--quantum <m> | --range <m>] [--layers <count>] [--samples <n>] [--workers <n>] [--json] | export <project> <world> <folder> "
             "[--format raw|png16] [--workers <n>] [--json] | validate <project> <world> [--workers <n>] [--json] | seams <project> <world> [--workers <n>] [--json] | info <project> <world> [--json] | render (<project> <world> | --synthetic <n> [--paint <layers>]) "
             "[--out <png>] [--size <w>x<h>] [--eye <x,y,z>] [--target <x,y,z>] [--sun <x,y,z>] [--radius <m>] [--slots <n>] [--lod-distance <m>] [--no-lod] [--no-shadows] [--shadow-distance <m>] [--relief] [--no-relief] [--patches <json>] [--off] [--levels] [--cracks] [--borders <n>] [--seed <n>] "
             "[--normals] [--twin] [--twin-layers <n>] [--leaks] [--surface] [--holes] [--hole-chunk <key>] [--timing] [--sample-cost] [--sample-at <x,y,z[;...]>] [--frames <n>] [--profile desktop|low|deck] [--tier low|medium|high|deck] [--layers synthetic|<table.json>] [--layer-texels <n>] [--colour-texels <n>] "
             "[--compression bc7|bc1|none] [--unorm] [--colour-map <png>] [--colour-map-unorm] [--colour-distance <m>] [--surface-material <material.json>] [--assets-dir <dir>] [--specular-off] [--stochastic] [--no-stochastic] [--stochastic-rotation free|quarter|none] [--stochastic-band <0..1>] [--stochastic-jitter <0..0.85>] [--stochastic-scale <repeats>] [--masks synthetic] [--height-blend <0..1>] [--no-layers] [--no-normal-maps] [--no-mask-maps] [--json]",
             &jage::terrain::cmd_terrain, None,
             {.values = "format ext base quantum range samples workers synthetic paint size eye target sun radius slots lod-distance shadow-distance borders seed "
                          "twin-layers hole-chunk sample-at frames profile tier layer-texels colour-texels compression colour-distance stochastic-rotation stochastic-band "
                          "stochastic-jitter stochastic-scale masks height-blend",
              .paths = "layers out patches colour-map surface-material assets-dir",
              .flags = "json no-lod no-shadows relief no-relief off levels cracks normals twin leaks surface holes timing sample-cost unorm colour-map-unorm specular-off "
                         "stochastic no-stochastic no-layers no-normal-maps no-mask-maps"});
JAGE_TEST_SCENE_PROBE("validate", "terrain", &jage::terrain::probe_validate);
JAGE_TEST_SCENE_PROBE("tiles", "terrain", &jage::terrain::probe_tiles);
JAGE_TEST_SCENE_PROBE("seams", "terrain", &jage::terrain::probe_seams);
