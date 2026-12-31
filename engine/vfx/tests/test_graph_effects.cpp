// The VFX graph test effects, their textures, the jage vfxgraph command line and the CPU form's culling box (manual 49, "Test effects").
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/test_effects.hpp"
#include "jage/vfx/graph_compile.hpp"
#include "jage/vfx/graph_run.hpp"
#include "jage/vfx/graph_tools.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/vfx.hpp"

namespace v = jage::vfx;
namespace g = jage::vfx::graph;
namespace sc = jage::schema;
using jage::core::json::Value;
using jage::ecs::Entity;

namespace {

std::uint64_t g_id = 0x5f4678b0000000ull;

// One test effect played headless on the CPU form; the records of each system after `seconds`.
struct Played {
    std::map<std::string, std::vector<v::ExpandRecord>> records;  // by system name, its first output's
    std::map<std::string, std::uint32_t> alive;
    std::shared_ptr<const v::BoundGraph> bound;
};
Played play(std::string_view name, float seconds, sc::Vec3 at = {0, 0, 0}, float yaw = 0, std::vector<std::pair<std::string, std::vector<double>>> sets = {}, const std::string& row = {}) {
    Played out;
    g::Graph graph;
    std::string error;
    JAGE_CHECK(g::test_effect(name, graph, error));
    if (!jage::jobs::started()) jage::jobs::start();
    jage::ecs::World w;
    v::link_vfx_components();
    jage::scene::link_builtin_components();
    const std::uint64_t id = g_id++;
    out.bound = v::bind_graph(id, graph);
    JAGE_CHECK(out.bound->ok);
    const Entity e = w.create<jage::scene::Transform, v::ParticleGraph>();
    w.get<jage::scene::Transform>(e)->position = at;
    w.get<jage::scene::Transform>(e)->rotation = v::euler_degrees({0, yaw, 0});
    v::ParticleGraph& pg = *w.get<v::ParticleGraph>(e);
    pg.asset.id = id;
    pg.auto_random_seed = false;
    pg.seed = 7;
    for (const auto& [prop, numbers] : sets) JAGE_CHECK(v::set_graph_property(w, e, prop, numbers, &error));
    v::System& sys = v::system_for(w);
    if (!row.empty()) sys.set_budget(v::budget_for(row));
    jage::scene::TransformSystem t;
    for (float s = 0; s < seconds; s += 1.0f / 60) {
        (void)t.update(w);
        sys.update(1.0f / 60, 1);
    }
    for (const v::GraphCpuDraw& d : v::graph_cpu_draws(sys)) {
        if (d.records == nullptr || d.output != 0) continue;
        auto& list = out.records[out.bound->program.systems[d.system].name];
        list.insert(list.end(), d.records->records.begin(), d.records->records.end());
    }
    const auto* st = w.get_read<v::ParticleGraphState>(e);
    for (std::size_t i = 0; st != nullptr && i < st->systems.size(); ++i) out.alive[out.bound->program.systems[i].name] = st->systems[i].alive;
    v::release_system(w);
    v::unbind_graph(id);
    return out;
}

double mean(const std::vector<v::ExpandRecord>& r, int which, int k) {
    if (r.empty()) return 0;
    double s = 0;
    for (const v::ExpandRecord& x : r) s += static_cast<double>(which == 0 ? x.a[k] : which == 1 ? x.b[k] : x.c[k]);
    return s / static_cast<double>(r.size());
}
double d(float x) { return static_cast<double>(x); }

std::string text_of(const std::string& path) {
    std::string t;
    return jage::platform::read_text(path, t) ? t : std::string();
}

}  // namespace

