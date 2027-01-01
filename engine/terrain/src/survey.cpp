#include "jage/terrain/survey.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#include "detail.hpp"
#include "survey_readers.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/terrain/terrain.hpp"

#if defined(__APPLE__) || defined(__linux__)
#include <sys/resource.h>
#endif

static_assert(jage::core::format_version("jage-survey-buildings") == 1, "core/file_format.hpp names the version this file reads and writes");

namespace jage::terrain {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using detail::GeoTiffSheet;
using detail::GeoTiffWorkerCache;
using detail::LoadedSheet;
using detail::XyzSheet;

constexpr std::uint32_t kPreviewMaxSide = 1024;
constexpr double kOverlapDiffWarnM = 1.0;

std::uint64_t current_peak_rss_bytes() noexcept {
#if defined(__APPLE__)
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) return static_cast<std::uint64_t>(ru.ru_maxrss);
#elif defined(__linux__)
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) return static_cast<std::uint64_t>(ru.ru_maxrss) * 1024ull;
#endif
    return 0;
}

double smoothstep01(double t) noexcept {
    t = std::clamp(t, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

// Choose tile samples s with (s - 1) / 8 power of two in [9, 513] fitting total_m / sample_m cleanly.
std::uint32_t choose_tile_samples(double total_m, double sample_m) noexcept {
    const double needed = total_m / std::max(sample_m, 1e-6);
    static constexpr std::uint32_t kChoices[] = {9, 17, 33, 65, 129, 257, 513};
    for (const std::uint32_t s : kChoices)
        if (static_cast<double>(s - 1) >= needed) return s;
    return 513;
}

bool load_sheet_list(std::span<const std::string> raw_paths, std::vector<LoadedSheet>& out, std::string& error) {
    out.clear();
    std::vector<std::string> paths;
    if (!detail::expand_survey_paths(raw_paths, paths, error)) return false;
    out.reserve(paths.size());
    for (const std::string& p : paths) {
        std::string low = p;
        for (char& c : low) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        LoadedSheet ls;
        if (low.ends_with(".xyz")) {
            ls.kind = SurveySheetKind::Xyz;
            ls.xyz = std::make_unique<XyzSheet>();
            if (!ls.xyz->open_file(p, error)) return false;
        } else {
            ls.kind = SurveySheetKind::GeoTiff;
            ls.tiff = std::make_unique<GeoTiffSheet>();
            if (!ls.tiff->open_file(p, error)) return false;
        }
        out.push_back(std::move(ls));
    }
    // Sort finest resolution first, then lexicographically by path for deterministic composition.
    std::sort(out.begin(), out.end(), [](const LoadedSheet& a, const LoadedSheet& b) {
        const double sa = a.spacing_m(), sb = b.spacing_m();
        if (std::abs(sa - sb) > 1e-6 * std::max(sa, sb)) return sa < sb;
        return a.info().path < b.info().path;
    });
    return true;
}

// Validates CRS consistency across ground and surface sheets, CLI --crs and optional existing world survey.
bool validate_crs(std::span<const LoadedSheet> ground, std::span<const LoadedSheet> surface, std::uint32_t wanted_crs,
                  const scene::WorldSurvey* world_survey, std::uint32_t& resolved_crs, double& resolved_scale, std::string& error) {
    resolved_crs = wanted_crs;
    resolved_scale = 1.0;
    std::string first_crs_file;
    if (world_survey != nullptr && world_survey->set) {
        if (resolved_crs != 0 && resolved_crs != world_survey->crs) {
            error = "projection mismatch: --crs EPSG:" + std::to_string(resolved_crs) + " does not match world survey EPSG:" + std::to_string(world_survey->crs);
            return false;
        }
        resolved_crs = world_survey->crs;
        resolved_scale = world_survey->scale;
        first_crs_file = "world scene.json";
    }
    auto check_list = [&](std::span<const LoadedSheet> list) -> bool {
        for (const LoadedSheet& s : list) {
            const SurveySheetInfo& i = s.info();
            if (i.kind != SurveySheetKind::GeoTiff) continue;
            if (i.is_geographic) {
                error = "unsupported geographic projection in " + i.path + " (EPSG:" + std::to_string(i.crs) + "): survey sheets must use a projected metric grid (convert with PROJ first, manual 18)";
                return false;
            }
            if (i.crs == 0) {
                if (resolved_crs == 0) {
                    error = "missing projection code in " + i.path + ": pass --crs <epsg> to state the projected metric grid";
                    return false;
                }
                continue;
            }
            if (resolved_crs == 0) {
                resolved_crs = i.crs;
                resolved_scale = i.linear_scale;
                first_crs_file = i.path;
            } else if (i.crs != resolved_crs) {
                error = "projection mismatch: " + i.path + " has EPSG:" + std::to_string(i.crs) + ", expected EPSG:" + std::to_string(resolved_crs) +
                        (first_crs_file.empty() ? " (from --crs)" : " (from " + first_crs_file + ")");
                return false;
            } else if (std::abs(i.linear_scale - resolved_scale) > 1e-9) {
                error = "linear unit mismatch in " + i.path + " (scale " + std::to_string(i.linear_scale) + " vs " + std::to_string(resolved_scale) + ")";
                return false;
            }
        }
        return true;
    };
    if (!check_list(ground) || !check_list(surface)) return false;
    if (resolved_crs == 0) {
        error = "no projection code found in any sheet (XYZ lists carry no CRS): pass --crs <epsg>";
        return false;
    }
    return true;
}

// Evaluates a stack of sheets (finest-first) at CRS (east, north), blending finer-over-coarser edges without seams.
bool eval_sheet_stack(std::span<const LoadedSheet> sheets, const std::vector<std::vector<float>>& xyz_bands,
                      std::uint32_t band_w, std::uint32_t band_h, std::uint32_t bx, std::uint32_t bz,
                      double east, double north, double out_step_crs, GeoTiffWorkerCache& cache,
                      double& height_out, std::vector<std::pair<std::size_t, double>>* equal_overlaps, std::string& error) {
    height_out = std::numeric_limits<double>::quiet_NaN();
    if (equal_overlaps != nullptr) equal_overlaps->clear();
    double fine_val = std::numeric_limits<double>::quiet_NaN();
    double fine_step = 0.0;
    double fine_edge_dist = 0.0;
    std::size_t fine_idx = sheets.size();

    for (std::size_t i = 0; i < sheets.size(); ++i) {
        const LoadedSheet& s = sheets[i];
        if (!s.info().path.empty() && ((s.kind == SurveySheetKind::GeoTiff && !s.tiff->covers_crs(east, north)) ||
                                       (s.kind == SurveySheetKind::Xyz && !s.xyz->covers_crs(east, north))))
            continue;
        double val = std::numeric_limits<double>::quiet_NaN();
        if (s.kind == SurveySheetKind::GeoTiff) {
            if (!s.tiff->sample_crs(east, north, out_step_crs, cache, val, error)) return false;
        } else if (i < xyz_bands.size() && bx < band_w && bz < band_h) {
            const float fv = xyz_bands[i][std::size_t{bz} * band_w + bx];
            if (std::isfinite(fv)) val = static_cast<double>(fv);
        }
        if (!std::isfinite(val)) continue;
        const double st = std::min(s.info().pixel_scale_x, s.info().pixel_scale_y);
        if (!std::isfinite(fine_val)) {
            fine_val = val;
            fine_step = st;
            fine_idx = i;
            const SurveySheetInfo& inf = s.info();
            fine_edge_dist = std::min({east - inf.min_east, inf.max_east - east, north - inf.min_north, inf.max_north - north});
            if (equal_overlaps != nullptr) equal_overlaps->emplace_back(i, val);
        } else {
            const bool same_res = std::abs(st - fine_step) <= 0.02 * std::max(st, fine_step);
            if (same_res) {
                if (equal_overlaps != nullptr) equal_overlaps->emplace_back(i, val);
                continue;
            }
            // Coarser sheet beneath a finer sheet: smooth edge blend within 2 coarse samples of the finer sheet's border.
            const double blend_w = std::max(2.0 * st, 4.0 * fine_step);
            if (fine_edge_dist < blend_w) {
                const double t = smoothstep01(fine_edge_dist / blend_w);
                height_out = val * (1.0 - t) + fine_val * t;
                return true;
            }
            break;
        }
    }
    height_out = fine_val;
    (void)fine_idx;
    return true;
}

// Deterministic Jacobi diffusion filling NaN gaps in a 2D height grid.
void fill_grid_gaps(std::vector<float>& grid, std::uint32_t w, std::uint32_t h, double fallback_h) {
    const std::size_t n = std::size_t{w} * h;
    std::vector<std::uint8_t> missing(n, 0);
    std::size_t rem = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (!std::isfinite(grid[i])) { missing[i] = 1; ++rem; }
    }
    if (rem == 0) return;
    std::vector<float> next = grid;
    const std::size_t max_iters = std::min<std::size_t>(std::max(w, h) * 2u + 16u, 2048u);
    for (std::size_t iter = 0; iter < max_iters && rem > 0; ++iter) {
        std::size_t filled = 0;
        for (std::uint32_t z = 0; z < h; ++z) {
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::size_t i = std::size_t{z} * w + x;
                if (!missing[i]) continue;
                double sum = 0;
                int cnt = 0;
                if (x > 0 && std::isfinite(grid[i - 1])) { sum += static_cast<double>(grid[i - 1]); ++cnt; }
                if (x + 1 < w && std::isfinite(grid[i + 1])) { sum += static_cast<double>(grid[i + 1]); ++cnt; }
                if (z > 0 && std::isfinite(grid[i - w])) { sum += static_cast<double>(grid[i - w]); ++cnt; }
                if (z + 1 < h && std::isfinite(grid[i + w])) { sum += static_cast<double>(grid[i + w]); ++cnt; }
                if (cnt > 0) {
                    next[i] = static_cast<float>(sum / static_cast<double>(cnt));
                    missing[i] = 0;
                    ++filled;
                }
            }
        }
        grid.swap(next);
        next = grid;
        rem -= filled;
        if (filled == 0) break;
    }
    for (std::size_t i = 0; i < n; ++i)
        if (!std::isfinite(grid[i])) grid[i] = static_cast<float>(fallback_h);
}

