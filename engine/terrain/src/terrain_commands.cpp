// The CLI twin `jage terrain` (MCP `cli.terrain`) and the test-scene probes (manual 42).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/terrain/survey.hpp"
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
std::vector<std::string> options_all(std::span<const std::string_view> args, std::string_view name) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) out.emplace_back(args[i + 1]);
    return out;
}
bool has_flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args) if (a == name) return true;
    return false;
}
bool is_bool_flag(std::string_view a) {
    return a == "--json" || a == "--fill-gaps" || a == "--inspect";
}
// the positional arguments after the subcommand, options and their values skipped
std::vector<std::string> positional(std::span<const std::string_view> args) {
    std::vector<std::string> out;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (is_bool_flag(args[i])) continue;
        if (args[i].starts_with("--")) { ++i; continue; }
        out.emplace_back(args[i]);
    }
    return out;
}
bool parse_double(std::string_view text, double& out) {
    if (text.empty()) return false;
    std::string copy(text);
    char* end = nullptr;
    out = std::strtod(copy.c_str(), &end);
    return end != copy.c_str() && *end == 0 && std::isfinite(out);
}
bool parse_pair(std::string_view text, double& a, double& b) {
    const std::size_t comma = text.find(',');
    if (comma == std::string_view::npos) return false;
    return parse_double(text.substr(0, comma), a) && parse_double(text.substr(comma + 1), b);
}
bool parse_crs_code(std::string_view text, std::uint32_t& out) {
    if (text.empty()) { out = 0; return true; }
    if (text.size() > 5 && (text[0] == 'E' || text[0] == 'e') && (text[1] == 'P' || text[1] == 'p') &&
        (text[2] == 'S' || text[2] == 's') && (text[3] == 'G' || text[3] == 'g') && text[4] == ':')
        text.remove_prefix(5);
    if (text.empty()) return false;
    std::uint64_t v = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<std::uint64_t>(c - '0');
        if (v > 0xFFFFFFFFu) return false;
    }
    out = static_cast<std::uint32_t>(v);
    return out != 0;
}
bool number(std::span<const std::string_view> args, std::string_view name, double& out) {
    const std::string v = option(args, name, "");
    if (v.empty()) return true;
    return parse_double(v, out);
}

Value survey_meta_json(const scene::WorldSurvey& s) {
    Object o{{"crs", whole(s.crs)}, {"origin_east", Value(s.origin_east)}, {"origin_north", Value(s.origin_north)},
             {"scale", Value(s.scale)}, {"convergence", Value(s.convergence)}};
    if (!s.credit.empty()) o.emplace_back("credit", Value(s.credit));
    return Value(std::move(o));
}

Value sheet_info_json(const SurveySheetInfo& s) {
    return Value(Object{{"path", Value(s.path)}, {"kind", Value(s.kind == SurveySheetKind::GeoTiff ? "geotiff" : "xyz")},
                        {"crs", whole(s.crs)}, {"geographic", Value(s.is_geographic)},
                        {"pixel_scale_x", Value(s.pixel_scale_x)}, {"pixel_scale_y", Value(s.pixel_scale_y)},
                        {"linear_scale", Value(s.linear_scale)},
                        {"min_east", Value(s.min_east)}, {"max_east", Value(s.max_east)},
                        {"min_north", Value(s.min_north)}, {"max_north", Value(s.max_north)},
                        {"width", whole(s.width)}, {"height", whole(s.height)}, {"points", whole(s.point_count)},
                        {"compression", whole(s.compression)}, {"bits", whole(s.bits_per_sample)},
                        {"tiled", Value(s.tiled)}, {"bigtiff", Value(s.bigtiff)}});
}

Value tree_samples_json(std::span<const SurveyTreeSample> samples) {
    Array arr;
    for (const SurveyTreeSample& t : samples) {
        arr.emplace_back(Object{{"chunk", Value(t.chunk)}, {"x", Value(t.x)}, {"z", Value(t.z)},
                                {"ground", Value(t.ground)}, {"top", Value(t.top)},
                                {"height", Value(t.height)}, {"crown", Value(t.crown)},
                                {"confidence", Value(t.confidence)}});
    }
    return Value(std::move(arr));
}

