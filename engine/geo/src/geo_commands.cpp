#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/geo/geo.hpp"

namespace jage::geo {
namespace g = core::geo;
namespace {

constexpr const char* kUsage =
    "geo convert <lat> <lon> [height]            geodetic to ECEF, the tile and its frame\n"
    "geo convert --ecef <x> <y> <z>              ECEF to geodetic\n"
    "geo local <lat0> <lon0> <h0> <lat> <lon> <h> a point in the level frame at point 0: ENU and engine axes\n"
    "geo inverse <lat1> <lon1> <lat2> <lon2>     geodesic and rhumb line between two points\n"
    "geo direct <lat> <lon> <azimuth> <distance> [--rhumb]\n"
    "geo horizon <height> [<target height>] [--k <k> | --gradient <N/km>]\n"
    "geo los <lat1> <lon1> <h1> <lat2> <lon2> <h2> [--k <k>]\n"
    "geo tile <lat> <lon> [--rows <n>]\n"
    "geo test-set <GeodTest.dat[.gz]>             Karney's geodesic test set: the worst errors\n"
    "geo origin [--flat] [--steps <n>] [--separation <m>]  the floating-origin measurement of the test-scene probe";

int fail(const std::string& message) {
    core::emit(core::Severity::Error, "geo", message);
    return 2;
}

// a number in the engine's locale-independent JSON syntax
bool number(std::string_view s, double& out) {
    core::json::Value v;
    core::json::ParseError e;
    if (s.empty() || !core::json::parse(s, v, e) || !v.is_number()) return false;
    out = v.as_double();
    return true;
}

// positional numbers and --name value options
struct Args {
    std::vector<double> nums;
    std::vector<std::pair<std::string_view, std::string_view>> opts;
    std::vector<std::string_view> flags;
    std::string error;
    [[nodiscard]] const std::string_view* opt(std::string_view name) const {
        for (const auto& [k, v] : opts) if (k == name) return &v;
        return nullptr;
    }
    [[nodiscard]] bool flag(std::string_view name) const {
        for (std::string_view f : flags) if (f == name) return true;
        return false;
    }
};
Args parse(std::span<const std::string_view> args, std::initializer_list<std::string_view> valued) {
    Args a;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view s = args[i];
        if (s.starts_with("--")) {
            bool takes = false;
            for (std::string_view v : valued) takes = takes || v == s;
            if (takes) {
                if (i + 1 >= args.size()) { a.error = std::string(s) + " needs a value"; return a; }
                a.opts.emplace_back(s, args[++i]);
            } else {
                a.flags.push_back(s);
            }
            continue;
        }
        double d = 0;
        if (!number(s, d)) { a.error = "not a number: " + std::string(s); return a; }
        a.nums.push_back(d);
    }
    return a;
}

bool latitude_ok(double lat) { return lat >= -90 && lat <= 90; }

void print_geodetic(const char* label, const g::Geodetic& p) { std::printf("%s %.12f %.12f %.6f\n", label, p.lat, p.lon, p.height); }
void print_vec(const char* label, const core::Vec3d& v) { std::printf("%s %.6f %.6f %.6f\n", label, v.x, v.y, v.z); }

int cmd_convert(const Args& a) {
    if (a.flag("--ecef")) {
        if (a.nums.size() != 3) return fail("geo convert --ecef <x> <y> <z>");
        const core::Vec3d e{a.nums[0], a.nums[1], a.nums[2]};
        print_vec("ecef", e);
        print_geodetic("geodetic", g::to_geodetic(e));
        return 0;
    }
    if (a.nums.size() < 2 || a.nums.size() > 3 || !latitude_ok(a.nums[0])) return fail("geo convert <lat -90..90> <lon> [height]");
    const g::Geodetic p{a.nums[0], a.nums[1], a.nums.size() > 2 ? a.nums[2] : 0};
    print_geodetic("geodetic", p);
    print_vec("ecef", g::to_ecef(p));
    const g::TileGrid grid;
    const g::TileKey k = g::tile_of(grid, p.lat, p.lon);
    std::printf("tile %d %d (%u rows)\n", k.row, k.col, grid.rows);
    const g::LocalFrame f = g::enu_frame(p);
    print_vec("east", {f.enu.m[0], f.enu.m[1], f.enu.m[2]});
    print_vec("north", {f.enu.m[3], f.enu.m[4], f.enu.m[5]});
    print_vec("up", {f.enu.m[6], f.enu.m[7], f.enu.m[8]});
    std::printf("radii meridional %.6f prime-vertical %.6f gaussian %.6f\n", g::meridional_radius(p.lat), g::prime_vertical_radius(p.lat), g::gaussian_radius(p.lat));
    return 0;
}

int cmd_local(const Args& a) {
    if (a.nums.size() != 6 || !latitude_ok(a.nums[0]) || !latitude_ok(a.nums[3])) return fail("geo local <lat0> <lon0> <h0> <lat> <lon> <h>");
    const g::LocalFrame f = g::enu_frame({a.nums[0], a.nums[1], a.nums[2]});
    const core::Vec3d e = g::to_ecef({a.nums[3], a.nums[4], a.nums[5]});
    print_vec("enu", g::to_enu(f, e));
    print_vec("engine", g::to_local(f, e));
    return 0;
}

int cmd_inverse(const Args& a) {
    if (a.nums.size() != 4 || !latitude_ok(a.nums[0]) || !latitude_ok(a.nums[2])) return fail("geo inverse <lat1> <lon1> <lat2> <lon2>");
    const g::GeodesicInverse gi = g::geodesic_inverse(a.nums[0], a.nums[1], a.nums[2], a.nums[3]);
    std::printf("geodesic distance %.9f m azimuth1 %.12f azimuth2 %.12f arc %.12f reduced-length %.9f\n", gi.s12, gi.azi1, gi.azi2, gi.a12, gi.m12);
    const g::RhumbInverse ri = g::rhumb_inverse(a.nums[0], a.nums[1], a.nums[2], a.nums[3]);
    std::printf("rhumb distance %.9f m azimuth %.12f\n", ri.s12, ri.azi12);
    return 0;
}

int cmd_direct(const Args& a) {
    if (a.nums.size() != 4 || !latitude_ok(a.nums[0])) return fail("geo direct <lat> <lon> <azimuth> <distance> [--rhumb]");
    if (a.flag("--rhumb")) {
        const g::RhumbDirect r = g::rhumb_direct(a.nums[0], a.nums[1], a.nums[2], a.nums[3]);
        std::printf("rhumb %.12f %.12f%s\n", r.lat2, r.lon2, r.reaches_pole ? " (reaches the pole first)" : "");
        return 0;
    }
    const g::GeodesicDirect d = g::geodesic_direct(a.nums[0], a.nums[1], a.nums[2], a.nums[3]);
    std::printf("geodesic %.12f %.12f azimuth2 %.12f arc %.12f reduced-length %.9f\n", d.lat2, d.lon2, d.azi2, d.a12, d.m12);
    return 0;
}

bool refraction(const Args& a, double& k) {
    k = g::kStandardRefraction;
    if (const std::string_view* v = a.opt("--k")) return number(*v, k) && k > 0;
    if (const std::string_view* v = a.opt("--gradient")) {
        double grad = 0;
        if (!number(*v, grad)) return false;
        k = g::refraction_k(grad);
        return k > 0;
    }
    return true;
}

int cmd_horizon(const Args& a) {
    double k = 0;
    if (a.nums.empty() || a.nums.size() > 2 || !refraction(a, k)) return fail("geo horizon <height> [<target height>] [--k <k> | --gradient <N/km>]");
    const double h = a.nums[0];
    std::printf("k %.9f effective-radius %.3f m\n", k, g::effective_radius(g::mean_radius(), k));
    std::printf("horizon %.3f m dip %.9f deg\n", g::horizon_distance(h, k), g::horizon_dip(h, k));
    if (a.nums.size() == 2) std::printf("radar-horizon %.3f m\n", g::radar_horizon(h, a.nums[1], k));
    return 0;
}

int cmd_los(const Args& a) {
    double k = 0;
    if (a.nums.size() != 6 || !refraction(a, k) || !latitude_ok(a.nums[0]) || !latitude_ok(a.nums[3]))
        return fail("geo los <lat1> <lon1> <h1> <lat2> <lon2> <h2> [--k <k>]");
    const g::LineOfSight l = g::line_of_sight({a.nums[0], a.nums[1], a.nums[2]}, {a.nums[3], a.nums[4], a.nums[5]}, k);
    std::printf("%s distance %.3f m horizon %.3f m clearance %.3f m effective-radius %.3f m\n", l.visible ? "visible" : "blocked", l.distance, l.horizon, l.clearance, l.radius);
    return 0;
}

int cmd_tile(const Args& a) {
    g::TileGrid grid;
    if (const std::string_view* v = a.opt("--rows")) {
        double rows = 0;
        if (!number(*v, rows) || rows < 1 || rows > 1073741824 || rows != static_cast<double>(static_cast<std::uint32_t>(rows))) return fail("geo tile: --rows 1 to 2^30");
        grid.rows = static_cast<std::uint32_t>(rows);
    }
    if (a.nums.size() != 2 || !latitude_ok(a.nums[0])) return fail("geo tile <lat> <lon> [--rows <n>]");
    const g::TileKey k = g::tile_of(grid, a.nums[0], a.nums[1]);
    const g::TileBounds b = g::tile_bounds(grid, k);
    const g::Geodetic c = g::tile_center(grid, k);
    const g::LocalFrame f = g::tile_frame(grid, k);
    std::printf("tile %d %d of %d columns\n", k.row, k.col, g::tile_columns(grid, k.row));
    std::printf("bounds lat %.12f %.12f lon %.12f %.12f\n", b.lat0, b.lat1, b.lon0, b.lon1);
    print_geodetic("centre", c);
    print_vec("local", g::to_local(f, g::to_ecef({a.nums[0], a.nums[1], 0})));
    return 0;
}

int cmd_test_set(std::span<const std::string_view> args) {
    if (args.size() != 1) return fail("geo test-set <GeodTest.dat[.gz]>");
    std::string text, error;
    if (!read_test_set(args[0], text, error)) return fail("geo test-set: " + error);
    const TestSetResult r = run_test_set(text);
    if (!r.error.empty()) return fail("geo test-set: " + r.error);
    std::printf("lines %zu\ninverse distance %.3e m\ninverse azimuth %.3e m\ndirect %.3e m\ndirect backwards %.3e m\nworst %.3e m at line %zu\n", r.lines, r.inverse_distance,
                r.inverse_azimuth, r.direct, r.direct_back, r.worst(), r.worst_line);
    return r.worst() < 15e-9 ? 0 : 1;  // Karney (2013): errors below 15 nm on WGS84
}

int cmd_origin(const Args& a) {
    double steps = 600, separation = 200000;
    if (const std::string_view* v = a.opt("--steps"); v != nullptr && (!number(*v, steps) || steps < 4 || steps > 1e7)) return fail("geo origin: --steps 4 to 10^7");
    if (const std::string_view* v = a.opt("--separation"); v != nullptr && (!number(*v, separation) || separation < 0 || separation > 2e7)) return fail("geo origin: --separation 0 to 2e7 m");
    const OriginProbeResult r = measure_floating_origin(static_cast<std::uint64_t>(steps), separation, a.flag("--flat"));
    std::printf("steps %llu separation %.3f m\n", static_cast<unsigned long long>(r.steps), r.separation);
    std::printf("far ship, origin on the near ship: worst error %.3e m\n", r.far_error_fixed);
    std::printf("far ship, origin shifted at step %llu (%llu shifts, %llu listener calls): worst error %.3e m, camera-relative %.3e m, per-step motion %.3e m, rotation %.3e rad\n",
                static_cast<unsigned long long>(r.shift_step), static_cast<unsigned long long>(r.shifts), static_cast<unsigned long long>(r.listener_calls), r.far_error_floating,
                r.camera_relative, r.step_error, r.rotation_error);
    std::printf("simulation state identical without the floating origin and with other shift steps: %s\n%s\n", r.simulation_identical ? "yes" : "no", r.passed() ? "pass" : "FAIL");
    return r.passed() ? 0 : 1;
}

int cmd_geo(std::span<const std::string_view> args) {
    if (args.empty()) return fail(std::string("geo: an action\n") + kUsage);
    const std::string_view action = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (action == "test-set") return cmd_test_set(rest);
    const Args a = parse(rest, {"--k", "--gradient", "--rows", "--steps", "--separation"});
    if (!a.error.empty()) return fail("geo " + std::string(action) + ": " + a.error);
    if (action == "convert") return cmd_convert(a);
    if (action == "local") return cmd_local(a);
    if (action == "inverse") return cmd_inverse(a);
    if (action == "direct") return cmd_direct(a);
    if (action == "horizon") return cmd_horizon(a);
    if (action == "los") return cmd_los(a);
    if (action == "tile") return cmd_tile(a);
    if (action == "origin") return cmd_origin(a);
    return fail("geo: unknown action " + std::string(action) + "\n" + kUsage);
}

}  // namespace
}  // namespace jage::geo

JAGE_COMMAND("geo", "geo",
             "geodesy on WGS84: geodetic and ECEF, level frames, geodesics and rhumb lines, horizon and radar horizon with refraction, line of sight, tiles, Karney's test set, the floating-origin measurement",
             "convert <lat> <lon> [h] | convert --ecef <x> <y> <z> | local <lat0> <lon0> <h0> <lat> <lon> <h> | inverse <lat1> <lon1> <lat2> <lon2> | direct <lat> <lon> <azimuth> <distance> [--rhumb] | horizon <h> [<target h>] [--k <k> | --gradient <N/km>] | los <lat1> <lon1> <h1> <lat2> <lon2> <h2> [--k <k>] | tile <lat> <lon> [--rows <n>] | test-set <file> | origin [--flat] [--steps <n>] [--separation <m>]",
             &jage::geo::cmd_geo, None,
             {.values = "k gradient rows steps separation", .flags = "rhumb flat", .group = {"ecef", 3, 0}});