void draw_circle_rgba(std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t h, int cx, int cy, int r, std::uint8_t cr, std::uint8_t cg, std::uint8_t cb) {
    const int rr = std::max(1, r);
    for (int dy = -rr; dy <= rr; ++dy) {
        const int y = cy + dy;
        if (y < 0 || y >= static_cast<int>(h)) continue;
        for (int dx = -rr; dx <= rr; ++dx) {
            const int x = cx + dx;
            if (x < 0 || x >= static_cast<int>(w)) continue;
            const int d2 = dx * dx + dy * dy;
            if (d2 <= rr * rr && d2 >= (rr - 1) * (rr - 1) - 1) {
                std::uint8_t* p = px.data() + (std::size_t{static_cast<std::uint32_t>(y)} * w + static_cast<std::uint32_t>(x)) * 4u;
                p[0] = static_cast<std::uint8_t>((p[0] + cr * 2) / 3);
                p[1] = static_cast<std::uint8_t>((p[1] + cg * 2) / 3);
                p[2] = static_cast<std::uint8_t>((p[2] + cb * 2) / 3);
                p[3] = 255;
            }
        }
    }
}

void draw_line_rgba(std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t h, int x0, int y0, int x1, int y1, std::uint8_t cr, std::uint8_t cg, std::uint8_t cb) {
    int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        if (x0 >= 0 && y0 >= 0 && x0 < static_cast<int>(w) && y0 < static_cast<int>(h)) {
            std::uint8_t* p = px.data() + (std::size_t{static_cast<std::uint32_t>(y0)} * w + static_cast<std::uint32_t>(x0)) * 4u;
            p[0] = cr; p[1] = cg; p[2] = cb; p[3] = 255;
        }
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

bool compute_layout(const SurveyInspectOptions& opt, std::span<const LoadedSheet> ground, double scale,
                    double& origin_e, double& origin_n, double& size_m, double& ring_m, double& ring_sample_m,
                    std::uint32_t& tile_samples, double& cell_m, std::uint32_t& count_x, std::uint32_t& count_z,
                    double& cover_min_e, double& cover_max_e, double& cover_min_n, double& cover_max_n, std::string& error) {
    if (ground.empty()) { error = "no ground elevation sheets found"; return false; }
    if (!(opt.sample_m > 0.0) || !std::isfinite(opt.sample_m)) { error = "--sample must be a positive number of metres"; return false; }
    if (opt.ring_m < 0.0 || !std::isfinite(opt.ring_m)) { error = "--ring margin must be >= 0"; return false; }
    if (opt.ring_m > 0.0 && (!(opt.ring_sample_m > 0.0) || !std::isfinite(opt.ring_sample_m))) {
        error = "--ring requires a positive sample spacing (<m>:<sample>)";
        return false;
    }
    cover_min_e = std::numeric_limits<double>::infinity();
    cover_max_e = -std::numeric_limits<double>::infinity();
    cover_min_n = std::numeric_limits<double>::infinity();
    cover_max_n = -std::numeric_limits<double>::infinity();
    for (const LoadedSheet& s : ground) {
        const SurveySheetInfo& i = s.info();
        cover_min_e = std::min(cover_min_e, i.min_east);
        cover_max_e = std::max(cover_max_e, i.max_east);
        cover_min_n = std::min(cover_min_n, i.min_north);
        cover_max_n = std::max(cover_max_n, i.max_north);
    }
    origin_e = opt.has_origin ? opt.origin_east : cover_min_e;
    origin_n = opt.has_origin ? opt.origin_north : cover_min_n;
    if (!std::isfinite(origin_e) || !std::isfinite(origin_n)) { error = "--origin must be finite coordinates"; return false; }
    size_m = opt.size_m > 0.0 ? opt.size_m : std::min((cover_max_e - origin_e) * scale, (cover_max_n - origin_n) * scale);
    if (!(size_m > 0.0) || !std::isfinite(size_m)) { error = "--size must be a positive number of metres"; return false; }
    ring_m = opt.ring_m;
    ring_sample_m = ring_m > 0.0 ? std::max(opt.ring_sample_m, opt.sample_m) : 0.0;
    const double total_m = size_m + 2.0 * ring_m;
    tile_samples = choose_tile_samples(total_m, opt.sample_m);
    cell_m = static_cast<double>(tile_samples - 1) * opt.sample_m;
    const double count = std::ceil(total_m / cell_m - 1e-9);
    if (!std::isfinite(count) || count > scene::kMaxGridCount) {
        error = "survey grid exceeds maximum chunk count";
        return false;
    }
    count_x = static_cast<std::uint32_t>(std::max(1.0, count));
    count_z = count_x;
    return true;
}

// Workers stage a row at a time. Only the importer publishes files, after the last row and the preview succeeded.
class SurveyFiles {
public:
    std::string stage(const std::string& path) {
        const std::lock_guard lock(mutex_);
        auto& pending = files_[path].pending;
        if (!pending.empty()) { conflict_ = path; return pending; }
        pending = platform::temp_sibling(path);
        return pending;
    }

    void discard(const std::string& path) {
        if (!platform::exists(path)) return;
        const std::lock_guard lock(mutex_);
        files_.try_emplace(path);
    }

    std::string staged(const std::string& path) const {
        const auto it = files_.find(path);
        return it == files_.end() ? std::string() : it->second.pending;
    }

    bool publish(std::string& error) {
        if (!conflict_.empty()) { error = "choose separate survey output files: " + conflict_; return false; }
        for (auto& [path, file] : files_) {
            if (platform::is_directory(path)) { error = "expected a file at " + path; return false; }
            if (platform::exists(path)) {
                const auto backup = platform::temp_sibling(path);
                if (!platform::rename_new(path, backup, nullptr, &error)) return false;
                file.previous = backup;
            }
            if (!file.pending.empty()) {
                if (!platform::rename_new(file.pending, path, nullptr, &error)) return false;
                file.pending.clear();
                file.installed = true;
            }
        }
        return true;
    }

    void commit() { saved_ = true; }

    ~SurveyFiles() {
        for (const auto& [path, file] : files_) {
            if (!file.pending.empty()) (void)platform::remove_file(file.pending);
            if (!saved_ && file.installed) (void)platform::remove_file(path);
            if (file.previous.empty()) continue;
            if (saved_) (void)platform::remove_file(file.previous);
            else if (!platform::rename_new(file.previous, path))
                core::emit(core::Severity::Error, "terrain", "restore " + path + " from " + file.previous);
        }
    }

private:
    struct Change { std::string pending, previous; bool installed = false; };
    std::mutex mutex_;
    std::map<std::string, Change> files_;
    std::string conflict_;
    bool saved_ = false;
};

}  // namespace

