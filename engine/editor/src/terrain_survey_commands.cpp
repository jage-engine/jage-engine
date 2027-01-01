// Editor and MCP commands for real-landscape survey import: terrain.locate, terrain.survey.inspect, terrain.survey (manual 42).
#include "terrain_survey.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/terrain/survey.hpp"
#include "terrain_edit.hpp"

namespace jage::editor {
namespace {
namespace tr = jage::terrain;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kStopped = "cancelled";

struct SurveyPreviewItem {
    std::uint64_t revision = 0;
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> rgba;
};

struct SurveyPreviewState final : CommandState {
    std::map<std::string, SurveyPreviewItem, std::less<>> by_world;
};

SurveyPreviewState& preview_state(Session& s) {
    auto& state = s.command_state("terrain-survey-preview");
    if (!state) state = std::make_unique<SurveyPreviewState>();
    return static_cast<SurveyPreviewState&>(*state);
}

Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

bool finite_number(const CommandArgs& args, const char* key, double& out, bool required, std::string& error) {
    const Value* v = args.get(key);
    if (v == nullptr && !required) return true;
    if (v == nullptr || !v->is_number() || !std::isfinite(v->as_double())) {
        error = std::string(key) + ": a finite number is required";
        return false;
    }
    out = v->as_double();
    return true;
}

bool resolve_survey_path(const Session& s, std::string_view key, std::string_view value, Reach reach, std::string& full, std::string& error) {
    if (value.empty()) { error = std::string(key) + ": a path is required"; return false; }
    if (!platform::is_absolute(value)) {
        if (core::mcp_call()) return caller_path(s, key, value, reach, full, error);
        if (s.resolved_root() == nullptr) { error = "no project open"; return false; }
        return s.resolved_root()->inside(value, full, error);
    }
    return caller_path(s, key, value, reach, full, error);
}

bool parse_path_list(const Session& s, const CommandArgs& args, const char* key, bool required, std::vector<std::string>& out, std::string& error) {
    out.clear();
    const Value* v = args.get(key);
    if (v == nullptr) {
        if (required) { error = std::string(key) + ": array of elevation sheet files or folders is required"; return false; }
        return true;
    }
    if (v->type() == Type::String) {
        std::string full;
        if (!resolve_survey_path(s, key, v->as_string(), Reach::Read, full, error)) return false;
        out.push_back(std::move(full));
        return true;
    }
    if (v->type() != Type::Array || (required && v->as_array().empty())) {
        error = std::string(key) + ": array of elevation sheet files or folders is required";
        return false;
    }
    for (std::size_t i = 0; i < v->as_array().size(); ++i) {
        const Value& item = v->as_array()[i];
        const std::string item_key = std::string(key) + "[" + std::to_string(i) + "]";
        if (item.type() != Type::String) { error = item_key + ": path string is required"; return false; }
        std::string full;
        if (!resolve_survey_path(s, item_key, item.as_string(), Reach::Read, full, error)) return false;
        out.push_back(std::move(full));
    }
    return true;
}

Value survey_meta_json(const scene::WorldSurvey& sv) {
    Object o{{"crs", whole(sv.crs)}, {"origin_east", Value(sv.origin_east)}, {"origin_north", Value(sv.origin_north)},
             {"scale", Value(sv.scale)}, {"convergence", Value(sv.convergence)}};
    if (!sv.credit.empty()) o.emplace_back("credit", Value(sv.credit));
    return Value(std::move(o));
}

Value sheet_json(const tr::SurveySheetInfo& s) {
    return Value(Object{{"path", Value(s.path)}, {"kind", Value(s.kind == tr::SurveySheetKind::GeoTiff ? "geotiff" : "xyz")},
                        {"crs", whole(s.crs)}, {"geographic", Value(s.is_geographic)},
                        {"pixel_scale_x", Value(s.pixel_scale_x)}, {"pixel_scale_y", Value(s.pixel_scale_y)},
                        {"linear_scale", Value(s.linear_scale)},
                        {"min_east", Value(s.min_east)}, {"max_east", Value(s.max_east)},
                        {"min_north", Value(s.min_north)}, {"max_north", Value(s.max_north)},
                        {"width", whole(s.width)}, {"height", whole(s.height)}, {"points", whole(s.point_count)},
                        {"compression", whole(s.compression)}, {"bits", whole(s.bits_per_sample)},
                        {"tiled", Value(s.tiled)}, {"bigtiff", Value(s.bigtiff)}});
}

Value inspect_json(const tr::SurveyInspectReport& r) {
    Array ground, surface, warns;
    for (const tr::SurveySheetInfo& s : r.ground_sheets) ground.push_back(sheet_json(s));
    for (const tr::SurveySheetInfo& s : r.surface_sheets) surface.push_back(sheet_json(s));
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

Value import_json(const tr::SurveyReport& r) {
    Array overlaps, warns, gap_chunks, samples;
    for (const tr::SurveyOverlapIssue& o : r.overlaps)
        overlaps.emplace_back(Object{{"file_a", Value(o.file_a)}, {"file_b", Value(o.file_b)},
                                     {"max_diff_m", Value(o.max_diff_m)}, {"samples", whole(o.samples)}});
    for (const std::string& w : r.warnings) warns.emplace_back(w);
    for (const std::string& c : r.gaps.first_chunks) gap_chunks.emplace_back(c);
    for (const tr::SurveyTreeSample& t : r.tree_samples) {
        samples.emplace_back(Object{{"chunk", Value(t.chunk)}, {"x", Value(t.x)}, {"z", Value(t.z)},
                                    {"ground", Value(t.ground)}, {"top", Value(t.top)},
                                    {"height", Value(t.height)}, {"crown", Value(t.crown)},
                                    {"confidence", Value(t.confidence)}});
    }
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
                                               {"bytes", whole(r.tree_bytes)}, {"samples", Value(std::move(samples))}})},
                        {"buildings", Value(Object{{"count", whole(r.building_count)}, {"file", Value(r.buildings_file)}})},
                        {"preview", Value(r.preview_file)}, {"seconds", Value(r.seconds)},
                        {"peak_rss_bytes", whole(r.peak_rss_bytes)}, {"workers", whole(r.workers)},
                        {"warnings", Value(std::move(warns))}});
}

