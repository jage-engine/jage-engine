#include "jage/renderer/hlod_scene.hpp"
#include <cstdio>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>

#include "jage/core/bench.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

JAGE_TEST(bench, temporal_scene_reports_passes_history_and_frame_cost) {
    const jage::core::BenchScene* scene = jage::core::find_bench_scene("renderer/aa");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    jage::core::BenchOptions options;
    options.parameters = {{"method", "temporal"}, {"quality", "high"}, {"sharpness", "0.3"}, {"cameras", "2"}};
    options.steps = 4;
    options.warmup = 1;
    options.width = 320;
    options.height = 180;
    jage::core::json::Value record;
    std::string error;
    const jage::core::BenchOutcome outcome = jage::core::run_bench_scene(*scene, options, record, error);
    if (!jage::test::require_graphics_device(outcome != jage::core::BenchOutcome::Unsupported, "temporal bench")) return;
    JAGE_CHECK(outcome == jage::core::BenchOutcome::Ran);
    if (outcome != jage::core::BenchOutcome::Ran) { std::printf("    %s\n", error.c_str()); return; }
    JAGE_CHECK(jage::core::validate_bench_record(record, error));
    const jage::core::json::Value* counters = record.find("metrics")->find("counters");
    JAGE_CHECK(counters != nullptr && counters->find("aa_bytes") != nullptr && counters->find("aa_bytes")->find("p50")->as_int() > 0);
    const jage::core::json::Value* passes = record.find("metrics")->find("gpu_passes");
    bool resolve = false, sharpen = false;
    if (passes != nullptr) for (const jage::core::json::Value& pass : passes->as_array()) {
        resolve = resolve || pass.find("name")->as_string() == "aa-temporal";
        sharpen = sharpen || pass.find("name")->as_string() == "aa-sharpen";
    }
    JAGE_CHECK(resolve && sharpen);
}

namespace {
namespace c = jage::core;
namespace p = jage::platform;
namespace rn = jage::renderer;

bool has_counter(const c::json::Value& counters, std::string_view name) {
    const c::json::Value* entry = counters.find(name);
    return entry != nullptr && entry->type() == c::json::Type::Object && entry->find("p50") != nullptr;
}

struct FrameHelperState {
    int after_calls = 0;
    bool amortised_after = false;
};
FrameHelperState g_frame_helper_state;

c::BenchOutcome run_test_frames(c::BenchSession& session, const void*, std::string& error) {
    const jage::jobs::ScopedStart pool;
    c::BenchOutcome outcome = c::BenchOutcome::Failed;
    std::unique_ptr<jage::rhi::Device> dev = rn::create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    rn::Renderer renderer(*dev);
    if (!renderer.init(error)) return c::BenchOutcome::Failed;
    jage::ecs::World world;
    rn::RenderSettings settings = rn::hlod_scene_settings(session.setup().width, session.setup().height);
    settings.environment_amortised = false;
    rn::HlodSceneSpec spec;
    spec.instances = 200;
    rn::HlodScene hs;
    if (!rn::build_hlod_scene(renderer, world, spec, settings, hs, error)) return c::BenchOutcome::Failed;
    struct HookCtx {
        c::BenchSession* session;
        int* calls;
    } ctx{&session, &g_frame_helper_state.after_calls};
    rn::BenchFrameHooks hooks;
    hooks.user = &ctx;
    hooks.after_step = [](void* user, std::uint64_t step) {
        auto* h = static_cast<HookCtx*>(user);
        ++(*h->calls);
        h->session->counter("hook_step", static_cast<std::int64_t>(step));
    };
    const c::BenchOutcome out = rn::run_bench_frames(session, *dev, renderer, world, settings, hooks, error);
    g_frame_helper_state.amortised_after = settings.environment_amortised;
    return out;
}
}  // namespace

JAGE_BENCH_SCENE({
    .name = "test/frames",
    .subsystem = "renderer",
    .product = "test",
    .summary = "frame helper hook and presenting-host test scene",
    .steps = 6,
    .warmup = 2,
    .width = 320,
    .height = 180,
    .run = &run_test_frames,
});