core::Vec3d survey_to_world(const scene::WorldSurvey& s, double east, double north, double height) noexcept {
    const double sc = s.scale > 0.0 ? s.scale : 1.0;
    const core::Vec3d enu{(east - s.origin_east) * sc, (north - s.origin_north) * sc, height};
    return core::geo::enu_to_engine(enu);
}

core::Vec3d world_to_survey(const scene::WorldSurvey& s, double x, double z, double y) noexcept {
    const double sc = s.scale > 0.0 ? s.scale : 1.0;
    const core::Vec3d enu = core::geo::engine_to_enu(core::Vec3d{x, y, z});
    return core::Vec3d{s.origin_east + enu.x / sc, s.origin_north + enu.y / sc, enu.z};
}

bool write_survey_buildings(std::string_view path, const scene::WorldSurvey& survey, std::span<const SurveyBuilding> buildings, std::string& error) {
    Array arr;
    arr.reserve(buildings.size());
    for (const SurveyBuilding& b : buildings) {
        Array poly;
        poly.reserve(b.outline.size());
        for (const auto& pt : b.outline) poly.emplace_back(Value(Array{Value(pt[0]), Value(pt[1])}));
        Object bo;
        bo.emplace_back("x", Value(b.x));
        bo.emplace_back("z", Value(b.z));
        bo.emplace_back("ground", Value(b.ground));
        bo.emplace_back("eaves", Value(b.eaves));
        bo.emplace_back("ridge", Value(b.ridge));
        bo.emplace_back("area", Value(b.area));
        bo.emplace_back("confidence", Value(b.confidence));
        bo.emplace_back("outline", Value(std::move(poly)));
        arr.emplace_back(Value(std::move(bo)));
    }
    Object root;
    root.emplace_back("format", Value(std::string("jage-survey-buildings")));
    root.emplace_back("version", Value(std::int64_t{1}));
    root.emplace_back("crs", Value(static_cast<std::int64_t>(survey.crs)));
    root.emplace_back("origin", Value(Array{Value(survey.origin_east), Value(survey.origin_north)}));
    root.emplace_back("scale", Value(survey.scale));
    root.emplace_back("convergence", Value(survey.convergence));
    root.emplace_back("buildings", Value(std::move(arr)));
    const std::string parent(platform::parent_path(path));
    if (!parent.empty() && !platform::create_directories(parent)) { error = "cannot create directory " + parent; return false; }
    if (!platform::write_text(path, core::json::write(Value(std::move(root))))) { error = "cannot write " + std::string(path); return false; }
    return true;
}

bool read_survey_buildings(std::string_view path, scene::WorldSurvey& survey, std::vector<SurveyBuilding>& buildings, std::string& error) {
    buildings.clear();
    survey = scene::WorldSurvey{};
    std::string text;
    if (!platform::read_text(path, text)) { error = "cannot read " + std::string(path); return false; }
    Value doc;
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe) || doc.type() != Type::Object) { error = std::string(path) + ": invalid JSON"; return false; }
    if (core::newer_format(doc, "jage-survey-buildings", error)) return false;
    const Value* fmt = doc.find("format"), *ver = doc.find("version"), *crs = doc.find("crs"), *org = doc.find("origin"), *blds = doc.find("buildings");
    if (fmt == nullptr || fmt->type() != Type::String || fmt->as_string() != "jage-survey-buildings") { error = std::string(path) + ": expected format jage-survey-buildings"; return false; }
    if (ver == nullptr || !ver->is_number() || ver->as_int() != 1) { error = std::string(path) + ": unsupported version"; return false; }
    if (crs == nullptr || !crs->is_number() || crs->as_int() <= 0) { error = std::string(path) + ": invalid crs"; return false; }
    if (org == nullptr || org->type() != Type::Array || org->as_array().size() != 2 || !org->as_array()[0].is_number() || !org->as_array()[1].is_number()) { error = std::string(path) + ": invalid origin"; return false; }
    if (blds == nullptr || blds->type() != Type::Array) { error = std::string(path) + ": missing buildings array"; return false; }
    survey.set = true;
    survey.crs = static_cast<std::uint32_t>(crs->as_int());
    survey.origin_east = org->as_array()[0].as_double();
    survey.origin_north = org->as_array()[1].as_double();
    if (const Value* sc = doc.find("scale"); sc != nullptr && sc->is_number()) survey.scale = sc->as_double();
    if (const Value* cv = doc.find("convergence"); cv != nullptr && cv->is_number()) survey.convergence = cv->as_double();
    if (!survey.valid(error)) return false;
    buildings.reserve(blds->as_array().size());
    for (const Value& bv : blds->as_array()) {
        if (bv.type() != Type::Object) { error = std::string(path) + ": building entry is not an object"; return false; }
        SurveyBuilding b;
        auto req = [&](const char* k, double& dst) {
            const Value* v = bv.find(k);
            if (v == nullptr || !v->is_number() || !std::isfinite(v->as_double())) { error = std::string(path) + ": invalid " + k; return false; }
            dst = v->as_double();
            return true;
        };
        if (!req("x", b.x) || !req("z", b.z) || !req("ground", b.ground) || !req("eaves", b.eaves) ||
            !req("ridge", b.ridge) || !req("area", b.area) || !req("confidence", b.confidence)) return false;
        const Value* ol = bv.find("outline");
        if (ol == nullptr || ol->type() != Type::Array || ol->as_array().size() < 3) { error = std::string(path) + ": invalid outline"; return false; }
        for (const Value& pv : ol->as_array()) {
            if (pv.type() != Type::Array || pv.as_array().size() != 2 || !pv.as_array()[0].is_number() || !pv.as_array()[1].is_number()) {
                error = std::string(path) + ": invalid outline point";
                return false;
            }
            b.outline.push_back({pv.as_array()[0].as_double(), pv.as_array()[1].as_double()});
        }
        buildings.push_back(std::move(b));
    }
    return true;
}

bool inspect_survey(const SurveyInspectOptions& options, SurveyInspectReport& out, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.survey.inspect", "terrain");
    out = SurveyInspectReport{};
    std::vector<LoadedSheet> ground, surface;
    if (!load_sheet_list(options.ground_paths, ground, error)) return false;
    if (!options.surface_paths.empty() && !load_sheet_list(options.surface_paths, surface, error)) return false;
    if (!validate_crs(ground, surface, options.crs, nullptr, out.crs, out.scale, error)) return false;
    out.convergence = core::geo::normalize_angle(options.convergence_deg);
    out.sample_m = options.sample_m;
    if (!compute_layout(options, ground, out.scale, out.origin_east, out.origin_north, out.size_m, out.ring_m, out.ring_sample_m,
                        out.tile_samples, out.cell_m, out.count_x, out.count_z,
                        out.cover_min_east, out.cover_max_east, out.cover_min_north, out.cover_max_north, error)) return false;

    for (const LoadedSheet& s : ground) out.ground_sheets.push_back(s.info());
    for (const LoadedSheet& s : surface) out.surface_sheets.push_back(s.info());

    const double min_e = out.origin_east - out.ring_m / out.scale;
    const double max_e = out.origin_east + (out.size_m + out.ring_m) / out.scale;
    const double min_n = out.origin_north - out.ring_m / out.scale;
    const double max_n = out.origin_north + (out.size_m + out.ring_m) / out.scale;
    double min_h = std::numeric_limits<double>::infinity(), max_h = -std::numeric_limits<double>::infinity();
    std::uint64_t valid = 0;
    for (const LoadedSheet& s : ground) {
        const bool ok = s.kind == SurveySheetKind::GeoTiff
            ? s.tiff->scan_range(min_e, max_e, min_n, max_n, min_h, max_h, valid, error)
            : s.xyz->scan_range(min_e, max_e, min_n, max_n, min_h, max_h, valid, error);
        if (!ok) return false;
    }
    if (valid == 0 || !std::isfinite(min_h) || !std::isfinite(max_h)) {
        error = "no valid elevation samples found inside the requested survey area";
        return false;
    }
    out.min_height = min_h;
    out.max_height = max_h;
    const double pad = std::max(1.0, 0.01 * (max_h - min_h));
    out.base = std::floor(min_h - pad);
    const double span = std::max(1.0, std::ceil(max_h + pad) - out.base);
    out.quantum = span / 65535.0;
    const std::uint64_t chunks = std::uint64_t{out.count_x} * out.count_z;
    out.estimated_bytes = chunks * (64ull + 4ull * std::uint64_t{out.tile_samples} * out.tile_samples);
    if (min_e < out.cover_min_east - 1e-3 || max_e > out.cover_max_east + 1e-3 ||
        min_n < out.cover_min_north - 1e-3 || max_n > out.cover_max_north + 1e-3) {
        out.warnings.push_back("requested survey extent reaches past the ground sheets' bounding box");
    }
    return true;
}