CommandResult locate_in(const scene::Document& doc, const std::string& world_name, const CommandArgs& args) {
    std::string error;
    if (!doc.terrain().set || !doc.terrain().survey.set) {
        return CommandResult::fail("world " + world_name + " has no survey coordinate metadata");
    }
    const bool has_w = args.get("x") != nullptr || args.get("z") != nullptr;
    const bool has_s = args.get("east") != nullptr || args.get("north") != nullptr;
    if (has_w == has_s) return CommandResult::fail("pass either x and z, or east and north");
    double height = 0.0;
    if (!finite_number(args, "height", height, false, error)) return CommandResult::fail(error);
    const scene::WorldSurvey& sv = doc.terrain().survey;
    double wx = 0, wz = 0, wy = height, east = 0, north = 0, sh = height;
    if (has_w) {
        if (!finite_number(args, "x", wx, true, error) || !finite_number(args, "z", wz, true, error)) return CommandResult::fail(error);
        const core::Vec3d res = tr::world_to_survey(sv, wx, wz, wy);
        east = res.x; north = res.y; sh = res.z;
    } else {
        if (!finite_number(args, "east", east, true, error) || !finite_number(args, "north", north, true, error)) return CommandResult::fail(error);
        const core::Vec3d res = tr::survey_to_world(sv, east, north, sh);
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
    return CommandResult::success(Value(Object{{"world", Value(Object{{"x", Value(wx)}, {"y", Value(wy)}, {"z", Value(wz)}})},
                                               {"survey", Value(Object{{"east", Value(east)}, {"north", Value(north)}, {"height", Value(sh)}})},
                                               {"crs", whole(sv.crs)}, {"scale", Value(sv.scale)}, {"convergence", Value(sv.convergence)},
                                               {"in_bounds", Value(in_bounds)}, {"chunk", Value(chunk)}}));
}

CommandResult terrain_locate(Session& s, const CommandArgs& args) {
    if (!s.has_project()) return CommandResult::fail("no project open");
    const std::string name = args.str("world");
    std::string error;
    if (name.empty()) {
        TerrainSubject at;
        if (!terrain_subject(s, at, error)) return CommandResult::fail(error);
        return locate_in(*at.world->doc, at.world->name, args);
    }
    if (const auto* open = s.document(name)) return locate_in(*open->doc, name, args);
    if (!s.project()->document(name)) return CommandResult::fail("no world named " + name);
    struct Lookup { bool done = false; CommandResult answer; };
    auto run = std::make_shared<Lookup>();
    auto read = [run, folder = s.project_folder(), name, params = args.params](core::Work&) {
        scene::Project project;
        scene::Document doc;
        std::vector<scene::Issue> issues;
        std::string why;
        if (!project.open(folder, why) || !project.load_document(name, doc, issues, why))
            run->answer = CommandResult::fail(why);
        else run->answer = locate_in(doc, name, CommandArgs{params});
    };
    auto finish = [run](Session&, bool cancelled) {
        if (cancelled) run->answer = CommandResult::fail(std::string(kStopped));
        run->done = true;
    };
    const Session::Aside how{.client = true, .edits = false, .yields = true};
    if (!s.look_beside_frame("Locate Survey Coordinate", std::move(read), std::move(finish), error, how)) return CommandResult::fail(error);
    if (run->done) return run->answer;
    CommandResult result = CommandResult::success(Value(Object{{"running", Value(true)}}));
    result.later = [run](Session&, CommandResult& out) { if (run->done) out = run->answer; return run->done; };
    return result;
}

struct InspectRun {
    tr::SurveyInspectOptions opts;
    tr::SurveyInspectReport report;
    std::string error;
    bool ok = false, done = false;
    CommandResult answer;
};

CommandResult terrain_survey_inspect(Session& s, const CommandArgs& args) {
    if (!s.has_project()) return CommandResult::fail("no project open");
    auto run = std::make_shared<InspectRun>();
    std::string error;
    if (!parse_path_list(s, args, "ground", true, run->opts.ground_paths, error) ||
        !parse_path_list(s, args, "surface", false, run->opts.surface_paths, error)) {
        return CommandResult::fail(error);
    }
    std::uint64_t crs = 0;
    if (!args.whole("crs", 0, 0, 0xFFFFFFFFu, crs, error)) return CommandResult::fail(error);
    run->opts.crs = static_cast<std::uint32_t>(crs);
    if (args.get("origin_east") != nullptr || args.get("origin_north") != nullptr) {
        if (!finite_number(args, "origin_east", run->opts.origin_east, true, error) ||
            !finite_number(args, "origin_north", run->opts.origin_north, true, error)) return CommandResult::fail(error);
        run->opts.has_origin = true;
    }
    if (!finite_number(args, "size", run->opts.size_m, false, error) ||
        !finite_number(args, "sample", run->opts.sample_m, false, error) ||
        !finite_number(args, "ring", run->opts.ring_m, false, error) ||
        !finite_number(args, "ring_sample", run->opts.ring_sample_m, false, error) ||
        !finite_number(args, "convergence", run->opts.convergence_deg, false, error)) {
        return CommandResult::fail(error);
    }
    const Session::Aside how{.client = true, .edits = false, .yields = true};
    auto look = [run](core::Work& work) {
        work.step("Inspecting survey sheets");
        run->ok = tr::inspect_survey(run->opts, run->report, run->error);
    };
    auto finish = [run](Session&, bool cancelled) {
        run->done = true;
        if (cancelled) run->answer = CommandResult::fail(std::string(kStopped));
        else if (!run->ok) run->answer = CommandResult::fail(run->error);
        else run->answer = CommandResult::success(inspect_json(run->report));
    };
    if (!s.look_beside_frame("Inspect Survey", std::move(look), std::move(finish), error, how)) return CommandResult::fail(error);
    if (run->done) return run->answer;
    CommandResult r = CommandResult::success(Value(Object{{"running", Value(true)}}));
    r.later = [run](Session&, CommandResult& out) { if (run->done) out = run->answer; return run->done; };
    return r;
}

struct SurveyRun {
    std::string folder, world_name;
    tr::SurveyOptions opts;
    tr::SurveyReport report;
    scene::WorldTerrain updated_terrain;
    scene::WorldGrid updated_grid;
    std::uint64_t header_hash = 0;
    bool unlit = false;
    std::uint32_t preview_w = 0, preview_h = 0;
    std::vector<std::uint8_t> preview_rgba;
    std::string error;
    Value params;
    bool beside = false, ok = false, done = false;
    CommandResult answer;
};

CommandResult terrain_survey(Session& s, const CommandArgs& args) {
    if (!s.has_project()) return CommandResult::fail("no project open");
    std::string error;
    if (error = s.edit_refusal(); !error.empty()) return CommandResult::fail(error);
    auto run = std::make_shared<SurveyRun>();
    run->folder = s.project_folder();
    run->params = args.params;
    run->world_name = args.str("world");
    if (run->world_name.empty()) {
        OpenDocument* w = s.world_editing() != nullptr ? s.document(s.world_editing()->world) : s.active();
        if (w == nullptr || w->doc->kind() != scene::DocumentKind::World) {
            return CommandResult::fail("name a world or open a world document first");
        }
        run->world_name = w->name;
    }
    if (s.has_unsaved_changes(run->world_name)) return CommandResult::fail("Save the world before replacing its terrain.");
    if (error = s.read_only_reason(run->world_name); !error.empty()) return CommandResult::fail(error);
    if (s.project()->document(run->world_name) == nullptr) return CommandResult::fail("no world named " + run->world_name);
    if (!parse_path_list(s, args, "ground", true, run->opts.ground_paths, error) ||
        !parse_path_list(s, args, "surface", false, run->opts.surface_paths, error)) {
        return CommandResult::fail(error);
    }
    std::uint64_t crs = 0, workers = 0;
    if (!args.whole("crs", 0, 0, 0xFFFFFFFFu, crs, error) || !args.whole("workers", 0, 0, 256, workers, error)) {
        return CommandResult::fail(error);
    }
    run->opts.crs = static_cast<std::uint32_t>(crs);
    run->opts.workers = static_cast<unsigned>(workers);
    if (args.get("origin_east") != nullptr || args.get("origin_north") != nullptr) {
        if (!finite_number(args, "origin_east", run->opts.origin_east, true, error) ||
            !finite_number(args, "origin_north", run->opts.origin_north, true, error)) return CommandResult::fail(error);
        run->opts.has_origin = true;
    }
    if (!finite_number(args, "size", run->opts.size_m, false, error) ||
        !finite_number(args, "sample", run->opts.sample_m, false, error) ||
        !finite_number(args, "ring", run->opts.ring_m, false, error) ||
        !finite_number(args, "ring_sample", run->opts.ring_sample_m, false, error) ||
        !finite_number(args, "convergence", run->opts.convergence_deg, false, error)) {
        return CommandResult::fail(error);
    }
    run->opts.credit = args.str("credit");
    run->opts.fill_gaps = args.flag("fill_gaps", false);
    if (const std::string b = args.str("buildings"); !b.empty()) {
        if (!resolve_survey_path(s, "buildings", b, Reach::Write, run->opts.buildings_out, error)) return CommandResult::fail(error);
    }
    if (const std::string pv = args.str("preview"); !pv.empty()) {
        if (!resolve_survey_path(s, "preview", pv, Reach::Write, run->opts.preview_out, error)) return CommandResult::fail(error);
    }
    const Session::Aside how{.client = true, .edits = true, .yields = true};
    run->beside = s.goes_beside(how);
    auto work_fn = [run](core::Work& work) {
        run->opts.progress = [&work](std::string_view step, std::uint64_t at, std::uint64_t of) {
            work.step(step, at, of);
            return !work.cancelled();
        };
        scene::Project proj;
        if (!proj.open(run->folder, run->error)) return;
        if (!tr::import_survey(proj, run->world_name, run->opts, run->report, run->error)) return;
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (!proj.load_document(run->world_name, doc, issues, run->error)) return;
        run->updated_terrain = doc.terrain();
        run->updated_grid = doc.grid();
        run->unlit = !doc.singletons().contains("Environment") && std::ranges::none_of(doc.all(), [&](scene::LocalId id) {
            return doc.find(id)->components.contains("Light");
        });
        if (const auto it = doc.files().find(doc.file_name()); it != doc.files().end()) run->header_hash = it->second;
        if (!run->report.preview_file.empty()) {
            std::vector<std::uint8_t> png;
            assets::Image img;
            std::string img_err;
            if (platform::read_file(run->report.preview_file, png) && assets::decode_image_rgba8(png, img, img_err)) {
                run->preview_w = img.width;
                run->preview_h = img.height;
                run->preview_rgba = std::move(img.pixels);
            }
        }
        run->ok = true;
    };
    auto done_fn = [run](Session& now, bool cancelled) {
        run->done = true;
        if (cancelled || !run->ok) {
            run->answer = CommandResult::fail(cancelled ? std::string(kStopped) : run->error);
            if (run->beside) now.log(cancelled ? core::Severity::Info : core::Severity::Warning, "editor", "terrain.survey: " + run->answer.error);
            return;
        }
        if (OpenDocument* open = now.document(run->world_name)) {
            open->doc->set_terrain(run->updated_terrain);
            open->doc->set_grid(run->updated_grid);
            if (run->header_hash) open->known[open->doc->file_name()] = run->header_hash;
            now.survey_imported(*open, run->unlit);
        }
        if (!run->preview_rgba.empty() && run->preview_w > 0 && run->preview_h > 0) {
            SurveyPreviewItem& item = preview_state(now).by_world[run->world_name];
            ++item.revision;
            item.width = run->preview_w;
            item.height = run->preview_h;
            item.rgba = std::move(run->preview_rgba);
        }
        now.touch("terrain-survey");
        if (run->beside) now.record_command("terrain.survey", run->params);
        run->answer = CommandResult::success(import_json(run->report));
    };
    if (!s.look_beside_frame("Bring In Real Place", std::move(work_fn), std::move(done_fn), error, how)) return CommandResult::fail(error);
    if (run->done) return run->answer;
    CommandResult r = CommandResult::success(Value(Object{{"running", Value(true)}}));
    r.later = [run](Session&, CommandResult& out) { if (run->done) out = run->answer; return run->done; };
    return r;
}

std::string_view world_from_source(std::string_view source) {
    constexpr std::string_view kPrefix = "survey-preview:";
    return source.starts_with(kPrefix) ? source.substr(kPrefix.size()) : std::string_view{};
}

std::uint64_t preview_source_revision(Session& s, std::string_view source, bool) {
    return survey_preview_revision(s, world_from_source(source));
}

bool preview_source_render(Session& s, std::string_view source, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    const std::string_view world = world_from_source(source);
    const auto& map = preview_state(s).by_world;
    const auto it = map.find(world);
    if (it == map.end() || it->second.rgba.empty() || it->second.width == 0 || it->second.height == 0) return false;
    width = it->second.width;
    height = it->second.height;
    rgba = it->second.rgba;
    return true;
}

constexpr CommandParam kLocate[] = {
    {"world", "string", "world document name; defaults to the open terrain world"},
    {"x", "number", "world x in metres (+X east); pair with z"},
    {"z", "number", "world z in metres (+Z south); pair with x"},
    {"east", "number", "survey easting in CRS units; pair with north"},
    {"north", "number", "survey northing in CRS units; pair with east"},
    {"height", "number", "optional height in metres, default 0"},
};

constexpr CommandParam kInspect[] = {
    {"ground", "array", "ground elevation GeoTIFF, BigTIFF or XYZ files or folders", true},
    {"surface", "array", "optional surface elevation files or folders for trees and buildings"},
    {"crs", "number", "projected EPSG code; 0 infers from GeoTIFF headers"},
    {"origin_east", "number", "survey easting for world x = 0"},
    {"origin_north", "number", "survey northing for world z = 0"},
    {"size", "number", "inner area side in metres; 0 uses covered area"},
    {"sample", "number", "inner sample spacing in metres, default 1"},
    {"ring", "number", "outer margin beyond the inner area in metres"},
    {"ring_sample", "number", "coarser spacing for the outer ring in metres"},
    {"convergence", "number", "grid north minus true north in degrees, default 0"},
};

constexpr CommandParam kImport[] = {
    {"world", "string", "world document name; defaults to the open terrain world"},
    kInspect[0], kInspect[1], kInspect[2], kInspect[3], kInspect[4], kInspect[5], kInspect[6], kInspect[7], kInspect[8], kInspect[9],
    {"credit", "string", "source attribution line kept in scene.json, build notices and credits.json checks"},
    {"buildings", "string", "optional output path for building outlines JSON"},
    {"preview", "string", "optional output path for shaded-relief preview PNG"},
    {"fill_gaps", "bool", "fill small no-data holes deterministically"},
    {"workers", "number", "worker thread count; 0 picks automatically"},
};

}  // namespace