// Acceptance (line 1): the four effects are authored through the edit operations alone and compile on every budget row.
JAGE_TEST(graph_effects, every_test_effect_is_a_batch_of_edit_operations_and_compiles_on_every_row) {
    std::vector<std::string_view> ops;
    for (const g::EditOp& op : g::edit_ops()) ops.push_back(op.name);
    JAGE_CHECK(g::test_effects().size() == 4);
    for (const std::string_view name : g::test_effects()) {
        Value batch;
        JAGE_CHECK(g::test_effect_ops(name, batch));
        JAGE_CHECK(batch.as_object().size() == 2 && batch.find("op")->as_string() == "batch");
        for (const Value& op : batch.find("ops")->as_array()) JAGE_CHECK(std::find(ops.begin(), ops.end(), op.find("op")->as_string()) != ops.end());
        g::Graph graph;
        std::string error;
        JAGE_CHECK(g::test_effect(name, graph, error));
        for (const char* row : {"desktop", "low", "mobile", "web"}) {
            g::ValidateOptions vo;
            vo.profile = row;
            const std::vector<g::Issue> issues = g::validate(graph, vo);
            for (const g::Issue& i : issues) if (i.kind != g::IssueKind::Warning) std::printf("    %.*s %s %s: %s\n", static_cast<int>(name.size()), name.data(), row, i.node.c_str(), i.message.c_str());
            JAGE_CHECK(!g::has_errors(issues));
            g::CompileOptions co;
            co.profile = row;
            g::Program p;
            JAGE_CHECK(g::compile(graph, co, p));
            for (const g::SystemProgram& s : p.systems) JAGE_CHECK(!s.immortal && s.max_lifetime > 0 && s.max_lifetime <= 6.5);
        }
        std::printf("    %.*s: %zu operations, %zu nodes\n", static_cast<int>(name.size()), name.data(), batch.find("ops")->as_array().size(), graph.nodes.size());
    }
    Value none;
    JAGE_CHECK(!g::test_effect_ops("test-rain", none));
}

// Each effect exposes the same few parameters to the Inspector and C#, and they reach the particles.
JAGE_TEST(graph_effects, each_effect_exposes_rate_size_color_wind_and_strength) {
    const std::vector<std::pair<std::string, g::PropertyType>> want = {{"Rate", g::PropertyType::Float}, {"Size", g::PropertyType::Float}, {"Color", g::PropertyType::Color},
                                                                       {"Wind", g::PropertyType::Vector3}, {"Strength", g::PropertyType::Float}};
    for (const std::string_view name : g::test_effects()) {
        g::Graph graph;
        std::string error;
        JAGE_CHECK(g::test_effect(name, graph, error));
        JAGE_CHECK(graph.properties.size() == want.size());
        for (std::size_t i = 0; i < want.size() && i < graph.properties.size(); ++i)
            JAGE_CHECK(graph.properties[i].name == want[i].first && graph.properties[i].type == want[i].second && graph.properties[i].exposed);
    }
    // Rate 0 spawns no flames; Size 2 doubles the flames; Strength 1.5 throws the water further
    const Played fire = play("test-fire", 1.5f), none = play("test-fire", 1.5f, {}, 0, {{"Rate", {0}}}), big = play("test-fire", 1.5f, {}, 0, {{"Size", {2}}});
    std::printf("    flames alive %u, at Rate 0 %u; mean width %.3f, at Size 2 %.3f\n", fire.alive.at("flames"), none.alive.at("flames"), mean(fire.records.at("flames"), 1, 0), mean(big.records.at("flames"), 1, 0));
    JAGE_CHECK(fire.alive.at("flames") > 20 && none.alive.at("flames") == 0);
    JAGE_CHECK(mean(big.records.at("flames"), 1, 0) > 1.6 * mean(fire.records.at("flames"), 1, 0));
    auto reach = [](const Played& p) { float z = 0; for (const v::ExpandRecord& r : p.records.at("jet")) z = std::max(z, r.a[2]); return z; };
    const Played jet = play("test-water-jet", 2, {0, 1.1f, 0}), strong = play("test-water-jet", 2, {0, 1.1f, 0}, 0, {{"Strength", {1.5}}});
    std::printf("    the jet reaches %.2f m, at Strength 1.5 %.2f m\n", d(reach(jet)), d(reach(strong)));
    JAGE_CHECK(reach(strong) > reach(jet) + 1.5f);
    // a wind of 3 m/s along x carries the smoke that way
    const Played calm = play("test-smoke", 4, {}, 0, {{"Wind", {0, 0, 0}}}), windy = play("test-smoke", 4, {}, 0, {{"Wind", {3, 0, 0}}});
    std::printf("    smoke mean x %.2f calm, %.2f in wind\n", mean(calm.records.at("smoke"), 0, 0), mean(windy.records.at("smoke"), 0, 0));
    JAGE_CHECK(mean(windy.records.at("smoke"), 0, 0) > mean(calm.records.at("smoke"), 0, 0) + 1);
}