namespace {
bool paint_survey(SurveyFiles& files, const std::string& dir, const scene::HeightsHead& head, std::span<const float> heights,
                  std::uint64_t& bytes, std::string& error) {
    const std::uint32_t q = head.samples - 1;
    std::vector<std::uint8_t> paint(std::size_t{q} * q);
    std::vector<std::uint16_t> blend(paint.size());
    bool soft = false;
    for (std::uint32_t z = 0; z < q; ++z) {
        for (std::uint32_t x = 0; x < q; ++x) {
            const auto i = std::size_t{z} * head.samples + x;
            const auto j = i + head.samples;
            const float dx = (heights[i + 1] - heights[i]) + (heights[j + 1] - heights[j]);
            const float dz = (heights[j] - heights[i]) + (heights[j + 1] - heights[i + 1]);
            const float grade = std::sqrt(dx * dx + dz * dz) / (2 * head.spacing);
            const auto k = std::size_t{z} * q + x;
            if (grade <= 0.4f) continue;
            if (grade >= 0.8f) { paint[k] = 1; continue; }
            const QuadLayers layers = lay_over({}, 1, (grade - 0.4f) / 0.4f);
            paint[k] = layers.first;
            blend[k] = layers.blend;
            soft |= layers.blend != 0;
        }
    }
    const auto write = [&](std::string_view name, const std::vector<std::uint8_t>& data) {
        const auto path = platform::join(dir, name);
        if (!platform::write_file(files.stage(path), data)) { error = "cannot write " + path; return false; }
        bytes += data.size();
        return true;
    };
    return write(scene::kPaintFile, scene::paint_bytes(q, paint)) && (!soft || write(scene::kBlendFile, scene::blend_bytes(q, blend)));
}
}  // namespace