Value survey_inspect_json(const SurveyInspectReport& r) {
    Array ground, surface, warns;
    for (const SurveySheetInfo& s : r.ground_sheets) ground.push_back(sheet_info_json(s));
    for (const SurveySheetInfo& s : r.surface_sheets) surface.push_back(sheet_info_json(s));
    for (const std::string& w : r.warnings) warns.emplace_back(w);
    return Value(Object{{"crs", whole(r.crs)}, {"scale", Value(r.scale)}, {"convergence", Value(r.convergence)},
                        {"cover_min_east", Value(r.cover_min_east)}, {"cover_max_east", Value(r.cover_max_east)},
                        {"cover_min_north", Value(r.cover_min_north)}, {"cover_max_north", Value(r.cover_max_north)},
                        {"origin_east", Value(r.origin_east)}, {"origin_north", Value(r.origin_north)},
                        {"size", Value(r.size_m)}, {"ring", Value(r.ring_m)}, {"ring_sample", Value(r.ring_sample_m)},
                        {"sample", Value(r.sample_m)}, {"tile_samples", whole(r.tile_samples)},
                        {"cell", Value(r.cell_m)}, {"count_x", whole(r.count_x)}, {"count_z", whole(r.count_z)},
                        {"min_height", Value(r.min_height)}, {"max_height", Value(r.max_height)},
                        {"base", Value(r.base)}, {"quantum", Value(r.quantum)},
                        {"estimated_bytes", whole(r.estimated_bytes)},
                        {"ground_sheets", Value(std::move(ground))}, {"surface_sheets", Value(std::move(surface))},
                        {"warnings", Value(std::move(warns))}});
}