// Fire and smoke rise, the smoke spreads as it rises, the jet arcs onto the ground plane and splashes, sparks fall and die young.
JAGE_TEST(graph_effects, fire_and_smoke_rise_the_jet_arcs_and_splashes_and_sparks_fall) {
    const Played fire = play("test-fire", 3);
    const std::vector<v::ExpandRecord>& flames = fire.records.at("flames");
    float top = 0;
    for (const v::ExpandRecord& r : flames) top = std::max(top, r.a[1]);
    std::printf("    flames: %zu, mean height %.2f m rising %.2f m/s, the highest %.2f m; embers %u\n", flames.size(), mean(flames, 0, 1), mean(flames, 2, 1), d(top), fire.alive.at("embers"));
    JAGE_CHECK(mean(flames, 2, 1) > 0.5 && top > 0.8f && top < 4 && fire.alive.at("embers") > 0 && fire.alive.at("glow") > 0);
    const Played smoke = play("test-smoke", 6);
    std::vector<v::ExpandRecord> puffs = smoke.records.at("smoke");
    std::sort(puffs.begin(), puffs.end(), [](const v::ExpandRecord& a, const v::ExpandRecord& b) { return a.a[1] < b.a[1]; });
    const std::vector<v::ExpandRecord> low(puffs.begin(), puffs.begin() + static_cast<std::ptrdiff_t>(puffs.size() / 2)), high(puffs.begin() + static_cast<std::ptrdiff_t>(puffs.size() / 2), puffs.end());
    std::printf("    smoke: %zu puffs, the highest %.2f m; the lower half %.2f m wide, the upper %.2f m\n", puffs.size(), puffs.empty() ? 0.0 : d(puffs.back().a[1]), mean(low, 1, 0), mean(high, 1, 0));
    JAGE_CHECK(puffs.size() > 40 && puffs.back().a[1] > 3 && mean(high, 1, 0) > 1.5 * mean(low, 1, 0));
    const Played jet = play("test-water-jet", 2, {0, 1.1f, 0});
    float lowest = 10;
    for (const v::ExpandRecord& r : jet.records.at("jet")) lowest = std::min(lowest, r.a[1]);
    std::printf("    jet: %zu droplets, the lowest at %.3f m; spray %u, mist %u\n", jet.records.at("jet").size(), d(lowest), jet.alive.at("spray"), jet.alive.at("mist"));
    JAGE_CHECK(jet.records.at("jet").size() > 300 && lowest > -0.05f && jet.alive.at("spray") > 50 && jet.alive.at("mist") > 20);
    const Played sparks = play("test-sparks", 2);
    const std::vector<v::ExpandRecord>& s = sparks.records.at("sparks");
    std::size_t falling = 0, streaks = 0;
    for (const v::ExpandRecord& r : s) {
        if (r.c[1] < 0) ++falling;
        if (r.b[1] >= 1.9f * r.b[0]) ++streaks;
    }
    double longest = 0;
    for (const g::SystemProgram& sp : sparks.bound->program.systems) longest = std::max(longest, sp.max_lifetime);
    std::printf("    sparks: %zu, %zu falling, %zu stretched along their flight, lifetime at most %.2f s\n", s.size(), falling, streaks, longest);
    JAGE_CHECK(s.size() > 10 && falling > 0 && streaks == s.size() && longest <= 1);
}

// The low row (tiers low and deck) thins every effect: fewer slots, the secondary systems off. Bug: spawn_scale truncated each spawn of a
// constant rate (one a frame times 0.6 is none), so the smoke spawned nothing on low and the flames none; the fraction now carries.
JAGE_TEST(graph_effects, the_low_row_thins_every_effect) {
    for (const std::string_view name : g::test_effects()) {
        const Played desktop = play(name, 3), low = play(name, 3, {}, 0, {}, "low");
        std::uint32_t a = 0, b = 0;
        for (const auto& [sys, n] : desktop.alive) a += n;
        for (const auto& [sys, n] : low.alive) b += n;
        std::printf("    %.*s: %u particles on desktop, %u on low\n", static_cast<int>(name.size()), name.data(), a, b);
        JAGE_CHECK(b < a && b * 4 > a);
    }
    JAGE_CHECK(play("test-fire", 2, {}, 0, {}, "low").alive.at("embers") == 0);
    JAGE_CHECK(play("test-water-jet", 2, {0, 1.1f, 0}, 0, {}, "low").alive.at("mist") == 0);
}

