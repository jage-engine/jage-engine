#include <cstdio>
#include <iterator>
#include <string>
#include <string_view>

#include "jage/core/bench.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace {
namespace c = jage::core;
namespace p = jage::platform;

bool is_world_hash(std::string_view text) {
    if (text.size() != 18 || !text.starts_with("0x")) return false;
    for (std::size_t i = 2; i < text.size(); ++i) {
        const char ch = text[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    }
    return true;
}

bool has_counter(const c::json::Value& counters, std::string_view name) {
    const c::json::Value* entry = counters.find(name);
    return entry != nullptr && entry->type() == c::json::Type::Object && entry->find("p50") != nullptr;
}

bool has_zone(const c::json::Value& zones, std::string_view path) {
    if (zones.type() != c::json::Type::Array) return false;
    for (const c::json::Value& row : zones.as_array())
        if (const c::json::Value* path_val = row.find("path"); path_val != nullptr && path_val->type() == c::json::Type::String && path_val->as_string() == path) return true;
    return false;
}

bool read_record(const std::string& path, c::json::Value& doc) {
    std::string text;
    if (!p::read_text(path, text)) return false;
    c::json::ParseError perr;
    return c::json::parse(text, doc, perr);
}

bool make_empty_project(const jage::test::TempDir& dir, std::string_view name, std::string& project_dir) {
    project_dir = dir.child("proj");
    std::string error;
    return jage::scene::Project::create(project_dir, name, error);
}

}  // namespace

JAGE_TEST(bench, occlusion_entry_and_triangle_counts_keep_their_names_and_widths) {
    jage::renderer::RenderStats stats;
    stats.occlusion_tested = 17;
    stats.occlusion_culled = 5;
    stats.occlusion_tested_triangles = 9'000'000'001ULL;
    stats.occlusion_culled_triangles = 5'000'000'002ULL;
    const auto json = jage::renderer::store_stats_json(stats);
    const auto count = [&](const char* name) { return json.find(name) != nullptr ? json.find(name)->as_int() : -1; };
    JAGE_CHECK(count("occlusion_tested") == 17 && count("occlusion_culled") == 5);
    JAGE_CHECK(count("occlusion_tested_triangles") == 9'000'000'001LL && count("occlusion_culled_triangles") == 5'000'000'002LL);
    JAGE_CHECK(jage::renderer::occlusion_counts_text(stats) == "Occlusion: 17 entries tested, 5 hidden, 9000000001 triangles tested, 5000000002 hidden");
}

JAGE_TEST(bench, player_bench_record_refuses_missing_fixed_hz_and_invalid_options) {
    const jage::test::TempDir dir("player-bench-refuse");
    std::string proj;
    JAGE_CHECK(make_empty_project(dir, "BenchRefuse", proj));
    const std::string out = dir.child("record.json");

    // missing --fixed-hz: start fails and writes no record
    {
        const std::string_view args[] = {"play", proj, "--test-scene", "--offscreen", "--frames", "6", "--bench-warmup", "2", "--bench-record", out};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 2));
        JAGE_CHECK(res.stdout_text.find("--fixed-hz") != std::string::npos);
        JAGE_CHECK(!p::exists(out));
    }
    // missing --frames: start fails
    {
        const std::string_view args[] = {"play", proj, "--test-scene", "--offscreen", "--fixed-hz", "60", "--bench-record", out};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 2));
        JAGE_CHECK(res.stdout_text.find("--frames") != std::string::npos);
        JAGE_CHECK(!p::exists(out));
    }
    // --frames <= --bench-warmup: start fails
    {
        const std::string_view args[] = {"play", proj, "--test-scene", "--offscreen", "--frames", "4", "--bench-warmup", "4", "--fixed-hz", "60", "--bench-record", out};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 2));
        JAGE_CHECK(res.stdout_text.find("must exceed --bench-warmup") != std::string::npos);
        JAGE_CHECK(!p::exists(out));
    }
    // invalid --bench-case: start fails
    {
        const std::string_view args[] = {"play", proj, "--test-scene", "--offscreen", "--frames", "6", "--bench-warmup", "2", "--fixed-hz", "60", "--bench-case", "Bad_Case", "--bench-record", out};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 2));
        JAGE_CHECK(res.stdout_text.find("[a-z0-9-]+") != std::string::npos);
        JAGE_CHECK(!p::exists(out));
    }
    // jage serve without --fixed-hz also fails
    {
        const std::string_view args[] = {"serve", proj, "--frames", "6", "--bench-warmup", "2", "--bench-record", out};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 2));
        JAGE_CHECK(res.stdout_text.find("--fixed-hz") != std::string::npos);
        JAGE_CHECK(!p::exists(out));
    }
}