Value survey_report_json(const SurveyReport& r) {
    Array overlaps, warns, gap_chunks;
    for (const SurveyOverlapIssue& o : r.overlaps)
        overlaps.emplace_back(Object{{"file_a", Value(o.file_a)}, {"file_b", Value(o.file_b)},
                                     {"max_diff_m", Value(o.max_diff_m)}, {"samples", whole(o.samples)}});
    for (const std::string& w : r.warnings) warns.emplace_back(w);
    for (const std::string& c : r.gaps.first_chunks) gap_chunks.emplace_back(c);
    scene::WorldSurvey meta;
    meta.set = true;
    meta.crs = r.crs;
    meta.origin_east = r.origin_east;
    meta.origin_north = r.origin_north;
    meta.scale = r.scale;
    meta.convergence = r.convergence;
    meta.credit = r.credit;
    return Value(Object{{"survey", survey_meta_json(meta)},
                        {"sample", Value(r.sample_m)}, {"tile_samples", whole(r.tile_samples)},
                        {"cell", Value(r.cell_m)}, {"count_x", whole(r.count_x)}, {"count_z", whole(r.count_z)},
                        {"tiles", whole(r.tiles)}, {"base", Value(r.base)}, {"quantum", Value(r.quantum)},
                        {"min_height", Value(r.min_height)}, {"max_height", Value(r.max_height)},
                        {"bytes", whole(r.bytes)},
                        {"gaps", Value(Object{{"missing", whole(r.gaps.missing_samples)}, {"total", whole(r.gaps.total_samples)},
                                              {"filled", Value(r.gaps_filled)}, {"first_chunks", Value(std::move(gap_chunks))}})},
                        {"overlaps", Value(std::move(overlaps))},
                        {"trees", Value(Object{{"count", whole(r.tree_count)}, {"chunks", whole(r.tree_chunks)},
                                               {"bytes", whole(r.tree_bytes)}, {"samples", tree_samples_json(r.tree_samples)}})},
                        {"buildings", Value(Object{{"count", whole(r.building_count)}, {"file", Value(r.buildings_file)}})},
                        {"preview", Value(r.preview_file)}, {"seconds", Value(r.seconds)},
                        {"peak_rss_bytes", whole(r.peak_rss_bytes)}, {"workers", whole(r.workers)},
                        {"warnings", Value(std::move(warns))}});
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
        std::uint32_t tiles = 0, paint = 0, holes = 0, blend = 0, tree_chunks = 0;
        std::uint64_t quads = 0, soft = 0, tree_count = 0, tree_bytes = 0;
        std::vector<SurveyTreeSample> tree_samples;
        for (std::uint32_t k = 0; t.set && k < g.count_x * g.count_z; ++k) {
            const std::uint32_t cx = k % g.count_x, cz = k / g.count_x;
            const std::string key = g.key_of(cx, cz);
            const std::string chunk = pos[1] + "/" + key;
            std::string heights_path, paint_path, holes_path, blend_path, trees_path;
            if (!project.scene_path(chunk, scene::kBlendFile, blend_path, error) || !project.scene_path(chunk, scene::kTerrainFile, heights_path, error) || !project.scene_path(chunk, scene::kPaintFile, paint_path, error) || !project.scene_path(chunk, scene::kHolesFile, holes_path, error) || !project.scene_path(chunk, scene::kSurveyTreesFile, trees_path, error)) { std::printf("%s\n", error.c_str()); return 1; }
            tiles += platform::exists(heights_path) ? 1u : 0u;
            paint += platform::exists(paint_path) ? 1u : 0u;
            std::vector<std::uint8_t> bytes, cut;
            std::uint32_t count = 0;
            if (platform::read_file(holes_path, bytes) && scene::check_holes(bytes, t.samples - 1, cut, count, error)) { ++holes; quads += count; }
            std::vector<std::uint16_t> second;
            if (platform::read_file(blend_path, bytes) && scene::check_blend(bytes, t.samples - 1, 0, second, error)) { ++blend; for (const std::uint16_t w : second) soft += w != 0 ? 1u : 0u; }
            std::vector<scene::SurveyTree> chunk_trees;
            std::string tree_err;
            if (platform::read_file(trees_path, bytes) && scene::check_survey_trees(bytes, g.cell, chunk_trees, tree_err)) {
                ++tree_chunks;
                tree_count += chunk_trees.size();
                tree_bytes += bytes.size();
                const double base_x = g.origin_x + static_cast<double>(cx) * g.cell;
                const double base_z = g.origin_z + static_cast<double>(cz) * g.cell;
                for (const scene::SurveyTree& tr : chunk_trees) {
                    if (tree_samples.size() >= 32) break;
                    tree_samples.push_back(SurveyTreeSample{key, base_x + static_cast<double>(tr.local_x), base_z + static_cast<double>(tr.local_z),
                                                            static_cast<double>(tr.ground), static_cast<double>(tr.ground) + static_cast<double>(tr.height),
                                                            static_cast<double>(tr.height), static_cast<double>(tr.crown), static_cast<double>(tr.confidence)});
                }
            }
        }
        std::uint64_t building_count = 0;
        std::string buildings_path;
        if (project.scene_path(pos[1], "survey/buildings.surveybuildings.json", buildings_path, error) && platform::exists(buildings_path)) {
            scene::WorldSurvey bs;
            std::vector<SurveyBuilding> blds;
            std::string berr;
            if (read_survey_buildings(buildings_path, bs, blds, berr)) building_count = blds.size();
        }
        const std::uint64_t s = t.samples, q = s == 0 ? 0 : s - 1;
        const std::uint64_t bytes = tiles * (64 + 4 * s * s) + paint * (16 + q * q) + holes * (16 + (q * q + 7) / 8) + blend * (16 + 2 * q * q);
        if (json) {
            Array layers;
            for (const std::string& l : t.layers) layers.emplace_back(l);
            Object out{{"terrain", Value(t.set)}, {"samples", whole(t.samples)}, {"base", Value(t.base)}, {"quantum", Value(t.quantum)}, {"top", Value(t.base + t.quantum * 65535.0)},
                       {"layers", Value(std::move(layers))}, {"chunks", whole(std::uint64_t{g.count_x} * g.count_z)}, {"tiles", whole(tiles)}, {"paint", whole(paint)}, {"holes", whole(holes)},
                       {"hole_quads", whole(quads)}, {"blend", whole(blend)}, {"blend_quads", whole(soft)}, {"bytes", whole(bytes)}};
            if (t.survey.set) out.emplace_back("survey", survey_meta_json(t.survey));
            if (tree_chunks > 0 || building_count > 0 || t.survey.set) {
                out.emplace_back("survey_trees", Value(Object{{"count", whole(tree_count)}, {"chunks", whole(tree_chunks)},
                                                              {"bytes", whole(tree_bytes)}, {"samples", tree_samples_json(tree_samples)}}));
                out.emplace_back("survey_buildings", whole(building_count));
            }
            std::printf("%s\n", core::json::write(Value(std::move(out))).c_str());
            return 0;
        }
        if (!t.set) { std::printf("world %s has no terrain block\n", pos[1].c_str()); return 0; }
        std::printf("world %s terrain: %u samples per tile over %.9g m cells (%.9g m spacing), u16 grid from %.9g m in steps of %.9g m up to %.9g m, %zu layers; %u of %u chunks with heights, %u with paint, %u with soft borders (%llu quads), %u with holes (%llu quads), %llu bytes\n",
                    pos[1].c_str(), t.samples, g.cell, g.cell / static_cast<double>(t.samples - 1), t.base, t.quantum, t.base + t.quantum * 65535.0, t.layers.size(), tiles, g.count_x * g.count_z, paint, blend, static_cast<unsigned long long>(soft), holes,
                    static_cast<unsigned long long>(quads), static_cast<unsigned long long>(bytes));
        if (t.survey.set) {
            std::printf("  survey: EPSG:%u, origin (%.3f E, %.3f N), scale %.9g, convergence %.4f deg%s%s\n",
                        t.survey.crs, t.survey.origin_east, t.survey.origin_north, t.survey.scale, t.survey.convergence,
                        t.survey.credit.empty() ? "" : ", credit: ", t.survey.credit.c_str());
        }
        if (tree_chunks > 0 || building_count > 0) {
            std::printf("  survey features: %llu trees across %u chunks (%llu bytes), %llu buildings\n",
                        static_cast<unsigned long long>(tree_count), tree_chunks, static_cast<unsigned long long>(tree_bytes),
                        static_cast<unsigned long long>(building_count));
        }
        return 0;
    }
    if (sub == "locate") {
        if (!open(pos, project, error)) { std::printf("%s\n", error.c_str()); return 2; }
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (project.document(pos[1]) == nullptr || !project.load_document(pos[1], doc, issues, error) || doc.kind() != scene::DocumentKind::World) { std::printf("no world named %s\n", pos[1].c_str()); return 1; }
        if (!doc.terrain().set || !doc.terrain().survey.set) { std::printf("world %s has no survey coordinate metadata\n", pos[1].c_str()); return 1; }
        const std::string wopt = option(args, "--world", "");
        const std::string sopt = option(args, "--survey", "");
        if (wopt.empty() == sopt.empty()) { std::printf("pass either --world <x>,<z> or --survey <east>,<north>\n"); return 2; }
        double height = 0.0;
        if (!number(args, "--height", height)) { std::printf("--height must be a finite number of metres\n"); return 2; }
        const scene::WorldSurvey& sv = doc.terrain().survey;
        double wx = 0, wz = 0, wy = height, east = 0, north = 0, sh = height;
        if (!wopt.empty()) {
            if (!parse_pair(wopt, wx, wz)) { std::printf("--world takes <x>,<z> in metres\n"); return 2; }
            const core::Vec3d res = world_to_survey(sv, wx, wz, wy);
            east = res.x; north = res.y; sh = res.z;
        } else {
            if (!parse_pair(sopt, east, north)) { std::printf("--survey takes <east>,<north> in CRS units\n"); return 2; }
            const core::Vec3d res = survey_to_world(sv, east, north, sh);
            wx = res.x; wy = res.y; wz = res.z;
        }
        const scene::WorldGrid& g = doc.grid();
        const double fx = (wx - g.origin_x) / g.cell;
        const double fz = (wz - g.origin_z) / g.cell;
        const bool in_bounds = fx >= 0.0 && fz >= 0.0 && fx <= static_cast<double>(g.count_x) && fz <= static_cast<double>(g.count_z);
        std::string chunk;
        if (in_bounds && g.count_x > 0 && g.count_z > 0) {
            const auto cx = static_cast<std::uint32_t>(std::min<double>(std::floor(fx), static_cast<double>(g.count_x - 1)));
            const auto cz = static_cast<std::uint32_t>(std::min<double>(std::floor(fz), static_cast<double>(g.count_z - 1)));
            chunk = g.key_of(cx, cz);
        }
        if (json) {
            std::printf("%s\n", core::json::write(Value(Object{{"crs", whole(sv.crs)}, {"scale", Value(sv.scale)}, {"convergence", Value(sv.convergence)},
                                                               {"world", Value(Object{{"x", Value(wx)}, {"y", Value(wy)}, {"z", Value(wz)}})},
                                                               {"survey", Value(Object{{"east", Value(east)}, {"north", Value(north)}, {"height", Value(sh)}})},
                                                               {"in_bounds", Value(in_bounds)}, {"chunk", Value(chunk)}})).c_str());
        } else {
            std::printf("world (%.3f, %.3f, %.3f) <-> EPSG:%u (%.3f E, %.3f N, %.3f m)%s%s\n",
                        wx, wy, wz, sv.crs, east, north, sh, chunk.empty() ? " (outside grid)" : ", chunk ", chunk.c_str());
        }
        return 0;
    }
    if (sub == "survey") {
        const bool inspect_only = has_flag(args, "--inspect");
        SurveyOptions o;
        o.ground_paths = options_all(args, "--ground");
        o.surface_paths = options_all(args, "--surface");
        if (o.ground_paths.empty()) { std::printf("pass at least one --ground <file or folder>\n"); return 2; }
        if (!parse_crs_code(option(args, "--crs", ""), o.crs)) { std::printf("--crs must be a positive EPSG code\n"); return 2; }
        if (const std::string orig = option(args, "--origin", ""); !orig.empty()) {
            if (!parse_pair(orig, o.origin_east, o.origin_north)) { std::printf("--origin takes <east>,<north>\n"); return 2; }
            o.has_origin = true;
        }
        if (!number(args, "--size", o.size_m) || !number(args, "--sample", o.sample_m) || !number(args, "--convergence", o.convergence_deg)) {
            std::printf("--size, --sample and --convergence must be finite numbers\n");
            return 2;
        }
        if (const std::string ring = option(args, "--ring", ""); !ring.empty()) {
            if (ring.find(',') != std::string::npos) {
                if (!parse_pair(ring, o.ring_m, o.ring_sample_m)) { std::printf("--ring takes <metres> or <metres>,<sample>\n"); return 2; }
            } else if (!parse_double(ring, o.ring_m)) {
                std::printf("--ring takes <metres> or <metres>,<sample>\n");
                return 2;
            }
        }
        o.credit = option(args, "--credit", "");
        o.buildings_out = option(args, "--buildings", "");
        o.preview_out = option(args, "--preview", "");
        o.fill_gaps = has_flag(args, "--fill-gaps");
        o.workers = workers;
        if (inspect_only) {
            SurveyInspectOptions io;
            io.ground_paths = o.ground_paths;
            io.surface_paths = o.surface_paths;
            io.crs = o.crs;
            io.has_origin = o.has_origin;
            io.origin_east = o.origin_east;
            io.origin_north = o.origin_north;
            io.size_m = o.size_m;
            io.sample_m = o.sample_m;
            io.ring_m = o.ring_m;
            io.ring_sample_m = o.ring_sample_m;
            io.convergence_deg = o.convergence_deg;
            SurveyInspectReport r;
            if (!inspect_survey(io, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
            if (json) { std::printf("%s\n", core::json::write(survey_inspect_json(r)).c_str()); return 0; }
            std::printf("survey inspect: EPSG:%u, %zu ground sheets, %zu surface sheets, coverage [%.2f..%.2f E, %.2f..%.2f N], grid %u x %u chunks of %.9g m (%u samples, %.9g m spacing), heights [%.2f..%.2f m], estimated %llu bytes\n",
                        r.crs, r.ground_sheets.size(), r.surface_sheets.size(), r.cover_min_east, r.cover_max_east, r.cover_min_north, r.cover_max_north,
                        r.count_x, r.count_z, r.cell_m, r.tile_samples, r.sample_m, r.min_height, r.max_height, static_cast<unsigned long long>(r.estimated_bytes));
            for (const std::string& w : r.warnings) std::printf("  warning: %s\n", w.c_str());
            return 0;
        }
        if (!open(pos, project, error)) { std::printf("%s\n", error.c_str()); return 2; }
        if (!platform::check_project_engine_pin(pos[0], "terrain survey", error)) { std::printf("%s\n", error.c_str()); return 1; }
        SurveyReport r;
        if (!import_survey(project, pos[1], o, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (json) { std::printf("%s\n", core::json::write(survey_report_json(r)).c_str()); return 0; }
        std::printf("survey imported into %s: EPSG:%u, %u x %u chunks (%u tiles, %.9g m cells, %u samples, %.9g m spacing), heights [%.2f..%.2f m], %llu trees (%u chunks), %llu buildings, %llu bytes in %.3f s on %u workers\n",
                    pos[1].c_str(), r.crs, r.count_x, r.count_z, r.tiles, r.cell_m, r.tile_samples, r.sample_m,
                    r.min_height, r.max_height, static_cast<unsigned long long>(r.tree_count), r.tree_chunks,
                    static_cast<unsigned long long>(r.building_count), static_cast<unsigned long long>(r.bytes), r.seconds, r.workers);
        if (!r.buildings_file.empty()) std::printf("  buildings: %s\n", r.buildings_file.c_str());
        if (!r.preview_file.empty()) std::printf("  preview: %s\n", r.preview_file.c_str());
        for (const std::string& w : r.warnings) std::printf("  warning: %s\n", w.c_str());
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
    std::printf("unknown terrain command %.*s: import, export, validate, seams, info, survey, locate or render\n", static_cast<int>(sub.size()), sub.data());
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

// terrain/survey: XYZ elevation sheets import with +X east/+Z south orientation, equal borders and clean seams
bool probe_survey() {
    platform::ScopedTempDir folder_temp("terrain-survey-probe");
    const std::string& folder = folder_temp.path();
    scene::Project project;
    std::string error;
    if (!probe_world(folder, project)) return false;
    const std::string ground_xyz = platform::join(folder, "ground.xyz");
    const std::string surface_xyz = platform::join(folder, "surface.xyz");
    std::string gtext, stext;
    for (int j = 0; j <= 32; ++j) {
        for (int i = 0; i <= 32; ++i) {
            const double e = 1000.0 + i * 2.0;
            const double n = 2000.0 + j * 2.0;
            const double gh = 10.0 + 0.1 * i;
            double sh = gh;
            const double dx = e - 1032.0, dn = n - 2032.0;
            const double r = core::detmath::hypot(dx, dn);
            if (r < 4.0) sh = gh + 12.0 * (1.0 - r / 4.0);
            char buf[96];
            std::snprintf(buf, sizeof buf, "%.2f %.2f %.3f\n", e, n, gh);
            gtext += buf;
            std::snprintf(buf, sizeof buf, "%.2f %.2f %.3f\n", e, n, sh);
            stext += buf;
        }
    }
    if (!platform::write_text(ground_xyz, gtext) || !platform::write_text(surface_xyz, stext)) return false;
    SurveyOptions o;
    o.ground_paths = {ground_xyz};
    o.surface_paths = {surface_xyz};
    o.crs = 25832;
    o.has_origin = true;
    o.origin_east = 1000.0;
    o.origin_north = 2000.0;
    o.size_m = 64.0;
    o.sample_m = 2.0;
    o.workers = 2;
    SurveyReport sr;
    ValidateReport vr;
    SeamReport sm;
    bool ok = import_survey(project, "world", o, sr, error);
    if (ok && (sr.tiles == 0 || sr.tree_count < 1)) {
        error = "tiles=" + std::to_string(sr.tiles) + " trees=" + std::to_string(sr.tree_count);
        ok = false;
    }
    if (ok && (!validate_world(project, "world", 2, vr, error) || !vr.ok())) {
        if (error.empty()) error = summary(vr);
        ok = false;
    }
    if (ok && (!check_seams(project, "world", 2, sm, error) || !sm.ok())) {
        if (error.empty()) error = seam_summary(sm);
        ok = false;
    }
    if (!ok) core::emit(core::Severity::Error, "terrain", "terrain/survey: " + error);
    return ok;
}

}  // namespace

void set_render_command(RenderCommand command) noexcept { g_render_command = command; }

}  // namespace jage::terrain

JAGE_COMMAND("terrain", "terrain", "world terrain: import and export tiles (raw u16 with index map and hole mask, or 16-bit PNG), bring in real-landscape elevation sheets (GeoTIFF, BigTIFF or XYZ) with trees and buildings, convert world and survey coordinates, validate every shared border and corner, check that physics decodes them alike, print the terrain block, render it with its layer material (captures, the crack, twin, normals and grazing-sun checks, the cost)",
             "import <project> <world> <folder> [--format raw|png16] [--ext <suffix>] [--base <m>] [--quantum <m> | --range <m>] [--layers <count>] [--samples <n>] [--workers <n>] [--json] | export <project> <world> <folder> "
             "[--format raw|png16] [--workers <n>] [--json] | survey [<project> <world>] --ground <path> [--surface <path>] [--crs <epsg>] [--origin <east>,<north>] [--size <m>] [--sample <m>] [--ring <m>[,<sample>]] [--convergence <deg>] [--credit <text>] [--buildings <file>] [--preview <png>] [--fill-gaps] [--inspect] [--workers <n>] [--json] | "
             "locate <project> <world> (--world <x>,<z> | --survey <east>,<north>) [--height <m>] [--json] | validate <project> <world> [--workers <n>] [--json] | seams <project> <world> [--workers <n>] [--json] | info <project> <world> [--json] | render (<project> <world> | --synthetic <n> [--paint <layers>]) "
             "[--out <png>] [--size <w>x<h>] [--eye <x,y,z>] [--target <x,y,z>] [--sun <x,y,z>] [--radius <m>] [--slots <n>] [--lod-distance <m>] [--no-lod] [--no-shadows] [--shadow-distance <m>] [--relief] [--no-relief] [--patches <json>] [--off] [--levels] [--cracks] [--borders <n>] [--seed <n>] "
             "[--normals] [--twin] [--twin-layers <n>] [--leaks] [--surface] [--holes] [--hole-chunk <key>] [--timing] [--sample-cost] [--sample-at <x,y,z[;...]>] [--frames <n>] [--profile desktop|low|deck] [--tier low|medium|high|deck] [--layers synthetic|<table.json>] [--layer-texels <n>] [--colour-texels <n>] "
             "[--compression bc7|bc1|none] [--unorm] [--colour-map <png>] [--colour-map-unorm] [--colour-distance <m>] [--surface-material <material.json>] [--assets-dir <dir>] [--specular-off] [--stochastic] [--no-stochastic] [--stochastic-rotation free|quarter|none] [--stochastic-band <0..1>] [--stochastic-jitter <0..0.85>] [--stochastic-scale <repeats>] [--masks synthetic] [--height-blend <0..1>] [--no-layers] [--no-normal-maps] [--no-mask-maps] [--json]",
             &jage::terrain::cmd_terrain, None,
             {.values = "crs origin sample convergence credit ring world survey height format ext base quantum range samples workers synthetic paint size eye target sun radius slots lod-distance shadow-distance borders seed "
                          "twin-layers hole-chunk sample-at frames profile tier layer-texels colour-texels compression colour-distance stochastic-rotation stochastic-band "
                          "stochastic-jitter stochastic-scale masks height-blend",
              .paths = "ground surface buildings preview layers out patches colour-map surface-material assets-dir",
              .flags = "inspect fill-gaps json no-lod no-shadows relief no-relief off levels cracks normals twin leaks holes timing sample-cost unorm colour-map-unorm specular-off "
                         "stochastic no-stochastic no-layers no-normal-maps no-mask-maps"});
JAGE_TEST_SCENE_PROBE("validate", "terrain", &jage::terrain::probe_validate);
JAGE_TEST_SCENE_PROBE("tiles", "terrain", &jage::terrain::probe_tiles);
JAGE_TEST_SCENE_PROBE("seams", "terrain", &jage::terrain::probe_seams);
JAGE_TEST_SCENE_PROBE("survey", "terrain", &jage::terrain::probe_survey);