// The textures are flipbooks and sprites made by arithmetic: transparent borders per frame, every frame drawn, data maps linear.
JAGE_TEST(graph_effects, the_textures_are_looping_flipbooks_with_clear_borders) {
    for (const std::string_view path : g::test_textures()) {
        jage::assets::Image img;
        JAGE_CHECK(g::test_texture(path, img));
        const bool normal = path.find("normal") != std::string_view::npos;
        const bool neg_map = path.find("-neg") != std::string_view::npos;
        const bool linear = normal || neg_map || path.find("-pos") != std::string_view::npos;
        JAGE_CHECK(img.srgb != linear && img.pixels.size() == static_cast<std::size_t>(img.width) * img.height * 4);
        if (normal || neg_map) continue;
        const std::uint32_t frames = img.width == 512 ? 4 : 1, side = img.width / frames;
        for (std::uint32_t f = 0; f < frames * frames; ++f) {
            std::uint32_t border = 0, drawn = 0;
            for (std::uint32_t y = 0; y < side; ++y)
                for (std::uint32_t x = 0; x < side; ++x) {
                    const std::uint8_t alpha = img.pixels[((static_cast<std::size_t>((f / frames) * side + y)) * img.width + (f % frames) * side + x) * 4 + 3];
                    if ((x == 0 || y == 0 || x + 1 == side || y + 1 == side) && alpha != 0) ++border;
                    if (alpha > 128) ++drawn;
                }
            JAGE_CHECK(border == 0 && drawn > side * side / 50);
        }
    }
    // six-way smoke lightmaps: physical energy calibration (6-channel mean 0.2..0.3), irregular wispy silhouette, directional relief, evolution
    jage::assets::Image pos, neg;
    JAGE_CHECK(g::test_texture("textures/smoke-flipbook-pos.png", pos) && g::test_texture("textures/smoke-flipbook-neg.png", neg));
    const std::uint32_t side = pos.width / 4;
    double opp_diff_sum = 0;
    for (std::uint32_t f = 0; f < 16; ++f) {
        const std::uint32_t ox = (f % 4) * side, oy = (f / 4) * side;
        const std::uint32_t opp = (f + 8) % 16, oox = (opp % 4) * side, ooy = (opp / 4) * side;
        double right_px = 0, right_nx = 0, left_px = 0, left_nx = 0;
        double top_py = 0, top_ny = 0, bot_py = 0, bot_ny = 0;
        double core_pz = 0, core_nz = 0;
        double weighted_sum = 0, alpha_sum = 0;
        std::uint32_t cov_count = 0;
        std::array<double, 36> max_r{};
        std::array<bool, 36> has_r{};
        for (std::uint32_t y = 0; y < side; ++y)
            for (std::uint32_t x = 0; x < side; ++x) {
                const std::size_t off = (static_cast<std::size_t>(oy + y) * pos.width + (ox + x)) * 4;
                const std::size_t ooff = (static_cast<std::size_t>(ooy + y) * pos.width + (oox + x)) * 4;
                const double a = static_cast<double>(pos.pixels[off + 3]) / 255.0;
                const double oa = static_cast<double>(pos.pixels[ooff + 3]) / 255.0;
                opp_diff_sum += std::fabs(a - oa);
                if (a > 0.02) ++cov_count;
                if (a > 0.30) {
                    const double gx = (static_cast<double>(x) + 0.5) / static_cast<double>(side) * 2.0 - 1.0;
                    const double gy = (static_cast<double>(y) + 0.5) / static_cast<double>(side) * 2.0 - 1.0;
                    const double ang = std::atan2(gy, gx);
                    const std::size_t bin = static_cast<std::size_t>(std::floor((ang + 3.14159265358979323846) / (6.28318530717958647692) * 36.0)) % 36u;
                    const double r = std::sqrt(gx * gx + gy * gy);
                    if (!has_r[bin] || r > max_r[bin]) { max_r[bin] = r; has_r[bin] = true; }
                }
                const double px = pos.pixels[off] / 255.0, py = pos.pixels[off + 1] / 255.0, pz = pos.pixels[off + 2] / 255.0;
                const double nx = neg.pixels[off] / 255.0, ny = neg.pixels[off + 1] / 255.0, nz = neg.pixels[off + 2] / 255.0;
                if (a > 1e-4) {
                    weighted_sum += a * (px + py + pz + nx + ny + nz) / 6.0;
                    alpha_sum += a;
                }
                if (pos.pixels[off + 3] < 96) continue;
                if (x >= side / 2) { right_px += px; right_nx += nx; } else { left_px += px; left_nx += nx; }
                if (y < side / 2) { top_py += py; top_ny += ny; } else { bot_py += py; bot_ny += ny; }
                if (pos.pixels[off + 3] > 200) { core_pz += pz; core_nz += nz; }
            }
        const double coverage = static_cast<double>(cov_count) / static_cast<double>(side * side);
        const double aw_mean = weighted_sum / std::max(alpha_sum, 1e-9);
        double r_sum = 0, r_sq = 0;
        std::size_t r_n = 0;
        for (std::size_t b = 0; b < 36; ++b) if (has_r[b]) { r_sum += max_r[b]; r_sq += max_r[b] * max_r[b]; ++r_n; }
        const double r_mean = r_n > 0 ? r_sum / static_cast<double>(r_n) : 0.0;
        const double sil_dev = r_n > 0 ? std::sqrt(std::max(0.0, r_sq / static_cast<double>(r_n) - r_mean * r_mean)) : 0.0;
        JAGE_CHECK(coverage >= 0.65 && sil_dev >= 0.10);
        JAGE_CHECK(aw_mean >= 0.20 && aw_mean <= 0.30);
        JAGE_CHECK(right_px > right_nx * 1.4 && left_nx > left_px * 1.4);
        JAGE_CHECK(top_py > top_ny * 1.4 && bot_ny > bot_py * 1.4);
        JAGE_CHECK(core_pz > core_nz * 1.3);
    }
    JAGE_CHECK(opp_diff_sum / static_cast<double>(16u * side * side) >= 0.06);
    jage::assets::Image none;
    JAGE_CHECK(!g::test_texture("textures/rain.png", none));
}