JAGE_TEST(bench, serve_writes_valid_record_with_surface_none_and_input_sha256) {
    const jage::test::TempDir dir("player-bench-serve");
    std::string proj;
    JAGE_CHECK(make_empty_project(dir, "ServeBench", proj));
    const std::string script_path = dir.child("script.json");
    const std::string script_text = "[]\n";
    JAGE_CHECK(p::write_text(script_path, script_text));
    const std::string want_sha = c::sha256(script_text).hex();
    const std::string out = dir.child("serve.json");

    const std::string_view args[] = {"serve", proj, "--frames", "6", "--bench-warmup", "2", "--fixed-hz", "60", "--input", script_path, "--bench-case", "serve-case", "--bench-record", out};
    p::ProcessResult res;
    if (!jage::test::run_process(JAGE_CLI_BINARY, args, res)) {
        std::printf("    jage serve --bench-record failed (%d): %s%s\n", res.exit_code, res.stdout_text.c_str(), res.stderr_text.c_str());
        JAGE_CHECK(false);
        return;
    }

    c::json::Value doc;
    JAGE_CHECK(read_record(out, doc));
    std::string error;
    JAGE_CHECK(c::validate_bench_record(doc, error));
    if (!error.empty()) std::printf("    validate failed: %s\n", error.c_str());

    JAGE_CHECK(doc.find("case")->as_string() == "serve-case");
    JAGE_CHECK(doc.find("scene")->as_string() == "player/play");
    JAGE_CHECK(doc.find("subsystem")->as_string() == "player");
    JAGE_CHECK(doc.find("product")->as_string() == "ServeBench");

    const c::json::Value& params = *doc.find("parameters");
    JAGE_CHECK(params.find("project") == nullptr && params.find("assembly") == nullptr);
    JAGE_CHECK(params.find("input")->as_string() == want_sha);
    JAGE_CHECK(params.find("fixed_hz")->as_string() == "60");
    JAGE_CHECK(params.find("test_scene")->as_string() == "off");

    const c::json::Value& run = *doc.find("run");
    JAGE_CHECK(run.find("steps")->as_int() == 4 && run.find("warmup")->as_int() == 2);
    JAGE_CHECK(run.find("width")->as_int() == 0 && run.find("height")->as_int() == 0);
    JAGE_CHECK(run.find("surface")->as_string() == "none");
    JAGE_CHECK(run.find("fixed_hz")->as_int() == 60);

    const c::json::Value& metrics = *doc.find("metrics");
    JAGE_CHECK(metrics.find("load_from")->as_string() == "process");
    JAGE_CHECK(metrics.find("gpu_frame_ms") == nullptr);
    JAGE_CHECK(metrics.find("memory")->find("device_bytes") == nullptr);
    JAGE_CHECK(has_counter(*metrics.find("counters"), "entities"));

    const c::json::Value& cond = *doc.find("conditions");
    JAGE_CHECK(cond.find("device_memory")->as_string() == "no_device");
    JAGE_CHECK(!cond.find("gpu_timestamps")->as_bool());
    JAGE_CHECK(cond.find("cpu_zones")->as_bool());
    JAGE_CHECK(has_zone(*metrics.find("cpu_zones"), "bench.step"));
    JAGE_CHECK(has_zone(*metrics.find("cpu_zones"), "bench.step/player.frame"));

    JAGE_CHECK(is_world_hash(doc.find("results")->find("world_hash")->as_string()));
}