JAGE_TEST(bench, hlod_scene_produces_valid_record_with_reproducible_counters) {
    const c::BenchScene* scene = c::find_bench_scene("renderer/hlod");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    JAGE_CHECK(scene->subsystem == "renderer" && scene->product == "engine");
    JAGE_CHECK(scene->steps == 600 && scene->warmup == 30 && scene->width == 1920 && scene->height == 1080);

    c::BenchOptions opts;
    opts.parameters = {{"instances", "200"}};
    opts.steps = 8;
    opts.warmup = 2;
    opts.width = 320;
    opts.height = 180;

    c::json::Value first, second;
    std::string error;
    const c::BenchOutcome out1 = c::run_bench_scene(*scene, opts, first, error);
    if (out1 == c::BenchOutcome::Unsupported) {
        std::printf("    %s: skipped\n", error.c_str());
        return;
    }
    JAGE_CHECK(out1 == c::BenchOutcome::Ran);
    if (out1 != c::BenchOutcome::Ran) { std::printf("    run 1 failed: %s\n", error.c_str()); return; }
    JAGE_CHECK(c::validate_bench_record(first, error));

    const c::BenchOutcome out2 = c::run_bench_scene(*scene, opts, second, error);
    JAGE_CHECK(out2 == c::BenchOutcome::Ran);
    if (out2 != c::BenchOutcome::Ran) { std::printf("    run 2 failed: %s\n", error.c_str()); return; }
    JAGE_CHECK(c::validate_bench_record(second, error));

    const c::json::Value& m1 = *first.find("metrics");
    const c::json::Value& m2 = *second.find("metrics");
    const c::json::Value& c1 = *m1.find("counters");
    const c::json::Value& c2 = *m2.find("counters");
    JAGE_CHECK(has_counter(c1, "draws") && has_counter(c1, "visible") && has_counter(c1, "extracted_instances"));
    JAGE_CHECK(has_counter(c1, "triangles") && has_counter(c1, "shadow_draws") && has_counter(c1, "shadow_casters"));
    JAGE_CHECK(c1.find("draws")->find("p50")->as_int() > 0);
    JAGE_CHECK(c::json::write(c1) == c::json::write(c2));

    const bool gpu_timestamps = first.find("conditions")->find("gpu_timestamps")->as_bool();
    const c::json::Value* gpu_frame = m1.find("gpu_frame_ms");
    JAGE_CHECK((gpu_frame != nullptr) == gpu_timestamps);
    if (gpu_timestamps) {
        JAGE_CHECK(gpu_frame->find("p50")->as_double() > 0.0);
        JAGE_CHECK(!m1.find("gpu_passes")->as_array().empty());
    }

    const c::json::Value* dm_val = first.find("conditions")->find("device_memory");
    JAGE_CHECK(dm_val != nullptr);
    if (dm_val != nullptr) {
        const std::string dm = dm_val->as_string();
        JAGE_CHECK(dm != "no_device");
        if (first.find("machine")->find("backend")->as_string() == "metal") JAGE_CHECK(dm == "measured");
        const c::json::Value& mem = *m1.find("memory");
        const c::json::Value* db = mem.find("device_bytes");
        const c::json::Object& parts = mem.find("parts")->as_object();
        if (dm == "measured") {
            JAGE_CHECK(db != nullptr && db->as_int() > 0);
            JAGE_CHECK(parts.size() >= 1 && parts.size() <= 10);
            if (db != nullptr)
                for (const auto& [name, val] : parts) JAGE_CHECK(val.as_int() <= db->as_int());
        } else {
            JAGE_CHECK(dm == "not_reported" && db == nullptr && parts.empty());
        }
    }

    // TURN camera exercises the per-step camera hook
    c::BenchOptions turn_opts;
    turn_opts.parameters = {{"instances", "200"}, {"layout", "city"}, {"camera", "turn"}};
    turn_opts.steps = 4;
    turn_opts.warmup = 1;
    turn_opts.width = 320;
    turn_opts.height = 180;
    c::json::Value turn_rec;
    JAGE_CHECK(c::run_bench_scene(*scene, turn_opts, turn_rec, error) == c::BenchOutcome::Ran);
    JAGE_CHECK(c::validate_bench_record(turn_rec, error));
}