// The fixture files under engine/vfx/tests/effects/content are what the generator writes, byte for byte; JAGE_WRITE_REFERENCES=1 rewrites them.
JAGE_TEST(graph_effects, the_fixture_files_are_what_the_generator_writes) {
    const jage::test::TempDir tmp("vfxgraph-content");
    std::string flag;
    const bool rewrite = jage::platform::get_env("JAGE_WRITE_REFERENCES", flag) && flag == "1";
    const std::string dir = rewrite ? std::string(JAGE_VFX_TEST_EFFECTS) : tmp.path();
    std::size_t files = 0;
    for (const std::string_view name : g::test_effects()) {
        std::vector<std::string> written;
        std::string error;
        JAGE_CHECK(g::write_test_effect(name, dir, name, written, error));
        for (const std::string& f : written) {
            const std::string rel = f.substr(dir.size() + 1);
            const bool same = text_of(f) == text_of(std::string(JAGE_VFX_TEST_EFFECTS) + "/" + rel);
            if (!same) std::printf("    %s differs from the generator: JAGE_WRITE_REFERENCES=1 rewrites engine/vfx/tests/effects/content\n", rel.c_str());
            JAGE_CHECK(same);
            ++files;
        }
    }
    JAGE_CHECK(files == 4 + 8);
}

namespace {
// The test effects written as files beside each other, as a game's effects are.
std::string write_effects(const std::string& dir) {
    for (const std::string_view name : g::test_effects()) {
        std::vector<std::string> written;
        std::string error;
        JAGE_CHECK(g::write_test_effect(name, dir, name, written, error));
    }
    return dir;
}
}  // namespace