bool import_survey(const scene::Project& project, std::string_view world, const SurveyOptions& options, SurveyReport& out, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.survey", "terrain");
    const std::int64_t t0 = platform::monotonic_ns();
    out = SurveyReport{};
    SurveyFiles files;

    const scene::DocumentEntry* entry = project.document(world);
    if (entry == nullptr || entry->kind != "world") { error = "no world named " + std::string(world) + " in project.json"; return false; }
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (!project.load_document(world, doc, issues, error) || doc.kind() != scene::DocumentKind::World) { error = std::string(world) + " is not a world document"; return false; }
    for (const scene::Issue& i : scene::take_unknown_fields(issues)) core::emit(core::Severity::Warning, "terrain", std::string(world) + ": " + i.text());
    for (const std::string& line : scene::take_unknown_components(issues)) core::emit(core::Severity::Warning, "terrain", std::string(world) + ": " + line);
    if (!issues.empty()) { error = std::string(world) + " does not load cleanly: " + issues.front().text(); return false; }

    std::vector<LoadedSheet> ground, surface;
    if (!load_sheet_list(options.ground_paths, ground, error)) return false;
    if (!options.surface_paths.empty() && !load_sheet_list(options.surface_paths, surface, error)) return false;

    const scene::WorldSurvey* existing_survey = doc.terrain().set && doc.terrain().survey.set ? &doc.terrain().survey : nullptr;
    if (!validate_crs(ground, surface, options.crs, existing_survey, out.crs, out.scale, error)) return false;

    SurveyInspectOptions iopt;
    iopt.ground_paths = options.ground_paths;
    iopt.surface_paths = options.surface_paths;
    iopt.crs = out.crs;
    iopt.has_origin = options.has_origin;
    iopt.origin_east = options.origin_east;
    iopt.origin_north = options.origin_north;
    iopt.size_m = options.size_m;
    iopt.sample_m = options.sample_m;
    iopt.ring_m = options.ring_m;
    iopt.ring_sample_m = options.ring_sample_m;
    iopt.convergence_deg = options.convergence_deg;

    double cover_min_e = 0, cover_max_e = 0, cover_min_n = 0, cover_max_n = 0;
    double size_m = 0, ring_m = 0, ring_sample_m = 0;
    if (!compute_layout(iopt, ground, out.scale, out.origin_east, out.origin_north, size_m, ring_m, ring_sample_m,
                        out.tile_samples, out.cell_m, out.count_x, out.count_z,
                        cover_min_e, cover_max_e, cover_min_n, cover_max_n, error)) return false;

    out.convergence = core::geo::normalize_angle(options.convergence_deg);
    out.credit = options.credit;
    out.sample_m = options.sample_m;

    // World grid: +X east, +Z south. Inner area is [0, size_m] x [-size_m, 0]; ring expands on all 4 sides.
    scene::WorldGrid grid = doc.grid();
    grid.cell = out.cell_m;
    grid.count_x = out.count_x;
    grid.count_z = out.count_z;
    grid.origin_x = -ring_m;
    grid.origin_z = -(size_m + ring_m);
    if (grid.key.empty()) grid.key = "{x:03}_{z:03}";
    if (!grid.valid(error)) return false;

    scene::WorldSurvey survey;
    survey.set = true;
    survey.crs = out.crs;
    survey.origin_east = out.origin_east;
    survey.origin_north = out.origin_north;
    survey.scale = out.scale;
    survey.convergence = out.convergence;
    survey.credit = out.credit;
    if (!survey.valid(error)) return false;

    // Pass 1: stream ground sheets across the total grid CRS extent for exact height range and u16 quantum.
    const double total_w_m = static_cast<double>(grid.count_x) * grid.cell;
    const double total_h_m = static_cast<double>(grid.count_z) * grid.cell;
    const core::Vec3d nw_crs = world_to_survey(survey, grid.origin_x, grid.origin_z);
    const core::Vec3d se_crs = world_to_survey(survey, grid.origin_x + total_w_m, grid.origin_z + total_h_m);
    const double grid_min_e = std::min(nw_crs.x, se_crs.x), grid_max_e = std::max(nw_crs.x, se_crs.x);
    const double grid_min_n = std::min(nw_crs.y, se_crs.y), grid_max_n = std::max(nw_crs.y, se_crs.y);

    double min_h = std::numeric_limits<double>::infinity(), max_h = -std::numeric_limits<double>::infinity();
    std::uint64_t valid_samples = 0;
    for (std::size_t si = 0; si < ground.size(); ++si) {
        if (options.progress && !options.progress("Scanning elevation range", si, ground.size())) { error = "cancelled"; return false; }
        const LoadedSheet& s = ground[si];
        const bool ok = s.kind == SurveySheetKind::GeoTiff
            ? s.tiff->scan_range(grid_min_e, grid_max_e, grid_min_n, grid_max_n, min_h, max_h, valid_samples, error)
            : s.xyz->scan_range(grid_min_e, grid_max_e, grid_min_n, grid_max_n, min_h, max_h, valid_samples, error);
        if (!ok) return false;
    }
    if (valid_samples == 0 || !std::isfinite(min_h) || !std::isfinite(max_h)) {
        error = "no valid elevation samples found inside the requested survey area";
        return false;
    }
    const double pad = std::max(1.0, 0.01 * (max_h - min_h));
    scene::WorldTerrain wt = doc.terrain();
    wt.set = true;
    wt.samples = out.tile_samples;
    wt.base = std::floor(min_h - pad);
    const double span = std::max(1.0, std::ceil(max_h + pad) - wt.base);
    wt.quantum = span / 65535.0;
    wt.survey = survey;
    if (wt.layers.empty()) wt.layers = {"meadow", "rock"};
    const bool starter = wt.layers.size() == 2 && wt.layers[0] == "meadow" && wt.layers[1] == "rock";
    if (!wt.valid(error)) return false;

    out.base = wt.base;
    out.quantum = wt.quantum;
    out.min_height = min_h;
    out.max_height = max_h;

    const unsigned workers = std::max(1u, std::min<unsigned>(options.workers != 0 ? options.workers : platform::usable_threads(), std::max(1u, grid.count_x)));
    out.workers = workers;

    const std::string world_dir = platform::join(project.folder(), entry->path);
    const std::string chunks_dir = platform::join(world_dir, "chunks");
    if (!platform::create_directories(chunks_dir)) { error = "cannot create " + chunks_dir; return false; }

    // Preview raster accumulated incrementally per chunk row (fixed ~4 MiB regardless of world size).
    const std::uint32_t total_samples_x = grid.count_x * (wt.samples - 1) + 1;
    const std::uint32_t total_samples_z = grid.count_z * (wt.samples - 1) + 1;
    const std::uint32_t prev_w = std::min(kPreviewMaxSide, total_samples_x);
    const std::uint32_t prev_h = std::min(kPreviewMaxSide, total_samples_z);
    std::vector<float> prev_heights(std::size_t{prev_w} * prev_h, std::numeric_limits<float>::quiet_NaN());

    // Gap and overlap accumulators.
    out.gaps.total_samples = std::uint64_t{total_samples_x} * total_samples_z;
    out.gaps.min_east = std::numeric_limits<double>::infinity();
    out.gaps.max_east = -std::numeric_limits<double>::infinity();
    out.gaps.min_north = std::numeric_limits<double>::infinity();
    out.gaps.max_north = -std::numeric_limits<double>::infinity();
    std::set<std::string> gap_chunks;
    std::map<std::pair<std::size_t, std::size_t>, SurveyOverlapIssue> overlap_map;

    const bool has_surface = !surface.empty();
    const std::uint32_t quads = wt.samples - 1;
    const std::uint32_t halo = has_surface ? static_cast<std::uint32_t>(std::clamp(std::ceil(48.0 / options.sample_m), 8.0, 64.0)) : 0u;
    std::vector<SurveyBuilding> all_buildings;

    // Pass 2: stream chunk-row by chunk-row so peak memory stays well under 2 GB even at 10x10 km @ 1 m.
    const double step_crs = options.sample_m / out.scale;
    const double ring_step_crs = ring_sample_m > 0.0 ? ring_sample_m / out.scale : step_crs;

    auto sample_ground_at = [&](const std::vector<std::vector<float>>& xyz_bands, std::uint32_t bw, std::uint32_t bh,
                                std::uint32_t bx, std::uint32_t bz, double wx, double wz, GeoTiffWorkerCache& cache,
                                double& h_out, std::vector<std::pair<std::size_t, double>>* ov, std::string& err) -> bool {
        const bool in_inner = wx >= -1e-6 && wx <= size_m + 1e-6 && wz >= -size_m - 1e-6 && wz <= 1e-6;
        if (in_inner || ring_m <= 0.0 || ring_sample_m <= options.sample_m * 1.01) {
            const core::Vec3d en = world_to_survey(survey, wx, wz);
            return eval_sheet_stack(ground, xyz_bands, bw, bh, bx, bz, en.x, en.y, step_crs, cache, h_out, ov, err);
        }
        // Coarser ring lattice aligned to world origin, bilinearly interpolated onto the chunk grid with smooth inner join.
        const double gx = wx / ring_sample_m, gz = wz / ring_sample_m;
        const double x0 = std::floor(gx) * ring_sample_m, z0 = std::floor(gz) * ring_sample_m;
        const double x1 = x0 + ring_sample_m, z1 = z0 + ring_sample_m;
        const double fx = (wx - x0) / ring_sample_m, fz = (wz - z0) / ring_sample_m;
        const double xs[2] = {x0, x1}, zs[2] = {z0, z1};
        double vals[4]{};
        for (int k = 0; k < 4; ++k) {
            const core::Vec3d en = world_to_survey(survey, xs[k & 1], zs[k >> 1]);
            if (!eval_sheet_stack(ground, xyz_bands, bw, bh, bx, bz, en.x, en.y, ring_step_crs, cache, vals[k], nullptr, err)) return false;
        }
        const double w[4] = {(1.0 - fx) * (1.0 - fz), fx * (1.0 - fz), (1.0 - fx) * fz, fx * fz};
        double sum = 0, wsum = 0;
        for (int k = 0; k < 4; ++k) if (std::isfinite(vals[k])) { sum += w[k] * vals[k]; wsum += w[k]; }
        const double coarse = wsum >= 0.5 ? (sum / wsum) : std::numeric_limits<double>::quiet_NaN();
        const double dist_inner = std::max({-wx, wx - size_m, -(wz + size_m), wz});
        if (dist_inner < ring_sample_m) {
            double fine = std::numeric_limits<double>::quiet_NaN();
            const core::Vec3d en = world_to_survey(survey, wx, wz);
            if (!eval_sheet_stack(ground, xyz_bands, bw, bh, bx, bz, en.x, en.y, step_crs, cache, fine, ov, err)) return false;
            if (std::isfinite(fine) && std::isfinite(coarse)) {
                const double t = smoothstep01(dist_inner / ring_sample_m);
                h_out = fine * (1.0 - t) + coarse * t;
                return true;
            }
            h_out = std::isfinite(fine) ? fine : coarse;
            return true;
        }
        h_out = coarse;
        return true;
    };

    // Keep row-level ground heights so border samples between row cz and cz+1 are bit-identical even with --fill-gaps.
    std::vector<float> prev_bottom_row;
    for (std::uint32_t cz = 0; cz < grid.count_z; ++cz) {
        if (options.progress && !options.progress("Building terrain chunks", cz, grid.count_z)) { error = "cancelled"; return false; }

        const std::uint32_t band_w = total_samples_x;
        const std::uint32_t top_halo = has_surface ? std::min(halo, cz * quads) : 0u;
        const std::uint32_t bot_halo = has_surface ? std::min(halo, (grid.count_z - 1 - cz) * quads) : 0u;
        const std::uint32_t band_h = wt.samples + top_halo + bot_halo;
        const double band_z0 = grid.origin_z + static_cast<double>(cz * quads - top_halo) * options.sample_m;
        const core::Vec3d band_nw = world_to_survey(survey, grid.origin_x, band_z0);
        const core::Vec3d band_se = world_to_survey(survey, grid.origin_x + static_cast<double>(band_w - 1) * options.sample_m,
                                                    band_z0 + static_cast<double>(band_h - 1) * options.sample_m);
        const double b_min_e = std::min(band_nw.x, band_se.x), b_max_e = std::max(band_nw.x, band_se.x);
        const double b_min_n = std::min(band_nw.y, band_se.y), b_max_n = std::max(band_nw.y, band_se.y);

        // Rasterize any XYZ sheets covering this chunk row once per row.
        std::vector<std::vector<float>> ground_xyz(ground.size()), surface_xyz(surface.size());
        for (std::size_t i = 0; i < ground.size(); ++i)
            if (ground[i].kind == SurveySheetKind::Xyz &&
                !ground[i].xyz->rasterize_band(b_min_e, b_max_e, b_min_n, b_max_n, band_w, band_h, band_nw.x, band_nw.y, step_crs, step_crs, ground_xyz[i], error))
                return false;
        for (std::size_t i = 0; i < surface.size(); ++i)
            if (surface[i].kind == SurveySheetKind::Xyz &&
                !surface[i].xyz->rasterize_band(b_min_e, b_max_e, b_min_n, b_max_n, band_w, band_h, band_nw.x, band_nw.y, step_crs, step_crs, surface_xyz[i], error))
                return false;

        std::vector<float> band_ground(std::size_t{band_w} * band_h, std::numeric_limits<float>::quiet_NaN());
        std::vector<float> band_chm;
        if (has_surface) band_chm.assign(std::size_t{band_w} * band_h, std::numeric_limits<float>::quiet_NaN());

        // Per-worker deterministic reduction state (merged in row order afterwards).
        struct RowWorkResult {
            std::uint64_t missing = 0;
            double gap_min_e = std::numeric_limits<double>::infinity(), gap_max_e = -std::numeric_limits<double>::infinity();
            double gap_min_n = std::numeric_limits<double>::infinity(), gap_max_n = -std::numeric_limits<double>::infinity();
            std::set<std::string> gap_chunks;
            std::map<std::pair<std::size_t, std::size_t>, SurveyOverlapIssue> overlaps;
            std::string error;
        };
        std::vector<RowWorkResult> wres(workers);
        std::atomic<std::uint32_t> next_bz{0};
        std::atomic<bool> failed{false};

        auto row_worker = [&](unsigned wi) {
            GeoTiffWorkerCache cache;
            std::vector<std::pair<std::size_t, double>> ov;
            RowWorkResult& wr = wres[wi];
            for (;;) {
                if (failed.load(std::memory_order_relaxed)) return;
                const std::uint32_t bz = next_bz.fetch_add(1, std::memory_order_relaxed);
                if (bz >= band_h) return;
                const bool in_core_row = (bz >= top_halo) && (bz < top_halo + wt.samples);
                const bool count_row = in_core_row && !(cz > 0 && bz == top_halo);
                const double wz = band_z0 + static_cast<double>(bz) * options.sample_m;
                for (std::uint32_t bx = 0; bx < band_w; ++bx) {
                    const double wx = grid.origin_x + static_cast<double>(bx) * options.sample_m;
                    double gh = std::numeric_limits<double>::quiet_NaN();
                    std::string err;
                    if (!sample_ground_at(ground_xyz, band_w, band_h, bx, bz, wx, wz, cache, gh, count_row ? &ov : nullptr, err)) {
                        wr.error = std::move(err);
                        failed.store(true, std::memory_order_relaxed);
                        return;
                    }
                    const std::size_t bi = std::size_t{bz} * band_w + bx;
                    if (std::isfinite(gh)) {
                        band_ground[bi] = static_cast<float>(gh);
                        if (count_row && ov.size() >= 2) {
                            for (std::size_t k = 1; k < ov.size(); ++k) {
                                const double diff = std::abs(ov[0].second - ov[k].second);
                                const auto pair_key = std::make_pair(std::min(ov[0].first, ov[k].first), std::max(ov[0].first, ov[k].first));
                                SurveyOverlapIssue& rec = wr.overlaps[pair_key];
                                if (rec.file_a.empty()) { rec.file_a = ground[pair_key.first].info().path; rec.file_b = ground[pair_key.second].info().path; }
                                ++rec.samples;
                                rec.max_diff_m = std::max(rec.max_diff_m, diff);
                            }
                        }
                    } else if (count_row) {
                        ++wr.missing;
                        const core::Vec3d en = world_to_survey(survey, wx, wz);
                        wr.gap_min_e = std::min(wr.gap_min_e, en.x);
                        wr.gap_max_e = std::max(wr.gap_max_e, en.x);
                        wr.gap_min_n = std::min(wr.gap_min_n, en.y);
                        wr.gap_max_n = std::max(wr.gap_max_n, en.y);
                        if (wr.gap_chunks.size() < 16) {
                            const std::uint32_t gcx = std::min(grid.count_x - 1, bx / quads);
                            wr.gap_chunks.insert(grid.key_of(gcx, cz));
                        }
                    }
                    if (has_surface && std::isfinite(gh)) {
                        const core::Vec3d en = world_to_survey(survey, wx, wz);
                        double sh = std::numeric_limits<double>::quiet_NaN();
                        if (!eval_sheet_stack(surface, surface_xyz, band_w, band_h, bx, bz, en.x, en.y, step_crs, cache, sh, nullptr, err)) {
                            wr.error = std::move(err);
                            failed.store(true, std::memory_order_relaxed);
                            return;
                        }
                        if (std::isfinite(sh)) band_chm[bi] = static_cast<float>(sh - gh);
                    }
                }
            }
        };

        if (workers <= 1) {
            row_worker(0);
        } else {
            std::vector<std::thread> threads;
            threads.reserve(workers);
            for (unsigned w = 0; w < workers; ++w) threads.emplace_back(row_worker, w);
            for (std::thread& th : threads) th.join();
        }
        for (const RowWorkResult& wr : wres) {
            if (!wr.error.empty()) { error = wr.error; return false; }
            out.gaps.missing_samples += wr.missing;
            out.gaps.min_east = std::min(out.gaps.min_east, wr.gap_min_e);
            out.gaps.max_east = std::max(out.gaps.max_east, wr.gap_max_e);
            out.gaps.min_north = std::min(out.gaps.min_north, wr.gap_min_n);
            out.gaps.max_north = std::max(out.gaps.max_north, wr.gap_max_n);
            for (const std::string& ck : wr.gap_chunks) if (gap_chunks.size() < 16) gap_chunks.insert(ck);
            for (const auto& [k, v] : wr.overlaps) {
                SurveyOverlapIssue& dst = overlap_map[k];
                if (dst.file_a.empty()) { dst.file_a = v.file_a; dst.file_b = v.file_b; }
                dst.samples += v.samples;
                dst.max_diff_m = std::max(dst.max_diff_m, v.max_diff_m);
            }
        }

        if (out.gaps.missing_samples > 0 && !options.fill_gaps) {
            out.gaps.first_chunks.assign(gap_chunks.begin(), gap_chunks.end());
            const double pct = 100.0 * static_cast<double>(out.gaps.missing_samples) / static_cast<double>(std::max<std::uint64_t>(1, out.gaps.total_samples));
            char msg[512];
            std::snprintf(msg, sizeof msg, "survey has %llu missing/no-data ground samples (%.2f%%) in east [%.2f, %.2f] north [%.2f, %.2f] (first chunk %s); pass --fill-gaps to interpolate",
                          static_cast<unsigned long long>(out.gaps.missing_samples), pct, out.gaps.min_east, out.gaps.max_east, out.gaps.min_north, out.gaps.max_north,
                          out.gaps.first_chunks.empty() ? "-" : out.gaps.first_chunks.front().c_str());
            error = msg;
            return false;
        }
        if (options.fill_gaps) {
            // Copy previous row's filled bottom seam into this row's top seam before filling so borders stay bit-equal.
            if (!prev_bottom_row.empty()) {
                for (std::uint32_t bx = 0; bx < band_w; ++bx)
                    if (std::isfinite(prev_bottom_row[bx])) band_ground[std::size_t{top_halo} * band_w + bx] = prev_bottom_row[bx];
            }
            fill_grid_gaps(band_ground, band_w, band_h, 0.5 * (min_h + max_h));
            out.gaps_filled = out.gaps.missing_samples > 0;
        }
        prev_bottom_row.assign(band_ground.begin() + static_cast<std::ptrdiff_t>(std::size_t{top_halo + quads} * band_w),
                               band_ground.begin() + static_cast<std::ptrdiff_t>(std::size_t{top_halo + quads + 1} * band_w));

        // Downsample this chunk row into the preview relief raster.
        for (std::uint32_t py = 0; py < prev_h; ++py) {
            const auto gz = static_cast<std::uint32_t>(std::uint64_t{py} * (total_samples_z - 1) / (prev_h - 1));
            if (gz < cz * quads || gz > (cz + 1) * quads) continue;
            const float* src_row = band_ground.data() + std::size_t{top_halo + gz - cz * quads} * band_w;
            for (std::uint32_t px = 0; px < prev_w; ++px) {
                const auto gx = static_cast<std::uint32_t>(std::uint64_t{px} * (band_w - 1) / (prev_w - 1));
                prev_heights[std::size_t{py} * prev_w + px] = src_row[gx];
            }
        }

        // Write chunks cx = 0..count_x-1 in parallel; collect trees and buildings per chunk in deterministic order.
        struct ChunkOut {
            std::uint64_t bytes = 0, tree_bytes = 0, tree_count = 0;
            std::vector<SurveyTreeSample> sample_trees;
            std::vector<SurveyBuilding> buildings;
            std::string error;
        };
        std::vector<ChunkOut> chunk_outs(grid.count_x);
        std::atomic<std::uint32_t> next_cx{0};
        failed.store(false, std::memory_order_relaxed);

        auto chunk_worker = [&]() {
            for (;;) {
                if (failed.load(std::memory_order_relaxed)) return;
                const std::uint32_t cx = next_cx.fetch_add(1, std::memory_order_relaxed);
                if (cx >= grid.count_x) return;
                ChunkOut& co = chunk_outs[cx];
                const std::string key = grid.key_of(cx, cz);
                const std::string cdir = platform::join(chunks_dir, key);
                if (!platform::create_directories(cdir)) { co.error = "cannot create " + cdir; failed.store(true); return; }
                const std::string cjson = platform::join(cdir, "chunk.json");
                if (!platform::exists(cjson)) {
                    scene::Document empty;
                    empty.set_kind(scene::DocumentKind::Chunk);
                    empty.set_name(key);
                    if (!platform::write_text(files.stage(cjson), core::json::write(empty.scene_json()) + "\n")) { co.error = "cannot write " + cjson; failed.store(true); return; }
                }

                // Quantise every sample to the world u16 grid so borders are bit-equal and off_grid == 0.
                std::vector<float> heights(std::size_t{wt.samples} * wt.samples);
                for (std::uint32_t rz = 0; rz < wt.samples; ++rz) {
                    const float* src = band_ground.data() + std::size_t{top_halo + rz} * band_w + std::size_t{cx} * quads;
                    for (std::uint32_t rx = 0; rx < wt.samples; ++rx) {
                        const std::uint16_t code = height_code(wt, src[rx]);
                        heights[std::size_t{rz} * wt.samples + rx] = code_height(wt, code);
                    }
                }
                scene::HeightsHead head;
                head.samples = wt.samples;
                head.spacing = static_cast<float>(grid.cell) / static_cast<float>(wt.samples - 1);
                head.corner[0] = grid.origin_x + static_cast<double>(cx) * grid.cell;
                head.corner[1] = 0.0;
                head.corner[2] = grid.origin_z + static_cast<double>(cz) * grid.cell;
                const std::string sid = std::string(world) + "/" + key + "/terrain";
                head.stable = core::xxh64(sid.data(), sid.size(), 0) | (std::uint64_t{1} << 62);
                const std::vector<std::uint8_t> hbytes = scene::heights_bytes(head, heights);
                const std::string hpath = platform::join(cdir, scene::kTerrainFile);
                if (!platform::write_file(files.stage(hpath), hbytes)) { co.error = "cannot write " + hpath; failed.store(true); return; }
                co.bytes = hbytes.size();
                // Replacing base heights drops any stale paint, blend, holes and sculpt layers on this chunk.
                for (const std::string_view stale : {scene::kPaintFile, scene::kBlendFile, scene::kHolesFile, kSculptFile})
                    files.discard(platform::join(cdir, stale));
                if (starter && !paint_survey(files, cdir, head, heights, co.bytes, co.error)) { failed.store(true); return; }
                if (!has_surface) files.discard(platform::join(cdir, scene::kSurveyTreesFile));

                if (has_surface) {
                    const std::uint32_t x_lo = cx * quads > halo ? cx * quads - halo : 0u;
                    const std::uint32_t x_hi = std::min(band_w - 1, (cx + 1) * quads + halo);
                    const std::uint32_t win_w = x_hi - x_lo + 1;
                    std::vector<float> win_chm(std::size_t{win_w} * band_h);
                    std::vector<float> win_g(std::size_t{win_w} * band_h);
                    for (std::uint32_t bz = 0; bz < band_h; ++bz) {
                        std::memcpy(win_chm.data() + std::size_t{bz} * win_w, band_chm.data() + std::size_t{bz} * band_w + x_lo, win_w * sizeof(float));
                        std::memcpy(win_g.data() + std::size_t{bz} * win_w, band_ground.data() + std::size_t{bz} * band_w + x_lo, win_w * sizeof(float));
                    }
                    detail::FeatureBandInput fin;
                    fin.chm = win_chm;
                    fin.ground = win_g;
                    fin.win_w = win_w;
                    fin.win_h = band_h;
                    fin.win_x0 = grid.origin_x + static_cast<double>(x_lo) * options.sample_m;
                    fin.win_z0 = band_z0;
                    fin.sample_m = options.sample_m;
                    fin.chunk_x0 = head.corner[0];
                    fin.chunk_z0 = head.corner[2];
                    fin.own_x0 = head.corner[0];
                    fin.own_x1 = head.corner[0] + grid.cell;
                    fin.own_z0 = head.corner[2];
                    fin.own_z1 = head.corner[2] + grid.cell;
                    fin.edge_x_max = (cx + 1 == grid.count_x);
                    fin.edge_z_max = (cz + 1 == grid.count_z);

                    std::vector<scene::SurveyTree> trees;
                    detail::extract_chunk_features(fin, trees, co.buildings);
                    const std::string tpath = platform::join(cdir, scene::kSurveyTreesFile);
                    if (!trees.empty()) {
                        const std::vector<std::uint8_t> tbytes = scene::survey_trees_bytes(trees);
                        if (!platform::write_file(files.stage(tpath), tbytes)) { co.error = "cannot write " + tpath; failed.store(true); return; }
                        co.tree_count = trees.size();
                        co.tree_bytes = tbytes.size();
                        for (std::size_t ti = 0; ti < trees.size() && co.sample_trees.size() < 20; ++ti) {
                            const scene::SurveyTree& t = trees[ti];
                            co.sample_trees.push_back(SurveyTreeSample{
                                key, head.corner[0] + static_cast<double>(t.local_x), head.corner[2] + static_cast<double>(t.local_z),
                                static_cast<double>(t.ground), static_cast<double>(t.ground) + static_cast<double>(t.height),
                                static_cast<double>(t.height), static_cast<double>(t.crown), static_cast<double>(t.confidence)});
                        }
                    } else files.discard(tpath);
                }
            }
        };

        if (workers <= 1) {
            chunk_worker();
        } else {
            std::vector<std::thread> threads;
            threads.reserve(workers);
            for (unsigned w = 0; w < workers; ++w) threads.emplace_back(chunk_worker);
            for (std::thread& th : threads) th.join();
        }
        for (ChunkOut& co : chunk_outs) {
            if (!co.error.empty()) { error = co.error; return false; }
            ++out.tiles;
            out.bytes += co.bytes;
            if (co.tree_count > 0) {
                ++out.tree_chunks;
                out.tree_count += co.tree_count;
                out.tree_bytes += co.tree_bytes;
                for (SurveyTreeSample& st : co.sample_trees)
                    if (out.tree_samples.size() < 20) out.tree_samples.push_back(std::move(st));
            }
            for (SurveyBuilding& b : co.buildings) all_buildings.push_back(std::move(b));
        }

        for (const LoadedSheet& s : ground) { if (s.kind == SurveySheetKind::GeoTiff) s.tiff->unload_pages(); else s.xyz->unload_pages(); }
        for (const LoadedSheet& s : surface) { if (s.kind == SurveySheetKind::GeoTiff) s.tiff->unload_pages(); else s.xyz->unload_pages(); }
    }

    out.gaps.first_chunks.assign(gap_chunks.begin(), gap_chunks.end());
    if (out.gaps.missing_samples == 0) { out.gaps.min_east = out.gaps.max_east = out.gaps.min_north = out.gaps.max_north = 0; }
    for (const auto& [_, ov] : overlap_map) {
        out.overlaps.push_back(ov);
        if (ov.max_diff_m > kOverlapDiffWarnM) {
            char wbuf[512];
            std::snprintf(wbuf, sizeof wbuf, "overlap between %s and %s differs by up to %.3f m (%llu samples)",
                          ov.file_a.c_str(), ov.file_b.c_str(), ov.max_diff_m, static_cast<unsigned long long>(ov.samples));
            out.warnings.emplace_back(wbuf);
        }
    }

    // Sort and write buildings JSON when --surface was given.
    if (has_surface) {
        std::sort(all_buildings.begin(), all_buildings.end(), [](const SurveyBuilding& a, const SurveyBuilding& b) {
            if (a.z != b.z) return a.z < b.z;
            if (a.x != b.x) return a.x < b.x;
            if (a.ridge != b.ridge) return a.ridge < b.ridge;
            return a.area < b.area;
        });
        out.building_count = all_buildings.size();
        out.buildings_file = options.buildings_out.empty() ? platform::join(world_dir, "survey/buildings.surveybuildings.json") : options.buildings_out;
        if (!write_survey_buildings(files.stage(out.buildings_file), survey, all_buildings, error)) return false;
    }

    // Render shaded-relief preview PNG with green tree circles and amber building outlines.
    out.preview_file = options.preview_out.empty() ? platform::join(world_dir, "survey/preview.png") : options.preview_out;
    {
        assets::Image img;
        img.width = prev_w;
        img.height = prev_h;
        img.format = assets::PixelFormat::RGBA8;
        img.srgb = true;
        img.channels = 4;
        img.pixels.assign(std::size_t{prev_w} * prev_h * 4u, 255);
        const double hspan = std::max(1.0, max_h - min_h);
        const double cell_px = total_w_m / static_cast<double>(prev_w - 1);
        for (std::uint32_t y = 0; y < prev_h; ++y) {
            for (std::uint32_t x = 0; x < prev_w; ++x) {
                const float hc = prev_heights[std::size_t{y} * prev_w + x];
                std::uint8_t* p = img.pixels.data() + (std::size_t{y} * prev_w + x) * 4u;
                if (!std::isfinite(hc)) { p[0] = 40; p[1] = 20; p[2] = 60; p[3] = 255; continue; }
                const float hl = x > 0 && std::isfinite(prev_heights[std::size_t{y} * prev_w + x - 1]) ? prev_heights[std::size_t{y} * prev_w + x - 1] : hc;
                const float hr = x + 1 < prev_w && std::isfinite(prev_heights[std::size_t{y} * prev_w + x + 1]) ? prev_heights[std::size_t{y} * prev_w + x + 1] : hc;
                const float hu = y > 0 && std::isfinite(prev_heights[std::size_t{y - 1} * prev_w + x]) ? prev_heights[std::size_t{y - 1} * prev_w + x] : hc;
                const float hd = y + 1 < prev_h && std::isfinite(prev_heights[std::size_t{y + 1} * prev_w + x]) ? prev_heights[std::size_t{y + 1} * prev_w + x] : hc;
                const double gx = static_cast<double>(hr - hl) / (2.0 * cell_px);
                const double gz = static_cast<double>(hd - hu) / (2.0 * cell_px);
                const double inv_len = 1.0 / std::sqrt(gx * gx + gz * gz + 1.0);
                const double shade = std::clamp(0.35 + 0.65 * std::max(0.0, (-gx * 0.55 - gz * 0.55 + 0.63) * inv_len), 0.15, 1.0);
                const double t = std::clamp((static_cast<double>(hc) - min_h) / hspan, 0.0, 1.0);
                const double r = std::lerp(0.30, 0.92, t) * shade;
                const double g = std::lerp(0.45, 0.92, t) * shade;
                const double b = std::lerp(0.23, 0.92, t) * shade;
                p[0] = static_cast<std::uint8_t>(std::clamp(r * 255.0, 0.0, 255.0));
                p[1] = static_cast<std::uint8_t>(std::clamp(g * 255.0, 0.0, 255.0));
                p[2] = static_cast<std::uint8_t>(std::clamp(b * 255.0, 0.0, 255.0));
                p[3] = 255;
            }
        }
        auto wx_to_px = [&](double wx) { return core::saturate_cast<int>(std::round((wx - grid.origin_x) / total_w_m * static_cast<double>(prev_w - 1))); };
        auto wz_to_py = [&](double wz) { return core::saturate_cast<int>(std::round((wz - grid.origin_z) / total_h_m * static_cast<double>(prev_h - 1))); };
        // Draw sampled trees from chunks onto preview (streaming chunk-by-chunk, bounded memory).
        if (has_surface) {
            for (std::uint32_t cz = 0; cz < grid.count_z; ++cz) {
                for (std::uint32_t cx = 0; cx < grid.count_x; ++cx) {
                    const std::string tpath = platform::join(platform::join(chunks_dir, grid.key_of(cx, cz)), scene::kSurveyTreesFile);
                    std::vector<std::uint8_t> tb;
                    std::vector<scene::SurveyTree> trees;
                    std::string terr;
                    const auto staged = files.staged(tpath);
                    if (staged.empty() || !platform::read_file(staged, tb) || !scene::check_survey_trees(tb, grid.cell, trees, terr)) continue;
                    const double ox = grid.origin_x + static_cast<double>(cx) * grid.cell;
                    const double oz = grid.origin_z + static_cast<double>(cz) * grid.cell;
                    for (const scene::SurveyTree& tr : trees) {
                        const int px = wx_to_px(ox + static_cast<double>(tr.local_x)), py = wz_to_py(oz + static_cast<double>(tr.local_z));
                        const int rad = core::saturate_cast<int>(std::round(0.5 * static_cast<double>(tr.crown) / total_w_m * static_cast<double>(prev_w)));
                        draw_circle_rgba(img.pixels, prev_w, prev_h, px, py, rad, 40, 200, 60);
                    }
                }
            }
            for (const SurveyBuilding& b : all_buildings) {
                for (std::size_t i = 0; i < b.outline.size(); ++i) {
                    const auto& a = b.outline[i];
                    const auto& c = b.outline[(i + 1) % b.outline.size()];
                    draw_line_rgba(img.pixels, prev_w, prev_h, wx_to_px(a[0]), wz_to_py(a[1]), wx_to_px(c[0]), wz_to_py(c[1]), 240, 140, 30);
                }
            }
        }
        const std::string parent(platform::parent_path(out.preview_file));
        if (!parent.empty() && !platform::create_directories(parent)) { error = "cannot create " + parent; return false; }
        const std::vector<std::uint8_t> png = assets::encode_png(img);
        if (!platform::write_file(files.stage(out.preview_file), png)) { error = "cannot write " + out.preview_file; return false; }
    }

    if (options.progress && !options.progress("Saving survey", 0, 1)) { error = "cancelled"; return false; }
    if (!files.publish(error)) return false;
    // Save world scene.json with updated grid and terrain.survey metadata.
    doc.set_grid(grid);
    doc.set_terrain(wt);
    std::vector<scene::Issue> save_issues;
    if (!project.save_document(world, doc, save_issues, error)) return false;
    files.commit();

    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    out.peak_rss_bytes = current_peak_rss_bytes();
    return true;
}