JAGE_TEST(bench, hlod_scene_command_measures_through_the_session) {
    if (!jage::test::require_native_backend("hlod scene")) return;
    const jage::test::TempDir dir("renderer-bench-hlod-cli");
    const std::string report = dir.child("report.json");
    const std::string_view args[] = {"hlod", "scene", "--instances", "200", "--size", "320x180", "--frames", "9", "--zones", "--report", report};
    p::ProcessResult res;
    if (!jage::test::run_process(JAGE_CLI_BINARY, args, res)) {
        std::printf("    hlod scene failed (%d): %s%s\n", res.exit_code, res.stdout_text.c_str(), res.stderr_text.c_str());
        JAGE_CHECK(false);
        return;
    }
    std::string text;
    JAGE_CHECK(p::read_text(report, text));
    c::json::Value doc;
    c::json::ParseError perr;
    JAGE_CHECK(c::json::parse(text, doc, perr));
    const c::json::Value* cpu_ms = doc.find("cpu_ms");
    const c::json::Value* cpu_mean_ms = doc.find("cpu_mean_ms");
    const c::json::Value* cpu_p99_ms = doc.find("cpu_p99_ms");
    JAGE_CHECK(cpu_ms != nullptr && cpu_ms->as_double() > 0.0);
    JAGE_CHECK(cpu_mean_ms != nullptr && cpu_mean_ms->as_double() > 0.0);
    JAGE_CHECK(cpu_p99_ms != nullptr && cpu_p99_ms->as_double() >= cpu_ms->as_double());
    const c::json::Value* zones = doc.find("zones");
    JAGE_CHECK(zones != nullptr && zones->type() == c::json::Type::Array);
    bool has_step = false, has_frame = false;
    double step_p50 = 0.0, step_mean = 0.0, frame_p50 = 0.0, frame_mean = 0.0;
    if (zones != nullptr && zones->type() == c::json::Type::Array) {
        for (const c::json::Value& row : zones->as_array()) {
            JAGE_CHECK(row.as_object().size() == 9);
            for (const char* k : {"path", "subsystem", "depth", "mean_ms", "p50_ms", "p99_ms", "self_ms", "calls_per_frame", "leaf"})
                JAGE_CHECK(row.find(k) != nullptr);
            const std::string& path = row.find("path")->as_string();
            if (path == "bench.step") {
                has_step = true;
                step_p50 = row.find("p50_ms")->as_double();
                step_mean = row.find("mean_ms")->as_double();
                JAGE_CHECK(row.find("calls_per_frame")->as_double() == 1.0);
            } else if (path == "bench.step/frame") {
                has_frame = true;
                frame_p50 = row.find("p50_ms")->as_double();
                frame_mean = row.find("mean_ms")->as_double();
                JAGE_CHECK(row.find("calls_per_frame")->as_double() == 1.0);
            }
        }
    }
    JAGE_CHECK(has_step && has_frame);
    if (doc.find("zones_complete")->as_bool() && has_step && has_frame) {
        JAGE_CHECK(frame_p50 <= cpu_ms->as_double() && cpu_ms->as_double() <= step_p50);
        JAGE_CHECK(frame_mean <= cpu_mean_ms->as_double() && cpu_mean_ms->as_double() <= step_mean);
    }
    if (const c::json::Value* gpu_ms = doc.find("gpu_ms"); gpu_ms != nullptr) {
        JAGE_CHECK(gpu_ms->as_double() > 0.0);
        bool has_nine = false;
        for (const c::json::Value& row : doc.find("passes")->as_array())
            if (const c::json::Value* fr = row.find("frames"); fr != nullptr && fr->as_int() == 9) has_nine = true;
        JAGE_CHECK(has_nine);
    }
}