bool has_survey_preview(Session& session, std::string_view world) {
    const auto& map = preview_state(session).by_world;
    const auto it = map.find(world);
    return it != map.end() && !it->second.rgba.empty();
}

std::uint64_t survey_preview_revision(Session& session, std::string_view world) {
    const auto& map = preview_state(session).by_world;
    const auto it = map.find(world);
    return it == map.end() ? 0 : it->second.revision;
}

}  // namespace jage::editor

JAGE_EDITOR_COMMAND("terrain.locate", "Locate Survey Coordinate", "Terrain", "", "converts between world (x, z) metres (+X east, +Z south) and survey CRS (east, north) coordinates", jage::editor::kLocate, &jage::editor::terrain_locate, true, false, false, None);
JAGE_EDITOR_COMMAND("terrain.survey.inspect", "Inspect Real Place Survey", "Terrain", "", "inspects elevation GeoTIFF/XYZ sheets, projections, coverage bounds and estimated world layout without writing files", jage::editor::kInspect, &jage::editor::terrain_survey_inspect, true, false, false, None);
JAGE_EDITOR_COMMAND("terrain.survey", "Bring In Real Place", "Terrain", "", "streams GeoTIFF/XYZ elevation sheets into world terrain tiles, per-chunk survey.trees, building outlines and a shaded-relief preview", jage::editor::kImport, &jage::editor::terrain_survey, true, false, true, None);
JAGE_EDITOR_IMAGE_SOURCE("survey-preview", &jage::editor::preview_source_revision, &jage::editor::preview_source_render);