void fuzz_survey_input(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 2) return;
    const std::uint8_t mode = bytes[0] % 3u;
    const std::span<const std::uint8_t> payload = bytes.subspan(1);
    std::string error;
    if (mode == 0) {
        GeoTiffSheet sheet;
        if (sheet.open_memory(payload, "fuzz.tif", error)) {
            GeoTiffWorkerCache cache;
            double v = 0;
            (void)sheet.sample_pixel(0, 0, cache, v, error);
            const SurveySheetInfo& info = sheet.info();
            const double mid_e = 0.5 * (info.min_east + info.max_east);
            const double mid_n = 0.5 * (info.min_north + info.max_north);
            (void)sheet.sample_crs(mid_e, mid_n, std::max(info.pixel_scale_x, 1.0), cache, v, error);
        }
    } else if (mode == 1) {
        XyzSheet sheet;
        if (sheet.open_memory(payload, "fuzz.xyz", error)) {
            std::vector<float> band;
            const SurveySheetInfo& info = sheet.info();
            (void)sheet.rasterize_band(info.min_east, info.max_east, info.min_north, info.max_north,
                                       8, 8, info.min_east, info.max_north, std::max(info.pixel_scale_x, 1.0), std::max(info.pixel_scale_y, 1.0), band, error);
        }
    } else {
        std::vector<scene::SurveyTree> trees;
        (void)scene::check_survey_trees(payload, 512.0, trees, error);
    }
}

}  // namespace jage::terrain