JAGE_TEST(bench, the_frame_helper_reports_after_the_step_and_renders_as_a_presenting_host) {
    const c::BenchScene* scene = c::find_bench_scene("test/frames");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    g_frame_helper_state = {};
    c::BenchOptions opts;
    c::json::Value rec;
    std::string error;
    const c::BenchOutcome out = c::run_bench_scene(*scene, opts, rec, error);
    if (out == c::BenchOutcome::Unsupported) {
        std::printf("    %s: skipped\n", error.c_str());
        return;
    }
    JAGE_CHECK(out == c::BenchOutcome::Ran);
    if (out != c::BenchOutcome::Ran) { std::printf("    test/frames failed: %s\n", error.c_str()); return; }
    JAGE_CHECK(c::validate_bench_record(rec, error));
    JAGE_CHECK(g_frame_helper_state.after_calls == 8);
    JAGE_CHECK(rec.find("metrics")->find("counters")->find("hook_step")->find("last")->as_int() == 7);
    JAGE_CHECK(g_frame_helper_state.amortised_after);
}

JAGE_TEST(bench, quality_scene_refuses_unknown_and_runs_registered_scene) {
    const c::BenchScene* scene = c::find_bench_scene("renderer/quality");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    JAGE_CHECK(scene->subsystem == "renderer" && scene->product == "engine");
    JAGE_CHECK(scene->steps == 600 && scene->warmup == 30 && scene->width == 1920 && scene->height == 1080);
    JAGE_CHECK(scene->tiers.data() == std::data(rn::kQualityTiers) && scene->tiers.size() == 4 && scene->default_tier == "high");

    c::BenchOptions bad;
    bad.parameters = {{"scene", "no-such-quality-scene"}};
    bad.steps = 2;
    bad.warmup = 0;
    bad.width = 320;
    bad.height = 180;
    c::json::Value rec;
    std::string error;
    JAGE_CHECK(c::run_bench_scene(*scene, bad, rec, error) == c::BenchOutcome::BadInput);
    JAGE_CHECK(error.find("no-such-quality-scene") != std::string::npos);

    // registered quality scene through `jage bench run`, where every JAGE_QUALITY_SCENE is linked whole
    const std::string_view args[] = {"bench", "run", "renderer/quality", "--param", "scene=test-scene", "--steps", "4", "--warmup", "2", "--size", "320x180", "--json"};
    p::ProcessResult res;
    (void)jage::test::run_process(JAGE_CLI_BINARY, args, res);
    if (!jage::test::require_graphics_device(res.exit_code != 4, "renderer/quality bench")) return;
    JAGE_CHECK(res.exit_code == 0);
    if (res.exit_code != 0) { std::printf("    quality run failed (%d): %s%s\n", res.exit_code, res.stdout_text.c_str(), res.stderr_text.c_str()); return; }
    c::json::ParseError perr;
    JAGE_CHECK(c::json::parse(res.stdout_text, rec, perr));
    JAGE_CHECK(c::validate_bench_record(rec, error));
    JAGE_CHECK(rec.find("run")->find("tier")->as_string() == "high");
    JAGE_CHECK(rec.find("parameters")->find("scene")->as_string() == "test-scene");
}