// jage vfxgraph: new writes an empty graph, a file validates, edits, simulates to one hash and refuses an unknown option; the CLI has no
// effects of its own (no effects list, no --effect, no effect by name).
JAGE_TEST(graph_effects, the_command_line_makes_validates_simulates_and_refuses) {
    const jage::test::TempDir tmp("vfxgraph-cli");
    const std::string dir = write_effects(tmp.path());
    jage::platform::ProcessResult r;
    const std::string_view make[] = {"vfxgraph", "new", "empty", "--out", dir};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, make, r));
    g::Graph empty;
    std::string error;
    JAGE_CHECK(g::load_graph(dir + "/empty.vfxgraph.json", empty, error) && empty.nodes.empty());
    const std::string file = dir + "/test-water-jet.vfxgraph.json";
    const std::string_view check[] = {"vfxgraph", "validate", file, "--profile", "mobile", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, check, r));
    JAGE_CHECK(r.stdout_text.find("\"compiles\": true") != std::string::npos);
    const std::string_view apply[] = {"vfxgraph", "apply", file, "--op", R"({"op": "set_property", "property": "Rate", "field": "value", "value": {"value": [100]}})"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, apply, r));
    JAGE_CHECK(text_of(file).find("\"value\": [\n") != std::string::npos || text_of(file).find("100") != std::string::npos);
    const std::string sparks = dir + "/test-sparks.vfxgraph.json";
    const std::string_view sim[] = {"vfxgraph", "simulate", sparks, "--seconds", "1", "--set", "Rate=80", "--json"};
    jage::platform::ProcessResult a, b;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, sim, a) && jage::test::run_process(JAGE_CLI_BINARY, sim, b));
    JAGE_CHECK(a.stdout_text == b.stdout_text && a.stdout_text.find("\"hash\"") != std::string::npos && a.stdout_text.find("\"particles\": 0,") == std::string::npos);
    const std::string fire = dir + "/test-fire.vfxgraph.json";
    const std::string_view bad[] = {"vfxgraph", "describe", fire, "--size", "64x64"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad, r, 2));
    JAGE_CHECK(r.stdout_text.find("unknown option --size for vfxgraph describe") != std::string::npos);
    const std::string_view effects[] = {"vfxgraph", "effects", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, effects, r, 2) && r.stdout_text.find("unknown vfxgraph command effects") != std::string::npos);
    const std::string_view preset[] = {"vfxgraph", "new", "hose", "--effect", "test-water-jet", "--out", dir};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, preset, r, 2) && r.stdout_text.find("unknown option --effect") != std::string::npos);
    const std::string_view by_name[] = {"vfxgraph", "validate", "test-fire"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, by_name, r, 1) && r.stdout_text.find("no file test-fire") != std::string::npos);
}

// The test effects play headless on the CPU form: every system draws particles within 90 frames, and two runs give the same records.
JAGE_TEST(graph_effects, each_effect_plays_every_system_and_repeats_its_records) {
    for (const std::string_view name : g::test_effects()) {
        const Played a = play(name, 1.5f), b = play(name, 1.5f);
        for (const auto& [sys, n] : a.alive) JAGE_CHECK(n > 0);
        for (const auto& [sys, records] : a.records) {
            const auto other = b.records.find(sys);
            JAGE_CHECK(other != b.records.end() && other->second.size() == records.size() &&
                       std::equal(records.begin(), records.end(), other->second.begin(), [](const v::ExpandRecord& x, const v::ExpandRecord& y) { return std::memcmp(&x, &y, sizeof x) == 0; }));
        }
    }
}

namespace {
// Where each test effect stands on the stage: fire and sparks in the window, smoke over the roof, the hose aimed at the window.
struct StagePlace { std::string_view effect, at, yaw; };
constexpr StagePlace kStage[] = {{"test-fire", "-1.3,1.47,-0.72", "0"}, {"test-smoke", "0.6,4.3,-2.8", "0"}, {"test-water-jet", "-5.2,1.1,4.2", "131"}, {"test-sparks", "-1.3,1.47,-0.72", "0"}};
}  // namespace

// Each effect draws on the stage on the native device; and the hose, whose nozzle stands outside the view while its jet reaches into it,
// plays: the CPU form tested only its particles' box, which before the first particle was the nozzle, so Automatic culling held it (4 of 500).
JAGE_TEST(graph_effects, each_effect_draws_on_the_stage_and_an_effect_beside_the_view_plays_into_it) {
    if (!jage::test::create_native_device("vfx-tests", true, "the stage renders of jage vfxgraph render")) return;
    const jage::test::TempDir tmp("vfxgraph-stage");
    const std::string dir = write_effects(tmp.path());
    for (const StagePlace& place : kStage) {
        const std::string file = dir + "/" + std::string(place.effect) + ".vfxgraph.json";
        const std::string_view args[] = {"vfxgraph", "render", file, "--seconds", "1.5", "--size", "320x180", "--at", place.at, "--yaw", place.yaw};
        jage::platform::ProcessResult r;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, r));
        Value o;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(r.stdout_text, o, pe));
        const std::int64_t particles = o.find("particles")->as_int(), draws = o.find("draws")->as_int();
        std::printf("    %.*s: %lld particles, %lld draws\n", static_cast<int>(place.effect.size()), place.effect.data(), static_cast<long long>(particles), static_cast<long long>(draws));
        JAGE_CHECK(draws > 0 && particles > (place.effect == "test-water-jet" ? 300 : 15));
    }
}