JAGE_TEST(bench, play_test_scene_offscreen_writes_valid_record_and_matches_player_play_scene) {
    const c::BenchScene* scene = c::find_bench_scene("player/play");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    JAGE_CHECK(scene->subsystem == "player" && scene->product == "engine");
    JAGE_CHECK(scene->steps == 600 && scene->warmup == 30 && scene->width == 1920 && scene->height == 1080);
    JAGE_CHECK(scene->tiers.data() == std::data(jage::renderer::kQualityTiers) && scene->tiers.size() == 4 && scene->default_tier == "high");

    {
        const std::string_view args[] = {"bench", "run", "player/play", "--param", "view_work=maybe", "--param", "test_scene=on", "--steps", "2"};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 2));
    }
    // bad parameter values are refused with code 2 (BadInput)
    {
        const std::string_view args[] = {"bench", "run", "player/play", "--param", "test_scene=maybe", "--steps", "2", "--warmup", "0", "--size", "320x180"};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 2));
    }
    {
        const std::string_view args[] = {"bench", "run", "player/play", "--param", "test_scene=off", "--steps", "2", "--warmup", "0", "--size", "320x180"};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 2));
    }

    // player/play bench scene via jage bench run: code 4 without a native GPU device
    c::json::Value scene_doc;
    {
        const std::string_view args[] = {"bench", "run", "player/play", "--param", "test_scene=on", "--case", "ts-scene", "--steps", "4", "--warmup", "2", "--size", "320x180", "--json"};
        p::ProcessResult res;
        (void)jage::test::run_process(JAGE_CLI_BINARY, args, res);
        if (!jage::test::require_graphics_device(res.exit_code != 4, "player/play bench")) return;
        if (res.exit_code != 0) {
            std::printf("    jage bench run player/play failed (%d): %s%s\n", res.exit_code, res.stdout_text.c_str(), res.stderr_text.c_str());
            JAGE_CHECK(false);
            return;
        }
        c::json::ParseError perr;
        JAGE_CHECK(c::json::parse(res.stdout_text, scene_doc, perr));
        std::string error;
        JAGE_CHECK(c::validate_bench_record(scene_doc, error));
        if (!error.empty()) std::printf("    scene validate failed: %s\n", error.c_str());
    }

    // jage play --test-scene --offscreen --bench-record
    const jage::test::TempDir dir("player-bench-ts");
    std::string proj;
    JAGE_CHECK(make_empty_project(dir, "TestSceneBench", proj));
    const std::string out = dir.child("ts.json");
    c::json::Value report;
    {
        const std::string_view args[] = {"play", proj, "--test-scene", "--offscreen", "--size", "320x180", "--low-dpi", "--tier", "high",
                                         "--frames", "6", "--bench-warmup", "2", "--fixed-hz", "60", "--bench-case", "ts-play", "--bench-record", out, "--long-frames", "--json"};
        p::ProcessResult res;
        if (!jage::test::run_process(JAGE_CLI_BINARY, args, res)) {
            std::printf("    jage play --bench-record failed (%d): %s%s\n", res.exit_code, res.stdout_text.c_str(), res.stderr_text.c_str());
            JAGE_CHECK(false);
            return;
        }
        c::json::ParseError perr;
        JAGE_CHECK(c::json::parse(res.stdout_text, report, perr) && report.find("frame_summary") == nullptr);
    }

    c::json::Value play_doc;
    JAGE_CHECK(read_record(out, play_doc));
    std::string error;
    JAGE_CHECK(c::validate_bench_record(play_doc, error));
    if (!error.empty()) std::printf("    play validate failed: %s\n", error.c_str());

    // deterministic fields of jage play --bench-record
    JAGE_CHECK(report.find("long_frames") && play_doc.find("facts")->find("long_frames") &&
               c::json::write(*report.find("long_frames")) == c::json::write(*play_doc.find("facts")->find("long_frames")));
    JAGE_CHECK(!scene_doc.find("facts")->find("long_frames"));
    JAGE_CHECK(play_doc.find("case")->as_string() == "ts-play");
    JAGE_CHECK(play_doc.find("scene")->as_string() == "player/play");
    JAGE_CHECK(play_doc.find("subsystem")->as_string() == "player");
    JAGE_CHECK(play_doc.find("product")->as_string() == "engine");
    JAGE_CHECK(play_doc.find("parameters")->find("project") == nullptr);
    JAGE_CHECK(play_doc.find("parameters")->find("assembly") == nullptr);
    JAGE_CHECK(play_doc.find("parameters")->find("test_scene")->as_string() == "on");
    JAGE_CHECK(play_doc.find("parameters")->find("fixed_hz")->as_string() == "60");
    JAGE_CHECK(play_doc.find("parameters")->find("input")->as_string().empty());

    const c::json::Value& prun = *play_doc.find("run");
    JAGE_CHECK(prun.find("steps")->as_int() == 4 && prun.find("warmup")->as_int() == 2);
    JAGE_CHECK(prun.find("width")->as_int() == 320 && prun.find("height")->as_int() == 180);
    JAGE_CHECK(prun.find("tier")->as_string() == "high");
    JAGE_CHECK(prun.find("surface")->as_string() == "offscreen");
    JAGE_CHECK(prun.find("fixed_hz")->as_int() == 60);

    const c::json::Value& pm = *play_doc.find("metrics");
    JAGE_CHECK(pm.find("load_from")->as_string() == "process");
    JAGE_CHECK(has_counter(*pm.find("counters"), "draws"));
    JAGE_CHECK(has_counter(*pm.find("counters"), "visible"));
    JAGE_CHECK(has_counter(*pm.find("counters"), "triangles"));
    JAGE_CHECK(has_counter(*pm.find("counters"), "shadow_triangles"));
    JAGE_CHECK(!has_counter(*pm.find("counters"), "plant_shadow_0_plants"));
    for (const char* name : {"occlusion_tested", "occlusion_culled", "occlusion_tested_triangles", "occlusion_culled_triangles"}) {
        JAGE_CHECK(has_counter(*pm.find("counters"), name));
        JAGE_CHECK(report.find(name) != nullptr && report.find(name)->is_number() && report.find(name)->as_int() == 0);
    }
    JAGE_CHECK(has_counter(*pm.find("counters"), "entities"));
    JAGE_CHECK(has_zone(*pm.find("cpu_zones"), "bench.step"));
    JAGE_CHECK(has_zone(*pm.find("cpu_zones"), "bench.step/player.frame"));

    const bool gpu_ts = play_doc.find("conditions")->find("gpu_timestamps")->as_bool();
    JAGE_CHECK((pm.find("gpu_frame_ms") != nullptr) == gpu_ts);
    if (gpu_ts) JAGE_CHECK(!pm.find("gpu_passes")->as_array().empty());

    const std::string dm = play_doc.find("conditions")->find("device_memory")->as_string();
    JAGE_CHECK(dm != "no_device");
    if (play_doc.find("machine")->find("backend")->as_string() == "metal") JAGE_CHECK(dm == "measured");
    const c::json::Value* db = pm.find("memory")->find("device_bytes");
    if (dm == "measured") JAGE_CHECK(db != nullptr && db->as_int() > 0 && !pm.find("memory")->find("parts")->as_object().empty());
    else JAGE_CHECK(dm == "not_reported" && db == nullptr && pm.find("memory")->find("parts")->as_object().empty());

    // deterministic fields of jage bench run player/play and parity with --bench-record
    JAGE_CHECK(scene_doc.find("case")->as_string() == "ts-scene");
    JAGE_CHECK(scene_doc.find("metrics")->find("load_from")->as_string() == "scene");
    JAGE_CHECK(c::json::write(*scene_doc.find("parameters")) == c::json::write(*play_doc.find("parameters")));
    JAGE_CHECK(scene_doc.find("facts")->find("view_work") == nullptr && play_doc.find("facts")->find("view_work") == nullptr);
    {
        const std::string_view args[] = {"bench", "run", "player/play", "--param", "test_scene=on", "--param", "view_work=on", "--steps", "3", "--warmup", "1", "--size", "160x90", "--json"};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
        c::json::ParseError parse_error;
        c::json::Value measured;
        JAGE_CHECK(c::json::parse(res.stdout_text, measured, parse_error));
        const auto* facts = measured.find("facts");
        JAGE_CHECK(facts && facts->find("view_work") && !facts->find("view_work")->as_array().empty());
    }
    JAGE_CHECK(c::json::write(*scene_doc.find("run")) == c::json::write(*play_doc.find("run")));
    const std::string hash_play = play_doc.find("results")->find("world_hash")->as_string();
    const std::string hash_scene = scene_doc.find("results")->find("world_hash")->as_string();
    JAGE_CHECK(is_world_hash(hash_play) && hash_play == hash_scene);
    JAGE_CHECK(c::json::write(*scene_doc.find("metrics")->find("counters")) == c::json::write(*pm.find("counters")));
}