// The sprite draw-bound scene of the bench track: 1 000 moving sprites report their count, one run and 240 bytes of record each a
// step, the record carries the sprite-sort zone, masks and groups run, and an unknown mode is refused.
JAGE_TEST(bench, sprite_scene_reports_sprites_runs_and_the_sort_zone) {
    const c::BenchScene* scene = c::find_bench_scene("renderer/sprites");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    c::BenchOptions o;
    o.parameters = {{"count", "1000"}, {"moving", "1"}};
    o.steps = 4;
    o.warmup = 1;
    o.width = 320;
    o.height = 180;
    c::json::Value rec;
    std::string error;
    const c::BenchOutcome out = c::run_bench_scene(*scene, o, rec, error);
    if (!jage::test::require_graphics_device(out != c::BenchOutcome::Unsupported, "renderer/sprites bench")) return;
    JAGE_CHECK(out == c::BenchOutcome::Ran && c::validate_bench_record(rec, error));
    if (out != c::BenchOutcome::Ran) { std::printf("    %s\n", error.c_str()); return; }
    const c::json::Value* counters = rec.find("metrics")->find("counters");
    const auto last = [&counters](const char* name) { const c::json::Value* v = counters->find(name); return v != nullptr && v->find("last") != nullptr ? v->find("last")->as_int() : -1; };
    std::printf("    sprites %lld, sprite draws %lld, store bytes %lld\n", static_cast<long long>(last("sprites")), static_cast<long long>(last("sprite_draws")), static_cast<long long>(last("store_bytes")));
    JAGE_CHECK(last("sprites") == 1000 && last("sprite_draws") == 1 && last("store_bytes") == 240000);
    JAGE_CHECK(c::json::write(rec).find("/sprite-sort\"") != std::string::npos);
    // the rows of masks and groups: 8 masks (counted with the sprites) over the two layers' ranges push and pop in 4 draws
    c::BenchOptions masked = o;
    masked.parameters = {{"count", "1000"}, {"masks", "8"}, {"groups", "4"}};
    JAGE_CHECK(c::run_bench_scene(*scene, masked, rec, error) == c::BenchOutcome::Ran);
    counters = rec.find("metrics") != nullptr ? rec.find("metrics")->find("counters") : nullptr;
    JAGE_CHECK(counters != nullptr);
    if (counters == nullptr) return;
    std::printf("    with 8 masks and 4 groups: sprites %lld, mask draws %lld\n", static_cast<long long>(last("sprites")), static_cast<long long>(last("mask_draws")));
    JAGE_CHECK(last("sprites") == 1008 && last("mask_draws") == 4);
    c::BenchOptions bad = o;
    bad.parameters = {{"mode", "wavy"}};
    JAGE_CHECK(c::run_bench_scene(*scene, bad, rec, error) == c::BenchOutcome::BadInput && error.find("mode") != std::string::npos);
}

// Stochastic sampling's cost scene (manual 15, "Stochastic sampling"): the cells on and off draw the same ground in the same draws
// and time its passes; the figures come from `jage bench run renderer/stochastic-ground` on a quiet machine, never from a gate
JAGE_TEST(bench, stochastic_ground_scene_runs_with_the_cells_on_and_off) {
    const c::BenchScene* scene = c::find_bench_scene("renderer/stochastic-ground");
    JAGE_CHECK(scene != nullptr);
    if (scene == nullptr) return;
    JAGE_CHECK(scene->width == 1920 && scene->height == 1080 && scene->steps == 240 && scene->warmup == 30);
    std::string error;
    c::json::Value rec[2];
    for (int on = 0; on < 2; ++on) {
        c::BenchOptions o;
        o.parameters = {{"stochastic", on != 0 ? "on" : "off"}, {"height", "15"}};
        o.steps = 4;
        o.warmup = 1;
        o.width = 320;
        o.height = 180;
        const c::BenchOutcome out = c::run_bench_scene(*scene, o, rec[on], error);
        if (!jage::test::require_graphics_device(out != c::BenchOutcome::Unsupported, "renderer/stochastic-ground bench")) return;
        JAGE_CHECK(out == c::BenchOutcome::Ran && c::validate_bench_record(rec[on], error));
        if (out != c::BenchOutcome::Ran) { std::printf("    %s\n", error.c_str()); return; }
    }
    const auto draws = [](const c::json::Value& r) { return r.find("metrics")->find("counters")->find("draws")->find("p50")->as_int(); };
    const auto passes = [](const c::json::Value& r) {
        std::size_t n = 0;
        if (const c::json::Value* list = r.find("metrics")->find("gpu_passes"); list != nullptr)
            for (const c::json::Value& p : list->as_array()) if (p.find("name")->as_string().starts_with("forward")) ++n;
        return n;
    };
    std::printf("    draws %lld off, %lld on; forward passes timed %zu and %zu\n", static_cast<long long>(draws(rec[0])), static_cast<long long>(draws(rec[1])), passes(rec[0]), passes(rec[1]));
    JAGE_CHECK(draws(rec[0]) > 0 && draws(rec[0]) == draws(rec[1]));
    if (rec[1].find("conditions")->find("gpu_timestamps")->as_bool()) JAGE_CHECK(passes(rec[0]) > 0 && passes(rec[1]) > 0);
    c::BenchOptions bad;
    bad.parameters = {{"stochastic", "maybe"}};
    bad.steps = 1;
    c::json::Value none;
    JAGE_CHECK(c::run_bench_scene(*scene, bad, none, error) == c::BenchOutcome::BadInput && error.find("stochastic") != std::string::npos);
}