JAGE_TEST(bench, the_short_ride_streams_sections_with_no_frame_thread_loading_wait) {
    const std::string_view args[] = {"bench", "run", "scene/ride", "--steps", "90", "--warmup", "8", "--size", "160x90", "--tier", "low", "--long-frames", "--json"};
    p::ProcessResult res;
    (void)jage::test::run_process(JAGE_CLI_BINARY, args, res);
    if (!jage::test::require_graphics_device(res.exit_code != 4, "scene/ride")) return;
    if (res.exit_code != 0) {
        std::printf("    scene/ride failed (%d): %s%s\n", res.exit_code, res.stdout_text.c_str(), res.stderr_text.c_str());
        JAGE_CHECK(false);
        return;
    }
    c::json::Value record;
    c::json::ParseError why;
    std::string error;
    JAGE_CHECK(c::json::parse(res.stdout_text, record, why) && c::validate_bench_record(record, error));
    const auto* facts = record.find("facts");
    if (!facts) return;
    const auto* detail = facts->find("long_frames");
    const auto* ride = facts->find("ride");
    JAGE_CHECK(detail && ride && facts->find("frame_load_waits") && facts->find("frame_load_waits")->as_int() == 0);
    if (!detail || !ride) return;
    JAGE_CHECK(ride->find("standing")->as_int() == 14500 && ride->find("requested")->as_int() == 3 && ride->find("loaded")->as_int() == 3);
    JAGE_CHECK(!ride->find("failed")->as_bool() && detail->find("frames")->as_array().size() <= 20);
    std::printf("    scene/ride %s\n", detail->find("verdict")->as_string().c_str());
}
