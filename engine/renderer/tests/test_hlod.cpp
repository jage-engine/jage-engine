#include "jage/renderer/hlod_scene.hpp"
// Far-field proxies (manual chapter 15, "Far-field proxies"): settings, the scene bake and its CLI, and on a GPU the switch, the
// cross-fade, stale cells, shadows and the debug view.
#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>

#include "jage/assets/assets.hpp"
#include "jage/assets/hlod.hpp"
#include "jage/core/geo.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/perceptual.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "scenes/hlod_scene.hpp"
#include "fill_shadow.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace rn = jage::renderer;
namespace a = jage::assets;
namespace p = jage::platform;

namespace {
// The acceptance scene at 600 props over 512 m (four cells), the camera `back` metres in front of the near cells looking at the centre
struct Small {
    jage::ecs::World world;
    rn::HlodScene scene;
};
bool build_small(rn::Renderer& r, Small& s, const rn::RenderSettings& settings, float back, std::string& error, float height = 30) {
    rn::HlodSceneSpec spec;
    spec.instances = 600;
    spec.extent = 512;
    if (!rn::build_hlod_scene(r, s.world, spec, settings, s.scene, error)) return false;
    jage::scene::Transform* cam = s.world.get<jage::scene::Transform>(s.scene.camera);
    cam->position = {0, height, -256 - back};
    cam->rotation = rn::quat_from_euler_degrees(-std::atan2(height, 256 + back) * 57.29578f, 180, 0);
    s.world.get<rn::Camera>(s.scene.camera)->far_plane = 4000;
    s.world.advance_tick();
    return true;
}
float nearest(const rn::Renderer& r) {
    float d = 1e30f;
    for (const rn::Renderer::HlodCellView& c : r.hlod_cells()) d = std::min(d, c.distance);
    return d;
}
std::uint32_t count_state(const rn::Renderer& r, rn::Renderer::HlodState s) {
    std::uint32_t n = 0;
    for (const rn::Renderer::HlodCellView& c : r.hlod_cells()) n += c.state == s ? 1 : 0;
    return n;
}
// The rows and columns where two images differ: the props' footprint against an image without them
struct Box { std::uint32_t x0 = 0xFFFFFFFFu, y0 = 0xFFFFFFFFu, x1 = 0, y1 = 0; };
Box diff_box(const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y, std::uint32_t w, std::uint32_t h) {
    Box b;
    for (std::uint32_t j = 0; j < h; ++j)
        for (std::uint32_t i = 0; i < w; ++i) {
            const std::size_t o = (static_cast<std::size_t>(j) * w + i) * 4;
            if (x[o] == y[o] && x[o + 1] == y[o + 1] && x[o + 2] == y[o + 2]) continue;
            b.x0 = std::min(b.x0, i); b.y0 = std::min(b.y0, j); b.x1 = std::max(b.x1, i); b.y1 = std::max(b.y1, j);
        }
    return b;
}
std::vector<std::uint8_t> crop(const std::vector<std::uint8_t>& img, std::uint32_t w, const Box& b) {
    std::vector<std::uint8_t> out;
    for (std::uint32_t j = b.y0; j <= b.y1; ++j) out.insert(out.end(), img.begin() + static_cast<std::ptrdiff_t>((static_cast<std::size_t>(j) * w + b.x0) * 4), img.begin() + static_cast<std::ptrdiff_t>((static_cast<std::size_t>(j) * w + b.x1 + 1) * 4));
    return out;
}
bool same_pixel(const std::vector<std::uint8_t>& img, std::size_t i, const std::uint8_t* c) { return img[i * 4] == c[0] && img[i * 4 + 1] == c[1] && img[i * 4 + 2] == c[2]; }
double mean_abs_diff(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return 255;
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += static_cast<std::uint64_t>(std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
    return static_cast<double>(sum) / static_cast<double>(a.size());
}
}  // namespace

JAGE_TEST(hlod, a_cell_digest_ignores_the_order_of_its_members_and_names_every_input) {
    std::vector<rn::HlodPart> parts(3);
    parts[0].world.m[12] = 10; parts[0].world.m[14] = 10;
    parts[1].world.m[12] = 20; parts[1].world.m[14] = 30; parts[1].source = 1;
    parts[2].world.m[12] = 300; parts[2].world.m[14] = 5;
    const jage::core::Sha256 digests[] = {jage::core::sha256("a"), jage::core::sha256("b")};
    const a::HlodSettings hs;
    const std::vector<rn::HlodCellPlan> plan = rn::plan_hlod_cells(parts, digests, hs);
    JAGE_CHECK(plan.size() == 2 && plan[0].x == 0 && plan[0].parts.size() == 2 && plan[1].x == 1 && plan[1].parts.size() == 1);
    std::vector<rn::HlodPart> swapped{parts[1], parts[0], parts[2]};
    const std::vector<rn::HlodCellPlan> again = rn::plan_hlod_cells(swapped, digests, hs);
    JAGE_CHECK(again[0].digest == plan[0].digest && again[1].digest == plan[1].digest);
    // a matrix, a flag, a source and a setting each change the cell's digest, and only its cell's
    std::vector<rn::HlodPart> moved = parts;
    moved[0].world.m[13] = 1;
    const std::vector<rn::HlodCellPlan> m = rn::plan_hlod_cells(moved, digests, hs);
    JAGE_CHECK(!(m[0].digest == plan[0].digest) && m[1].digest == plan[1].digest);
    std::vector<rn::HlodPart> flagged = parts;
    flagged[1].casts = false;
    JAGE_CHECK(!(rn::plan_hlod_cells(flagged, digests, hs)[0].digest == plan[0].digest));
    const jage::core::Sha256 other[] = {jage::core::sha256("a"), jage::core::sha256("c")};
    JAGE_CHECK(!(rn::plan_hlod_cells(parts, other, hs)[0].digest == plan[0].digest) && rn::plan_hlod_cells(parts, other, hs)[1].digest == plan[1].digest);
    a::HlodSettings budget = hs;
    budget.triangle_budget = 1000;
    JAGE_CHECK(!(rn::plan_hlod_cells(parts, digests, budget)[1].digest == plan[1].digest));
}

JAGE_TEST(hlod, the_city_places_houses_off_its_streets_and_repeats_by_seed) {
    rn::HlodSceneSpec spec;
    spec.instances = 100;
    spec.layout = rn::HlodLayout::City;
    spec.seed = 3;
    const std::vector<rn::HlodPlacement> a = rn::hlod_scene_placements(spec), b = rn::hlod_scene_placements(spec);
    spec.seed = 4;
    const std::vector<rn::HlodPlacement> c = rn::hlod_scene_placements(spec);
    JAGE_CHECK(a.size() == 100 && rn::hlod_scene_extent(spec) == 256.0f);
    bool same = true, other = false;
    for (std::size_t i = 0; i < a.size() && i < b.size() && i < c.size(); ++i) {
        same = same && a[i].variant == b[i].variant && a[i].x == b[i].x && a[i].z == b[i].z && a[i].yaw == b[i].yaw && a[i].scale == b[i].scale;
        other = other || a[i].variant != c[i].variant || a[i].scale != c[i].scale;
        JAGE_CHECK(a[i].variant % 3 == 2 && a[i].scale >= 0.8f && a[i].scale <= 1.2f);
        // a house's centre is 16 to 48 m into its 64 m block: its footprint (at most 15.6 m) stays off the 16 m streets
        const float bx = std::fmod(a[i].x + 128.0f, 64.0f), bz = std::fmod(a[i].z + 128.0f, 64.0f);
        JAGE_CHECK(bx >= 16 && bx <= 48 && bz >= 16 && bz <= 48);
    }
    JAGE_CHECK(same && other);
}

JAGE_TEST(hlod, the_turn_path_turns_180_degrees_in_15_frames_at_the_street_pose) {
    rn::HlodSceneSpec spec;
    spec.instances = 100;
    spec.layout = rn::HlodLayout::City;
    spec.camera = rn::HlodCamera::Street;
    const rn::HlodCameraPose street = rn::hlod_scene_camera(spec, 0);
    spec.camera = rn::HlodCamera::Turn;
    const rn::HlodCameraPose first = rn::hlod_scene_camera(spec, 0), half = rn::hlod_scene_camera(spec, 15);
    JAGE_CHECK(first.x == street.x && first.z == street.z && first.y == street.y && street.y < 2.0f);
    JAGE_CHECK(std::abs(std::fmod(half.yaw - first.yaw + 360.0f, 360.0f) - 180.0f) < 1e-3f && half.x == first.x);
    spec.camera = rn::HlodCamera::Box;
    JAGE_CHECK(rn::hlod_scene_camera(spec, 7).x == street.x && rn::hlod_scene_camera(spec, 7).yaw == street.yaw);
    spec.camera = rn::HlodCamera::Open;
    JAGE_CHECK(rn::hlod_scene_camera(spec, 0).pitch == -90.0f && rn::hlod_scene_camera(spec, 0).y == 64.0f);
}

JAGE_TEST(hlod, the_scene_report_takes_its_figures_from_the_record) {
    using jage::core::json::Array;
    using jage::core::json::Object;
    using jage::core::json::Value;
    auto make_record = [](bool with_gpu) {
        Object rec;
        Object run_o;
        run_o.emplace_back("width", Value(std::int64_t{1280}));
        run_o.emplace_back("height", Value(std::int64_t{720}));
        run_o.emplace_back("steps", Value(std::int64_t{8}));
        rec.emplace_back("run", Value(std::move(run_o)));
        Object params;
        params.emplace_back("layout", Value("scatter"));
        params.emplace_back("camera", Value("overview"));
        params.emplace_back("proxies", Value("on"));
        params.emplace_back("instances", Value("200"));
        rec.emplace_back("parameters", Value(std::move(params)));
        Object facts;
        facts.emplace_back("extent", Value(512.0));
        facts.emplace_back("cells", Value(std::int64_t{4}));
        facts.emplace_back("bake_ms", Value(12.5));
        facts.emplace_back("proxy_triangles", Value(std::int64_t{1000}));
        facts.emplace_back("source_triangles", Value(std::int64_t{4000}));
        rec.emplace_back("facts", Value(std::move(facts)));
        Object conds;
        conds.emplace_back("cpu_zones", Value(true));
        conds.emplace_back("cpu_zones_complete", Value(true));
        rec.emplace_back("conditions", Value(std::move(conds)));
        Object metrics;
        Object fm;
        fm.emplace_back("p50", Value(1.5));
        fm.emplace_back("mean", Value(1.75));
        fm.emplace_back("p99", Value(4.0));
        metrics.emplace_back("frame_ms", Value(std::move(fm)));
        Array passes;
        if (with_gpu) {
            Object gm;
            gm.emplace_back("p50", Value(2.5));
            metrics.emplace_back("gpu_frame_ms", Value(std::move(gm)));
            Object p1;
            p1.emplace_back("name", Value("shadows"));
            p1.emplace_back("p50_ms", Value(0.5));
            p1.emplace_back("frames", Value(std::int64_t{8}));
            passes.emplace_back(std::move(p1));
            Object p2;
            p2.emplace_back("name", Value("forward"));
            p2.emplace_back("p50_ms", Value(2.0));
            p2.emplace_back("frames", Value(std::int64_t{8}));
            passes.emplace_back(std::move(p2));
        }
        metrics.emplace_back("gpu_passes", Value(std::move(passes)));
        rec.emplace_back("metrics", Value(std::move(metrics)));
        return Value(std::move(rec));
    };

    rn::HlodSceneRun run;
    run.record = make_record(true);
    run.hlod_ms = {4.0, 1.0, 3.0, 2.0};
    run.draws = 16.0;
    const Value rep = rn::hlod_scene_report(run, false);
    JAGE_CHECK(rep.find("cpu_ms")->as_double() == 1.5);
    JAGE_CHECK(rep.find("cpu_mean_ms")->as_double() == 1.75);
    JAGE_CHECK(rep.find("cpu_p99_ms")->as_double() == 4.0);
    JAGE_CHECK(rep.find("gpu_ms") != nullptr && rep.find("gpu_ms")->as_double() == 2.5);
    JAGE_CHECK(rep.find("hlod_ms")->as_double() == 2.0);
    const Array& p = rep.find("passes")->as_array();
    JAGE_CHECK(p.size() == 2);
    JAGE_CHECK(p[0].find("name")->as_string() == "forward" && p[0].find("gpu_ms")->as_double() == 2.0 && p[0].find("frames")->as_int() == 8);
    JAGE_CHECK(p[1].find("name")->as_string() == "shadows" && p[1].find("gpu_ms")->as_double() == 0.5 && p[1].find("frames")->as_int() == 8);
    JAGE_CHECK(rep.find("per_frame")->find("draws")->as_double() == 2.0);
    JAGE_CHECK(rep.find("zones") == nullptr);

    run.record = make_record(false);
    const Value no_gpu = rn::hlod_scene_report(run, false);
    JAGE_CHECK(no_gpu.find("gpu_ms") == nullptr);
    JAGE_CHECK(no_gpu.find("passes")->as_array().empty());
}

JAGE_TEST(hlod, the_scene_statistics_do_not_grow_after_reserve) {
    rn::HlodSceneRun run;
    run.reserve(8);
    const std::size_t cap = run.hlod_ms.capacity();
    JAGE_CHECK(cap >= 8);
    rn::RenderStats st;
    st.hlod_ns = 1'000'000;
    st.instances = 10;
    st.visible = 7;
    st.draws = 3;
    st.triangles = 100;
    st.shadow_views = 2;
    st.shadow_casters = 5;
    st.shadow_draws = 2;
    st.shadow_triangles = 40;
    st.store_written = 1;
    st.store_bytes = 64;
    st.store_frame_records = 4;
    st.visible_bytes = 32;
    rn::ShadowView views[2]{};
    views[0].first_bucket = 0;
    views[0].bucket_count = 1;
    views[1].first_bucket = 1;
    views[1].bucket_count = 1;
    rn::Bucket buckets[2]{};
    buckets[0].instance_count = 3;
    buckets[1].instance_count = 4;
    for (int i = 0; i < 8; ++i) run.add(st, views, buckets);
    JAGE_CHECK(run.hlod_ms.capacity() == cap && run.hlod_ms.size() == 8);
    JAGE_CHECK(run.casters_per_view.size() == 2 && run.casters_per_view[0] == 24.0 && run.casters_per_view[1] == 32.0);
    JAGE_CHECK(run.instances == 80.0 && run.visible == 56.0 && run.draws == 24.0 && run.triangles == 800.0);
    JAGE_CHECK(run.shadow_views == 16.0 && run.shadow_casters == 40.0 && run.shadow_draws == 16.0 && run.shadow_triangles == 320.0);
    JAGE_CHECK(run.store_written == 8.0 && run.store_bytes == 512.0 && run.frame_records == 32.0 && run.list_bytes == 256.0);
}

JAGE_TEST(hlodcli, scene_zones_name_each_part_of_the_frame_once_a_frame) {
    if (!jage::test::require_native_backend("HLOD rendering")) return;
    const jage::test::TempDir report_tmp_1("hlod-zones.json", false);
    const std::string& report = report_tmp_1.path();
    p::ProcessResult res;
    const std::string_view refused[] = {"hlod", "scene", "--layout", "city", "--extent", "100"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, refused, res, 2));
    const std::string_view off[] = {"hlod", "scene", "--profiler", "off", "--zones"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, off, res, 2));
    const std::string_view zero_frames[] = {"hlod", "scene", "--frames", "0"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, zero_frames, res, 2));
    const std::string_view zero_instances[] = {"hlod", "scene", "--instances", "0"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, zero_instances, res, 2));
    const std::string_view low_variants[] = {"hlod", "scene", "--variants", "2"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, low_variants, res, 2));
    const std::string_view args[] = {"hlod", "scene", "--instances", "400", "--layout", "city", "--camera", "turn", "--size", "320x180", "--frames", "20", "--zones", "--report", report};
    std::string text;
    jage::core::json::Value j;
    jage::core::json::ParseError perr;
    const bool ran = jage::test::run_process(JAGE_CLI_BINARY, args, res) && res.exit_code == 0 && p::read_text(report, text) && jage::core::json::parse(text, j, perr);
    if (!ran) std::printf("%s%s", res.stdout_text.c_str(), res.stderr_text.c_str());
    JAGE_CHECK(ran);
    if (!ran) return;
    JAGE_CHECK(j.find("zones_complete")->as_bool() && j.find("camera")->as_string() == "turn" && j.find("layout")->as_string() == "city");
    std::map<std::string, double> calls;
    for (const jage::core::json::Value& z : j.find("zones")->as_array()) calls[z.find("path")->as_string()] = z.find("calls_per_frame")->as_double();
    for (const char* path : {"bench.step", "bench.step/frame", "bench.step/frame/device-begin-frame", "bench.step/frame/render/begin-frame/extract",
                             "bench.step/frame/render/begin-frame/instance-store", "bench.step/frame/render/record-frame/build-frame/cull-sync",
                             "bench.step/frame/render/record-frame/build-frame/cull-camera", "bench.step/frame/render/record-frame/build-frame/sort-args",
                             "bench.step/frame/render/record-frame/build-shadows/shadow-fit", "bench.step/frame/render/record-frame/build-shadows/shadow-cull",
                             "bench.step/frame/render/record-frame/build-shadows/shadow-lists", "bench.step/frame/render/record-frame/frame-buffers",
                             "bench.step/frame/render/record-frame/declare-passes", "bench.step/frame/execute", "bench.step/frame/device-end-frame"}) {
        const auto it = calls.find(path);
        JAGE_CHECK(it != calls.end() && it->second == 1.0);
        if (it == calls.end() || it->second != 1.0) std::printf("zone %s: %s\n", path, it == calls.end() ? "missing" : "not once a frame");
    }
    JAGE_CHECK(j.find("per_frame")->find("visible")->as_double() > 0 && !j.find("passes")->as_array().empty());
}

JAGE_TEST(hlodcli, bake_rebakes_only_changed_cells_and_repeats_its_bytes) {
    const jage::test::TempDir dir_tmp_2("hlod-cli", false);
    const std::string& dir = dir_tmp_2.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "HlodCli", error));
    const std::string models = p::join(dir, "assets/models");
    JAGE_CHECK(p::create_directories(models) && p::create_directories(p::join(dir, "assets/materials")));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(models, f), bytes));
    }
    rn::MaterialAsset crate;
    crate.name = "crate";
    crate.shader = "Lit";
    crate.textures["_BaseMap"] = "models/crate_albedo.png";
    JAGE_CHECK(p::write_text(p::join(dir, "assets/materials/crate.material.json"), jage::core::json::write(crate.to_json()) + "\n"));
    rn::MaterialAsset glow;
    glow.name = "glow";
    glow.shader = "Unlit";
    JAGE_CHECK(p::write_text(p::join(dir, "assets/materials/glow.material.json"), jage::core::json::write(glow.to_json()) + "\n"));
    std::string mesh_id, material_id, unlit_id;
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        for (const a::AssetRecord& r : db.records()) {
            for (const a::SubAsset& s : r.subassets) if (s.name == "mesh:Cube") mesh_id = s.id.str();
            if (r.path == "materials/crate.material.json") material_id = r.id.str();
            if (r.path == "materials/glow.material.json") unlit_id = r.id.str();
        }
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(!mesh_id.empty() && !material_id.empty() && !unlit_id.empty());
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    auto place = [&](jage::scene::Document& doc, const char* name, float x, float z, bool is_static, const std::string& material) {
        jage::scene::Entity& e = doc.create(name, {});
        jage::core::json::Value tr, mr;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse("{ \"position\": [" + std::to_string(x) + ", 0.5, " + std::to_string(z) + "], \"rotation\": [0, 0, 0, 1], \"scale\": [1, 1, 1] }", tr, perr));
        JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + material + "\", \"is_static\": " + (is_static ? "true" : "false") + " }", mr, perr));
        e.components["Transform"] = tr;
        e.components["MeshRenderer"] = mr;
    };
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
        place(doc, "A", 10, 10, true, material_id);
        place(doc, "B", 20, 30, true, material_id);
        place(doc, "Far", 300, 10, true, material_id);
        place(doc, "Moving", 40, 40, false, material_id);
        place(doc, "Lamp", 50, 50, true, unlit_id);
        JAGE_CHECK(doc.save());
    }
    const std::string report = p::join(dir, "report.json");
    std::string folder, folder_error;
    JAGE_CHECK(rn::hlod_folder(project, "main", folder, folder_error));
    p::ProcessResult res;
    jage::core::json::Value j;
    jage::core::json::ParseError perr;
    auto bake = [&]() {
        const std::string_view args[] = {"hlod", "bake", dir, "main", "--report", report};
        std::string text;
        const bool ok = jage::test::run_process(JAGE_CLI_BINARY, args, res) && res.exit_code == 0 && p::read_text(report, text) && jage::core::json::parse(text, j, perr) && j.find("ok")->as_bool();
        if (!ok) std::printf("%s%s", res.stdout_text.c_str(), res.stderr_text.c_str());
        return ok;
    };
    auto baked = [&]() { std::uint32_t n = 0; for (const jage::core::json::Value& c : j.find("cells")->as_array()) n += c.find("baked")->as_bool() ? 1 : 0; return n; };
    JAGE_CHECK(bake());
    // two cells of static Lit crates; the moving crate and the Unlit lamp stay sources
    JAGE_CHECK(j.find("cells")->as_array().size() == 2 && baked() == 2 && j.find("static_parts")->as_double() == 3 && j.find("kept_sources")->as_double() == 1);
    std::vector<std::uint8_t> near_cell, far_cell, again;
    JAGE_CHECK(p::read_file(p::join(folder, "c0_0.jagehlod"), near_cell) && p::read_file(p::join(folder, "c1_0.jagehlod"), far_cell));
    std::vector<a::HlodProxy> loaded;
    JAGE_CHECK(rn::load_scene_hlod(folder, loaded, error) && loaded.size() == 2 && loaded[0].members == 2 && loaded[1].members == 1);
    // nothing changed: nothing bakes
    JAGE_CHECK(bake() && baked() == 0);
    JAGE_CHECK(p::read_file(p::join(folder, "c0_0.jagehlod"), again) && again == near_cell);
    // the far crate moves within its cell: that cell alone bakes
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
        for (const jage::scene::LocalId id : doc.all()) {
            jage::scene::Entity* e = doc.find(id);
            if (e->name == "Far") { jage::core::json::Value tr; JAGE_CHECK(jage::core::json::parse(R"({ "position": [310, 0.5, 10], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] })", tr, perr)); e->components["Transform"] = tr; }
        }
        JAGE_CHECK(doc.save());
    }
    JAGE_CHECK(bake() && baked() == 1);
    JAGE_CHECK(p::read_file(p::join(folder, "c0_0.jagehlod"), again) && again == near_cell);
    JAGE_CHECK(p::read_file(p::join(folder, "c1_0.jagehlod"), again) && again != far_cell);
    // a fresh bake from nothing writes the same bytes
    JAGE_CHECK(p::remove_directory(folder));
    JAGE_CHECK(bake() && baked() == 2);
    JAGE_CHECK(p::read_file(p::join(folder, "c0_0.jagehlod"), again) && again == near_cell);
    // the far crate leaves the static set: its cell's file goes
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
        for (const jage::scene::LocalId id : doc.all()) {
            jage::scene::Entity* e = doc.find(id);
            if (e->name == "Far") { jage::core::json::Value& mr = e->components["MeshRenderer"]; (void)mr.set("is_static", jage::core::json::Value(false)); }
        }
        JAGE_CHECK(doc.save());
    }
    JAGE_CHECK(bake() && baked() == 0 && j.find("removed")->as_double() == 1 && !p::exists(p::join(folder, "c1_0.jagehlod")));
    const std::string_view info[] = {"hlod", "info", dir, "main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, info, res) && res.exit_code == 0 && res.stdout_text.find("1 cells, 2 members") != std::string::npos);
    // Graph members stay visible as sources and missing materials contribute default Lit.
    JAGE_CHECK(p::write_text(p::join(dir, "assets/materials/glow.material.json"), R"({"shader":"ShaderGraph","graph":"glow.shadergraph.json","properties":{}})"));
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
        place(doc, "Missing", 30, 30, true, "1234567890abcdef");
        JAGE_CHECK(doc.save());
    }
    JAGE_CHECK(bake() && j.find("static_parts")->as_double() == 3 && j.find("kept_sources")->as_double() == 1);
    JAGE_CHECK(res.stderr_text.find("1234567890abcdef") != std::string::npos);
    // a cell file that does not match its index entry is refused
    JAGE_CHECK(p::write_file(p::join(folder, "c0_0.jagehlod"), far_cell));
    JAGE_CHECK(!rn::load_scene_hlod(folder, loaded, error) && error.find("c0_0.jagehlod") != std::string::npos);
    (void)p::remove_directory(dir);
}

JAGE_TEST(hlodgpu, at_the_switch_distance_the_proxies_look_like_their_sources) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(1280, 720);
    // every sun level draws every frame, so the frame counts the proxies' shadow draws
    settings.sun_shadow_cache = false;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 520, error, 200));
    std::vector<std::uint8_t> proxies, sources, empty;
    // the near cells sit at the switch distance plus the fade band: every cell draws its proxy
    settings.hlod_switch_distance = 0;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, proxies, error));
    settings.hlod_switch_distance = nearest(renderer) / (1.0f + settings.hlod_fade_width) - 0.5f;
    JAGE_CHECK(settings.hlod_switch_distance > 400);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, proxies, error));
    const rn::RenderStats st = renderer.stats();
    JAGE_CHECK(count_state(renderer, rn::Renderer::HlodState::Proxy) == 4 && st.hlod_proxy_draws == 4 && st.hlod_culled_sources == 600 && st.hlod_shadow_draws >= 4 && st.hlod_fading_cells == 0);
    JAGE_CHECK(st.hlod_proxy_triangles == s.scene.proxy_triangles);
    settings.hlod = false;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, sources, error));
    JAGE_CHECK(renderer.stats().hlod_proxy_draws == 0 && renderer.stats().hlod_culled_sources == 0 && renderer.stats().visible > 400);
    renderer.remove_hlod_proxies("hlod-scene");
    for (const jage::ecs::Entity e : s.scene.props) s.world.destroy(e);
    s.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(s.world, settings, empty, error));
    // the comparison over the props' footprint (manual 15 "The perceptual metric")
    const Box b = diff_box(sources, empty, settings.width, settings.height);
    JAGE_CHECK(b.x1 > b.x0 + 64 && b.y1 > b.y0 + 8);
    const std::uint32_t w = b.x1 - b.x0 + 1, h = std::max(b.y1 - b.y0 + 1, 11u);
    if (b.y0 + h > settings.height) { std::printf("    footprint at the image edge\n"); JAGE_CHECK(false); return; }
    Box tall = b;
    tall.y1 = b.y0 + h - 1;
    const rn::PerceptualDifference d = rn::perceptual_difference(crop(proxies, settings.width, tall), crop(sources, settings.width, tall), w, h);
    std::printf("    footprint %ux%u: SSIM %.5f, mean delta E %.3f, max %.2f, over 2.0 %.3f%%\n", w, h, d.mssim, d.delta_e_mean, d.delta_e_max, d.delta_e_over * 100);
    // the rule "Far-field proxy" (manual 15): 1.9 times the measured 0.92361, 1.437 and 15.4% of the default budget's bake
    JAGE_CHECK(d.mssim >= 0.85 && d.delta_e_mean <= 2.8 && d.delta_e_over <= 0.30);
}

JAGE_TEST(hlodgpu, a_cell_renders_the_same_image_across_a_floating_origin_move) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(320, 180);
    settings.hlod_switch_distance = 1;
    settings.lod_cross_fade = false;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 200, error));
    renderer.remove_hlod_proxies("hlod-scene");
    for (a::HlodProxy& proxy : s.scene.proxies) {
        proxy.has_frame = true;
        proxy.frame_ecef[0] = 6378137.0;
    }
    JAGE_CHECK(renderer.add_hlod_proxies("hlod-scene", s.scene.proxies, error));
    const jage::ecs::Entity origin = s.world.create<jage::scene::SceneOrigin>();
    s.world.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    jage::scene::OriginWatch watch(s.world);
    (void)watch.moved();
    jage::ecs::Query roots(s.world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {jage::ecs::type_id<jage::ecs::Parent>()}, {}, {}, true});
    s.world.advance_tick();
    s.world.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    JAGE_CHECK(watch.moved());
    for (jage::ecs::ChunkView& v : roots.chunks())
        for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) { t.position = watch.map(t.position); t.rotation = watch.map_rotation(t.rotation); }
    std::vector<std::uint8_t> away, home;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, away, error) && renderer.stats().hlod_proxy_draws == 4);
    jage::ecs::World other;
    other.advance_tick();
    std::vector<std::uint8_t> other_image;
    JAGE_CHECK(renderer.render_to_image(other, settings, other_image, error));
    std::vector<std::uint8_t> reset;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, reset, error) && renderer.stats().hlod_proxy_draws == 4 && mean_abs_diff(away, reset) < 0.5);

    s.world.advance_tick();
    s.world.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    JAGE_CHECK(watch.moved());
    for (jage::ecs::ChunkView& v : roots.chunks())
        for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) { t.position = watch.map(t.position); t.rotation = watch.map_rotation(t.rotation); }
    JAGE_CHECK(renderer.render_to_image(s.world, settings, home, error) && renderer.stats().hlod_proxy_draws == 4);
    JAGE_CHECK(mean_abs_diff(away, home) < 0.5);
}

// Bug: membership from positions rounded to 1/128 m flipped a member on its cell's edge; the bake's member ids keep it to 200 km.
JAGE_TEST(hlodgpu, members_on_their_cells_edges_stay_in_their_baked_cell_up_to_200_km_from_the_bake) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    namespace cg = jage::core::geo;
    const jage::core::Vec3d authored = cg::to_ecef({54.5, 10.5, 0});
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(160, 90);
    settings.hlod_switch_distance = 1;
    settings.lod_cross_fade = false;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 100, error));
    renderer.remove_hlod_proxies("hlod-scene");
    // two props of one mesh: one on the cell's corner, one 1/512 m inside its far corner
    const jage::ecs::Entity first = s.scene.props.front();
    jage::ecs::Entity twin{};
    for (std::size_t i = 1; i < s.scene.props.size() && !twin.valid(); ++i)
        if (s.world.get_read<rn::MeshRenderer>(s.scene.props[i])->mesh.id == s.world.get_read<rn::MeshRenderer>(first)->mesh.id) twin = s.scene.props[i];
    JAGE_CHECK(twin.valid());
    for (const jage::ecs::Entity prop : s.scene.props) s.world.get<rn::MeshRenderer>(prop)->is_static = prop == first || prop == twin;
    const jage::ecs::Entity members[2] = {first, twin};
    const jage::core::Vec3d edges[2] = {{0, 0, 0}, {256.0 - 1.0 / 512, 0, 256.0 - 1.0 / 512}};
    a::HlodProxy proxy;
    proxy.cell_x = 0;
    proxy.cell_z = 0;
    proxy.cell_size = 256;
    proxy.members = 2;
    proxy.has_frame = true;
    proxy.frame_ecef[0] = authored.x; proxy.frame_ecef[1] = authored.y; proxy.frame_ecef[2] = authored.z;
    proxy.bounds_min[0] = 0; proxy.bounds_min[1] = -1; proxy.bounds_min[2] = 0;
    proxy.bounds_max[0] = 256; proxy.bounds_max[1] = 4; proxy.bounds_max[2] = 256;
    for (const jage::ecs::Entity m : members) proxy.member_ids.push_back(s.world.get_read<jage::ecs::StableId>(m)->value);
    std::sort(proxy.member_ids.begin(), proxy.member_ids.end());
    JAGE_CHECK(renderer.add_hlod_proxies("edge", std::span<const a::HlodProxy>(&proxy, 1), error));
    const jage::ecs::Entity origin = s.world.create<jage::scene::SceneOrigin>();
    s.world.get<jage::scene::SceneOrigin>(origin)->frame_ecef = {authored.x, authored.y, authored.z};
    const cg::LocalFrame home = cg::enu_frame_at(authored);
    cg::LocalFrame here = home;
    // each move writes the props and the camera from their authored positions, as the floating origin does
    const auto place = [&](const jage::ecs::Entity e, const jage::core::Vec3d& at) {
        const jage::core::Vec3d c = cg::transfer(home, here, at);
        s.world.get<jage::scene::Transform>(e)->position = {static_cast<float>(c.x), static_cast<float>(c.y), static_cast<float>(c.z)};
    };
    std::vector<std::uint8_t> image;
    std::vector<rn::Renderer::HlodCellView> cells;
    for (const double travel : {0.0, 20000.0, -20000.0, 45000.0, -45000.0, 65500.0, -65500.0, 200000.0, -200000.0}) {
        const cg::GeodesicDirect east = cg::geodesic_direct(54.5, 10.5, 90, travel);
        const jage::core::Vec3d moved = travel == 0 ? authored : cg::to_ecef({east.lat2, east.lon2, 0});
        here = cg::enu_frame_at(moved);
        s.world.advance_tick();
        s.world.get<jage::scene::SceneOrigin>(origin)->ecef = {moved.x, moved.y, moved.z};
        for (int i = 0; i < 2; ++i) place(members[i], edges[i]);
        place(s.scene.camera, {128, 30, -100});
        JAGE_CHECK(renderer.render_to_image(s.world, settings, image, error));
        cells = renderer.hlod_cells();
        std::printf("HLOD members on the cell's edges %+.1f km from the bake: %u members, %u parts, state %u\n", travel / 1000.0, cells.empty() ? 0u : cells[0].members,
                    cells.empty() ? 0u : cells[0].parts, cells.empty() ? 255u : static_cast<unsigned>(cells[0].state));
        JAGE_CHECK(cells.size() == 1 && cells[0].members == 2 && cells[0].parts == 2 && cells[0].state != rn::Renderer::HlodState::Stale);
    }
    // a member moved a metre out of its cell leaves it, and the cell draws its sources
    s.world.advance_tick();
    place(first, {-1, 0, 0});
    JAGE_CHECK(renderer.render_to_image(s.world, settings, image, error));
    cells = renderer.hlod_cells();
    JAGE_CHECK(cells.size() == 1 && cells[0].parts == 1 && cells[0].state == rn::Renderer::HlodState::Stale);
}

// Bug: proxies baked without a frame followed the first SceneOrigin they saw; in a world with an origin they draw nothing.
JAGE_TEST(hlodgpu, proxies_without_a_frame_in_a_world_with_an_origin_draw_none_and_the_sources_draw) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(160, 90);
    settings.hlod_switch_distance = 1;
    settings.lod_cross_fade = false;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 200, error));
    std::vector<std::uint8_t> image;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, image, error) && renderer.stats().hlod_proxy_draws == 4);
    const jage::ecs::Entity origin = s.world.create<jage::scene::SceneOrigin>();
    s.world.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    s.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(s.world, settings, image, error) && renderer.stats().hlod_proxy_draws == 0 && renderer.hlod_frame_refused());
}

// A cell whose proxy reduced to nothing binds no mesh: its set still names the sources' cell in the frame it comes and goes.
JAGE_TEST(hlodgpu, the_sources_follow_a_set_of_empty_proxies_in_the_frame_it_comes_and_goes) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(160, 90);
    settings.hlod_switch_distance = 1;
    settings.lod_cross_fade = false;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 200, error));
    renderer.remove_hlod_proxies("hlod-scene");
    std::vector<a::HlodProxy> empty = s.scene.proxies;
    for (a::HlodProxy& p : empty) { p.vertices.clear(); p.indices.clear(); }
    std::vector<std::uint8_t> bare, image, all;
    const auto culled = [&](std::vector<std::uint8_t>& out) {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, out, error));
        return renderer.stats().hlod_culled_sources;
    };
    JAGE_CHECK(culled(bare) == 0 && culled(bare) == 0 && renderer.stats().cull_compared == 0);
    JAGE_CHECK(renderer.add_hlod_proxies("empty", empty, error));
    const std::uint32_t now = culled(image);
    renderer.bind_impostor(0x5e1ea5e000002756ull, 0);  // no renderer names it: the next frame compares every instance
    const std::uint32_t full = culled(all);
    std::printf("    %u sources culled in the set's first frame, %u with every instance compared\n", now, full);
    JAGE_CHECK(full > 0 && now == full && image == all && image != bare && renderer.stats().hlod_proxy_draws == 0);
    renderer.remove_hlod_proxies("empty");
    JAGE_CHECK(culled(image) == 0 && image == bare);
}

// Bug: the renderer kept the first bake frame it saw: another scene's proxies were refused and a frameless set followed it.
JAGE_TEST(hlodgpu, each_set_follows_its_own_bake_frame_through_a_rebake_and_a_scene_switch) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(160, 90);
    settings.hlod_switch_distance = 1;
    settings.lod_cross_fade = false;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 200, error));
    renderer.remove_hlod_proxies("hlod-scene");
    const std::vector<a::HlodProxy> bare = s.scene.proxies;
    const jage::core::Vec3d frames[2] = {jage::core::geo::to_ecef({54.5, 10.5, 0}), jage::core::geo::to_ecef({48.1, 11.6, 0})};
    std::vector<a::HlodProxy> baked[2] = {bare, bare};
    for (int f = 0; f < 2; ++f)
        for (a::HlodProxy& p : baked[f]) { p.has_frame = true; p.frame_ecef[0] = frames[f].x; p.frame_ecef[1] = frames[f].y; p.frame_ecef[2] = frames[f].z; }
    const jage::ecs::Entity origin = s.world.create<jage::scene::SceneOrigin>();
    std::vector<std::uint8_t> image;
    // the scene's origin on one of the frames, a frame rendered, the proxies it drew
    const auto draws = [&](int f) {
        s.world.advance_tick();
        s.world.get<jage::scene::SceneOrigin>(origin)->ecef = {frames[f].x, frames[f].y, frames[f].z};
        s.world.get<jage::scene::SceneOrigin>(origin)->frame_ecef = {frames[f].x, frames[f].y, frames[f].z};
        JAGE_CHECK(renderer.render_to_image(s.world, settings, image, error));
        return renderer.stats().hlod_proxy_draws;
    };
    JAGE_CHECK(renderer.add_hlod_proxies("scene", baked[0], error) && draws(0) == 4);
    // an ecef edit and a rebake: the same key with another frame
    JAGE_CHECK(renderer.add_hlod_proxies("scene", baked[1], error) && draws(1) == 4 && renderer.hlod_cells().size() == 4);
    // a scene switch: the new scene binds before the old one is released, both naming the same members
    JAGE_CHECK(renderer.add_hlod_proxies("next", baked[0], error) && draws(0) == 4 && renderer.hlod_cells().size() == 8);
    renderer.remove_hlod_proxies("scene");
    JAGE_CHECK(draws(0) == 4 && renderer.hlod_cells().size() == 4 && !renderer.hlod_frame_refused());
    // a set without a frame beside a framed one: refused alone; after it, nothing is left to follow
    JAGE_CHECK(renderer.add_hlod_proxies("bare", bare, error) && draws(0) == 4 && renderer.hlod_frame_refused());
    renderer.remove_hlod_proxies("next");
    JAGE_CHECK(draws(0) == 0 && renderer.hlod_frame_refused());
    renderer.remove_hlod_proxies("bare");
    // streamed sets alike
    JAGE_CHECK(renderer.add_streamed_hlod_set("a", rn::Renderer::prepare_hlod_proxies(baked[0]), error));
    JAGE_CHECK(renderer.add_streamed_hlod_set("b", rn::Renderer::prepare_hlod_proxies(baked[1]), error));
    (void)draws(0);
    JAGE_CHECK(renderer.streamed_hlod().shown == 2 && !renderer.hlod_frame_refused());
    renderer.remove_streamed_hlod_set("a");
    JAGE_CHECK(renderer.add_streamed_hlod_set("bare", rn::Renderer::prepare_hlod_proxies(bare), error));
    (void)draws(1);
    JAGE_CHECK(renderer.streamed_hlod().shown == 1 && renderer.stats().hlod_streamed_shown == 1 && renderer.hlod_frame_refused());
}

// A reduced proxy shades with the main light split from the cluster's other lights (ShEvaluation::Mixed asks for the form).
JAGE_TEST(hlodgpu, a_reduced_proxy_shades_a_directional_fill_under_the_main_lights_shadow) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(1280, 720);
    settings.sun_shadow_cache = false;
    settings.sh_evaluation = rn::ShEvaluation::Mixed;
    settings.msaa = 1;
    settings.contact_shadows = rn::ContactShadowsTier::Off;
    settings.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 520, error, 200));
    s.world.get<rn::Camera>(s.scene.camera)->msaa = 1;
    // no ambient and no reflections: what a pixel holds is the two lights' direct light
    {
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
        rn::Environment* env = s.world.get<rn::Environment>(s.world.create(env_types));
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->ambient_intensity = 0.0f; env->reflection_intensity = 0.0f;
    }
    // the sun from behind the camera, a fill from the side, a slab that only casts over the -x half
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity sun = s.scene.sun, fill = s.world.create(light_types);
    s.world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-50, 180, 0);
    s.world.get<jage::scene::Transform>(fill)->rotation = rn::quat_from_euler_degrees(-35, 135, 0);
    for (const jage::ecs::Entity e : {sun, fill}) { rn::Light* l = s.world.get<rn::Light>(e); l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 3); }
    {
        const std::uint32_t cube = renderer.meshes().add_primitive("hlod-test/fill-slab", rn::make_cube(1));
        rn::GpuMaterial gm;
        gm.sampler = renderer.textures().sampler();
        const std::uint32_t material = renderer.materials().add("hlod-test/fill-slab", gm, "Lit", false, false);
        const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity slab = s.world.create(mesh_types);
        s.world.get<jage::scene::Transform>(slab)->position = {-128, 60, -50};
        s.world.get<jage::scene::Transform>(slab)->scale = {256, 1, 512};
        rn::MeshRenderer* mr = s.world.get<rn::MeshRenderer>(slab);
        mr->mesh.id = 0x2062A1; mr->material.id = 0x2062A2; mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, material);
    }
    auto frame = [&](bool sun_on, bool sun_shadows, bool fill_on, bool option) {
        const float sv = sun_on ? 1.0f : 0.0f, fv = fill_on ? 1.0f : 0.0f;
        rn::Light* sl = s.world.get<rn::Light>(sun);
        sl->color = {sv, sv, sv}; sl->shadows = sun_shadows;
        rn::Light* fl = s.world.get<rn::Light>(fill);
        fl->color = {fv, fv, fv}; fl->shadows = false; fl->use_main_light_shadow = option;
        s.world.advance_tick();
        std::vector<float> out;
        JAGE_CHECK(renderer.render_to_float(s.world, settings, out, error));
        return out;
    };
    // every cell on its proxy, as at the switch distance
    settings.hlod_switch_distance = 0;
    (void)frame(false, true, false, false);
    settings.hlod_switch_distance = nearest(renderer) / (1.0f + settings.hlod_fade_width) - 0.5f;
    rn::fill_test::Frames f;
    f.dark = frame(false, true, false, false);
    f.unshadowed = frame(true, false, false, false);
    f.sun = frame(true, true, false, false);
    JAGE_CHECK(count_state(renderer, rn::Renderer::HlodState::Proxy) == 4 && renderer.stats().hlod_proxy_draws == 4 && renderer.stats().hlod_culled_sources == 600);
    bool reduced = false;
    for (const rn::Bucket& b : renderer.buckets()) if (b.program == rn::Renderer::kHlodProgram) { reduced = true; JAGE_CHECK((b.variant & rn::kLitReduced) != 0); }
    JAGE_CHECK(reduced);
    f.fill_free = frame(true, true, true, false);
    f.fill_main = frame(true, true, true, true);
    // the proxies' pixels: where the frame differs from one without them
    renderer.remove_hlod_proxies("hlod-scene");
    for (const jage::ecs::Entity e : s.scene.props) s.world.destroy(e);
    const std::vector<float> empty = frame(true, false, false, false);
    const rn::fill_test::Counts c = rn::fill_test::count(f, rn::fill_test::differing(f.unshadowed, empty));
    if (!c.holds(16)) c.print("proxies");
    JAGE_CHECK(c.holds(16));
}

JAGE_TEST(hlodgpu, the_band_cross_fades_without_holes) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(320, 180);
    settings.shadow_distance = 0;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 300, error));
    s.world.destroy(s.scene.ground);
    s.world.advance_tick();
    std::vector<std::uint8_t> sources, proxies, fading;
    settings.hlod_fade_width = 2;
    settings.hlod_switch_distance = 1;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, proxies, error));
    const float d = nearest(renderer);
    // the near cells half way through the band, the far ones later in it
    settings.hlod_fade_width = 0.5f;
    settings.hlod_switch_distance = d / 1.25f;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, fading, error));
    const rn::RenderStats st = renderer.stats();
    std::uint32_t behind = 0;
    for (const rn::Renderer::HlodCellView& c : renderer.hlod_cells()) {
        JAGE_CHECK(c.state != rn::Renderer::HlodState::Fading || (c.fade > 0 && c.fade < 1));
        behind += c.state == rn::Renderer::HlodState::Proxy ? c.members : 0;
    }
    JAGE_CHECK(st.hlod_fading_cells == 2 && st.hlod_proxy_draws == 4 && st.hlod_culled_sources == behind && behind > 0);
    settings.hlod = false;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, sources, error));
    settings.hlod = true;
    settings.hlod_switch_distance = 1;
    settings.hlod_fade_width = 0;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, proxies, error));
    JAGE_CHECK(renderer.stats().hlod_proxy_draws == 4 && renderer.stats().hlod_fading_cells == 0);
    // a pixel both cover is covered while they fade: the proxy draws where the sources' dither clips
    const std::uint8_t* clear = sources.data();
    const std::size_t n = static_cast<std::size_t>(settings.width) * settings.height;
    std::size_t both = 0, holes = 0, from_sources = 0, from_proxies = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (same_pixel(sources, i, clear) || same_pixel(proxies, i, clear)) continue;
        ++both;
        if (same_pixel(fading, i, clear)) ++holes;
        const bool ps = fading[i * 4] == sources[i * 4] && fading[i * 4 + 1] == sources[i * 4 + 1] && fading[i * 4 + 2] == sources[i * 4 + 2];
        const bool pp = fading[i * 4] == proxies[i * 4] && fading[i * 4 + 1] == proxies[i * 4 + 1] && fading[i * 4 + 2] == proxies[i * 4 + 2];
        from_sources += ps && !pp ? 1 : 0;
        from_proxies += pp && !ps ? 1 : 0;
    }
    std::printf("    %zu pixels both cover: %zu holes, %zu from the sources, %zu from the proxies\n", both, holes, from_sources, from_proxies);
    JAGE_CHECK(both > 500 && holes == 0 && from_sources > both / 20 && from_proxies > both / 20);
}

JAGE_TEST(hlodgpu, a_cell_whose_members_changed_draws_its_sources) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(160, 90);
    settings.hlod_switch_distance = 1;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 300, error));
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    JAGE_CHECK(renderer.stats().hlod_proxy_draws == 4 && renderer.stats().hlod_stale_cells == 0 && renderer.stats().hlod_culled_sources == 600);
    // one prop leaves: its cell's proxy would still show it, so the cell draws its sources
    const jage::scene::Transform* gone = s.world.get<jage::scene::Transform>(s.scene.props[0]);
    std::int32_t gx = 0, gz = 0;
    a::hlod_cell_of(static_cast<double>(gone->position.x), static_cast<double>(gone->position.z), settings.hlod_cell_size, gx, gz);
    std::uint32_t members = 0;
    for (const rn::Renderer::HlodCellView& c : renderer.hlod_cells()) if (c.x == gx && c.z == gz) members = c.members;
    s.world.destroy(s.scene.props[0]);
    s.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    JAGE_CHECK(renderer.stats().hlod_stale_cells == 1 && renderer.stats().hlod_proxy_draws == 3 && renderer.stats().hlod_culled_sources == 600 - members);
    for (const rn::Renderer::HlodCellView& c : renderer.hlod_cells()) JAGE_CHECK((c.x == gx && c.z == gz) == (c.state == rn::Renderer::HlodState::Stale));
    // the proxies leave with their set: every source draws
    renderer.remove_hlod_proxies("hlod-scene");
    JAGE_CHECK(renderer.hlod_proxy_count() == 0);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.stats().hlod_proxy_draws == 0 && renderer.stats().hlod_culled_sources == 0);
}

JAGE_TEST(hlodgpu, the_debug_view_colours_each_cell_and_the_frames_repeat) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(320, 180);
    settings.hlod_switch_distance = 1;
    settings.debug_view = 12;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 200, error));
    s.world.destroy(s.scene.ground);
    s.world.advance_tick();
    std::vector<std::uint8_t> img, again;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.render_to_image(s.world, settings, again, error));
    JAGE_CHECK(img == again);
    // four proxies, each flat in its cell's colour: four colours over most of the props' pixels
    std::map<std::uint32_t, std::size_t> colours;
    std::size_t covered = 0;
    for (std::size_t i = 0; i < img.size() / 4; ++i) {
        if (same_pixel(img, i, img.data())) continue;
        ++covered;
        ++colours[static_cast<std::uint32_t>(img[i * 4]) << 16 | static_cast<std::uint32_t>(img[i * 4 + 1]) << 8 | img[i * 4 + 2]];
    }
    std::vector<std::size_t> counts;
    for (const auto& [c, n] : colours) counts.push_back(n);
    std::sort(counts.rbegin(), counts.rend());
    JAGE_CHECK(covered > 500 && counts.size() >= 4);
    JAGE_CHECK(counts[0] + counts[1] + counts[2] + counts[3] > covered * 9 / 10);
    // the sources of a cell show its colour dimmed
    settings.hlod = false;
    std::vector<std::uint8_t> sources;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, sources, error));
    std::size_t brighter = 0, dimmer = 0;
    for (std::size_t i = 0; i < img.size() / 4; ++i) {
        if (same_pixel(img, i, img.data()) || same_pixel(sources, i, sources.data())) continue;
        const int lp = img[i * 4] + img[i * 4 + 1] + img[i * 4 + 2], ls = sources[i * 4] + sources[i * 4 + 1] + sources[i * 4 + 2];
        brighter += lp > ls ? 1 : 0;
        dimmer += lp < ls ? 1 : 0;
    }
    JAGE_CHECK(brighter > 10 * (dimmer + 1));
}

JAGE_TEST(hlodgpu, a_streamed_set_draws_until_its_sources_do_and_every_frame_shows_one_of_them) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(320, 180);
    settings.shadow_distance = 0;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 300, error));
    s.world.destroy(s.scene.ground);
    renderer.remove_hlod_proxies("hlod-scene");
    // a chunk's rows leave the picture as a deactivated chunk's do, disabled at once
    const auto rows = [&](bool on) { for (const jage::ecs::Entity e : s.scene.props) s.world.set_enabled(e, on); s.world.advance_tick(); };
    const std::string key = "chunk:000_000";
    std::vector<std::uint8_t> empty, proxies, sources, back;
    rows(false);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, empty, error));
    JAGE_CHECK(renderer.add_streamed_hlod_set(key, rn::Renderer::prepare_hlod_proxies(s.scene.proxies), error));
    JAGE_CHECK(renderer.render_to_image(s.world, settings, proxies, error));
    rn::RenderStats st = renderer.stats();
    // no counted cell and no distance: the set's four proxies draw, nothing stands behind them in the world
    JAGE_CHECK(renderer.hlod_cells().empty() && st.hlod_proxy_draws == 4 && st.hlod_streamed_sets == 1 && st.hlod_streamed_shown == 1 && st.hlod_culled_sources == 0 && st.visible <= 4);
    JAGE_CHECK(st.hlod_streamed_bytes == renderer.streamed_hlod().bytes && st.hlod_streamed_bytes > 0);
    // the activation: rows in and the state set before the frame; that frame draws the sources and no proxy
    rows(true);
    renderer.set_streamed_hlod_sources(key, true);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, sources, error));
    st = renderer.stats();
    JAGE_CHECK(st.hlod_proxy_draws == 0 && st.hlod_streamed_shown == 0 && st.visible >= 400);
    // the deactivation: rows out and the proxy back in the same frame, the image the proxies drew before
    rows(false);
    renderer.set_streamed_hlod_sources(key, false);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, back, error));
    JAGE_CHECK(renderer.stats().hlod_proxy_draws == 4 && back == proxies);
    // the rule of the cross-fade test: a pixel both sources and proxies cover is covered in every frame of the sequence
    const std::size_t n = static_cast<std::size_t>(settings.width) * settings.height;
    const auto covered = [&](const std::vector<std::uint8_t>& img, std::size_t i) { return !(img[i * 4] == empty[i * 4] && img[i * 4 + 1] == empty[i * 4 + 1] && img[i * 4 + 2] == empty[i * 4 + 2]); };
    std::size_t both = 0, holes = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (!covered(sources, i) || !covered(proxies, i)) continue;
        ++both;
        for (const std::vector<std::uint8_t>* f : {&proxies, &sources, &back}) holes += covered(*f, i) ? 0 : 1;
    }
    std::printf("    %zu pixels both cover, %zu holes over three frames\n", both, holes);
    JAGE_CHECK(both > 500 && holes == 0);
    // a state set while the set is away holds when it comes back, as a set uploaded after its chunk activated
    renderer.remove_streamed_hlod_set(key);
    renderer.set_streamed_hlod_sources(key, true);
    rows(true);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, sources, error));
    JAGE_CHECK(renderer.add_streamed_hlod_set(key, rn::Renderer::prepare_hlod_proxies(s.scene.proxies), error));
    JAGE_CHECK(renderer.render_to_image(s.world, settings, back, error));
    JAGE_CHECK(renderer.stats().hlod_proxy_draws == 0 && renderer.stats().hlod_streamed_sets == 1 && back == sources);
}

// Rows entering past the store's budget: the chunk's proxies draw until the rows' last record is up, then the rows; never neither.
JAGE_TEST(hlodgpu, a_chunk_entering_past_the_store_budget_keeps_its_proxies_until_its_records_are_up) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(320, 180);
    settings.shadow_distance = 0;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 300, error));
    s.world.destroy(s.scene.ground);
    renderer.remove_hlod_proxies("hlod-scene");
    const auto rows = [&](bool on) { for (const jage::ecs::Entity e : s.scene.props) s.world.set_enabled(e, on); s.world.advance_tick(); };
    const std::string key = "chunk:000_000";
    std::vector<std::uint8_t> proxies, sources, img;
    // the frames without a budget: the proxies alone, then the rows alone
    rows(false);
    JAGE_CHECK(renderer.add_streamed_hlod_set(key, rn::Renderer::prepare_hlod_proxies(s.scene.proxies), error));
    JAGE_CHECK(renderer.render_to_image(s.world, settings, proxies, error));
    const std::uint32_t records = renderer.stats().store_records;
    rows(true);
    renderer.set_streamed_hlod_sources(key, true);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, sources, error));
    const std::uint32_t row_records = renderer.stats().store_records - records + 4;  // the set's four proxy records went with it
    rows(false);
    renderer.set_streamed_hlod_sources(key, false);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && img == proxies);
    // the same activation with room for 32 records a frame
    constexpr std::uint64_t kBudget = 32 * sizeof(rn::GpuInstance);
    settings.store_upload_budget = kBudget;
    rows(true);
    renderer.set_streamed_hlod_sources(key, true);
    std::uint32_t frames = 0, waited = 0;
    std::uint64_t most = 0;
    bool proxies_held = true;
    for (; frames < 64; ++frames) {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        const rn::RenderStats& st = renderer.stats();
        most = std::max(most, st.store_bytes);
        if (st.store_waiting == 0) break;
        ++waited;
        proxies_held = proxies_held && st.hlod_streamed_shown == 1 && st.hlod_proxy_draws == 4 && img == proxies;
    }
    const rn::RenderStats st = renderer.stats();
    std::printf("    %u rows' records entered after %u frames of proxies, %llu bytes a frame at most against %llu\n", row_records, waited, static_cast<unsigned long long>(most), static_cast<unsigned long long>(kBudget));
    JAGE_CHECK(waited >= 2 && proxies_held && most <= kBudget);
    JAGE_CHECK(st.hlod_streamed_shown == 0 && st.hlod_proxy_draws == 0 && img == sources);
    // leaving: the rows' slots go and the proxies come back in the same frame
    rows(false);
    renderer.set_streamed_hlod_sources(key, false);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    JAGE_CHECK(renderer.stats().store_left >= row_records && renderer.stats().hlod_proxy_draws == 4 && img == proxies);
}

// A project's own far object in place of the proxies (manual 41, "Stand-ins"): the same switch, with the same wait for the rows' records.
JAGE_TEST(hlodgpu, an_undrawn_entity_draws_until_the_rows_that_replace_it_are_up_and_comes_back_when_they_go) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::RenderSettings settings = rn::hlod_scene_settings(320, 180);
    settings.shadow_distance = 0;
    Small s;
    JAGE_CHECK(build_small(renderer, s, settings, 300, error));
    s.world.destroy(s.scene.ground);
    renderer.remove_hlod_proxies("hlod-scene");
    const jage::ecs::Entity far = s.world.instantiate(s.scene.props.front());
    s.world.get<jage::scene::Transform>(far)->position = {0, 0, 0};
    s.world.get<jage::scene::Transform>(far)->scale = {60, 60, 60};
    const auto rows = [&](bool on) { for (const jage::ecs::Entity e : s.scene.props) s.world.set_enabled(e, on); s.world.advance_tick(); };
    const std::uint64_t ids[1] = {far.id()};
    std::vector<std::uint8_t> stand_in, sources, img;
    rows(false);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, stand_in, error));
    s.world.set_enabled(far, false);
    rows(true);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, sources, error) && sources != stand_in);
    // without a budget the switch is one frame each way
    s.world.set_enabled(far, true);
    s.world.advance_tick();
    renderer.set_entities_drawn(s.world.id(), ids, false);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && img == sources);
    rows(false);
    renderer.set_entities_drawn(s.world.id(), ids, true);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && img == stand_in);
    // with room for 32 records a frame it draws alone until the rows' last record is up
    settings.store_upload_budget = 32 * sizeof(rn::GpuInstance);
    rows(true);
    renderer.set_entities_drawn(s.world.id(), ids, false);
    std::uint32_t waited = 0;
    bool alone = true;
    for (; waited < 64; ++waited) {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        if (renderer.stats().store_waiting == 0) break;
        alone = alone && img == stand_in;
    }
    std::printf("    the stand-in drew alone for %u frames\n", waited);
    JAGE_CHECK(waited >= 2 && alone && img == sources);
    rows(false);
    renderer.set_entities_drawn(s.world.id(), ids, true);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && img == stand_in);
}

JAGE_TEST(hlodgpu, a_proxy_baked_from_no_receive_shadows_meshes_stays_lit_inside_a_directional_shadow) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("hlod-tests", true);
    if (!jage::test::require_graphics_device(dev, "HLOD rendering")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::link_renderer_components();
    jage::scene::link_builtin_components();

    auto make_quad_prim = [](float half) {
        jage::assets::MeshPrimitive pr;
        pr.name = "quad";
        pr.positions = {{-half, 0, -half}, {half, 0, -half}, {half, 0, half}, {-half, 0, half}};
        pr.normals = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
        pr.uv0 = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        pr.indices = {0, 2, 1, 0, 3, 2};
        pr.bounds_min = {-half, 0, -half};
        pr.bounds_max = {half, 0, half};
        jage::assets::generate_tangents(pr);
        return pr;
    };
    const jage::assets::MeshPrimitive quad_prim = make_quad_prim(2.0f);
    const std::uint32_t plane = renderer.meshes().add_primitive("hlod/recv-plane", quad_prim);
    const std::uint32_t caster_plane = renderer.meshes().add_primitive("hlod/recv-caster", make_quad_prim(12.0f));
    rn::GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.7f;
    const std::uint32_t mat = renderer.materials().add("hlod/recv-mat", m, "Lit", false, false);
    const std::uint64_t mesh_id = 610001, caster_mesh_id = 610002, mat_id = 610010;
    renderer.bind_mesh(mesh_id, plane);
    renderer.bind_mesh(caster_mesh_id, caster_plane);
    renderer.bind_material(mat_id, mat);

    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};

    jage::ecs::World w;
    auto add_static = [&](float x, bool recv) {
        const jage::ecs::Entity e = w.create(mesh_types);
        w.get<jage::scene::Transform>(e)->position = {x, 0, 0};
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
        mr->mesh.id = mesh_id; mr->material.id = mat_id;
        mr->is_static = true;
        mr->receive_shadows = recv;
        mr->shadow_casting_mode = rn::ShadowCastingMode::Off;
        return e;
    };
    // Two separate 10m cells: cell (-1, 0) at x=-5 receives shadows; cell (0, 0) at x=+5 does not.
    const jage::ecs::Entity left_e = add_static(-5.0f, true);
    const jage::ecs::Entity right_e = add_static(5.0f, false);
    const jage::ecs::Entity caster = w.create(mesh_types);
    w.get<jage::scene::Transform>(caster)->position = {0, 2.0f, 0};
    rn::MeshRenderer* cmr = w.get<rn::MeshRenderer>(caster);
    cmr->mesh.id = caster_mesh_id; cmr->material.id = mat_id;
    cmr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;

    const jage::ecs::Entity light = w.create(light_types);
    w.get<jage::scene::Transform>(light)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Light* dl = w.get<rn::Light>(light);
    dl->kind = rn::LightKind::Directional; rn::set_reference_intensity(*dl, 3.0f); dl->shadows = true;
    const jage::ecs::Entity camera = w.create(cam_types);
    w.get<jage::scene::Transform>(camera)->position = {0, 20, 0};
    w.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Camera* cam = w.get<rn::Camera>(camera);
    cam->fov = 60; cam->msaa = 1; cam->clear_flags = rn::CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1};
    w.advance_tick();

    // Bake two HLOD cells matching the two static meshes (cell (-1,0) receive_shadows=true, cell (0,0) receive_shadows=false).
    jage::assets::ImpostorPart src;
    src.mesh = quad_prim;
    src.surface.base_color[0] = src.surface.base_color[1] = src.surface.base_color[2] = 0.7f;
    src.surface.base_color[3] = 1.0f;
    src.surface.smoothness = 0.5f;
    std::vector<jage::assets::ImpostorPart> sources{src};
    std::vector<jage::core::Sha256> digests{jage::core::sha256(std::string_view("quad"))};
    std::vector<rn::HlodPart> parts(2);
    parts[0].source = 0; parts[0].world.m[12] = -5.0f; parts[0].casts = false; parts[0].receive_shadows = true;
    parts[1].source = 0; parts[1].world.m[12] =  5.0f; parts[1].casts = false; parts[1].receive_shadows = false;
    jage::assets::HlodSettings hs;
    hs.cell_size = 10.0f;
    hs.triangle_budget = 64;
    const std::vector<rn::HlodCellPlan> plans = rn::plan_hlod_cells(parts, digests, hs);
    std::vector<jage::assets::HlodProxy> proxies;
    std::vector<double> ms;
    JAGE_CHECK(rn::bake_hlod_plans(sources, parts, plans, hs, proxies, ms, error));
    JAGE_CHECK(proxies.size() == 2);

    rn::RenderSettings rs;
    rs.width = 64; rs.height = 64; rs.msaa = 1; rs.shadows = true; rs.shadow_distance = 50;
    rs.hlod = true; rs.hlod_switch_distance = 1.0f; rs.lod_cross_fade = false;

    auto check_frame = [&](const char* label) {
        std::vector<float> rgba;
        JAGE_CHECK(renderer.render_to_float(w, rs, rgba, error));
        auto sample = [&](int px, int py) {
            const float* q = &rgba[(static_cast<std::size_t>(py) * rs.width + static_cast<std::size_t>(px)) * 4];
            return q[0] + q[1] + q[2];
        };
        const float left = sample(18, 32);
        const float right = sample(46, 32);
        std::printf("    hlod %s: shadowed=%.4f no_recv=%.4f proxy_draws=%u\n", label, static_cast<double>(left), static_cast<double>(right), renderer.stats().hlod_proxy_draws);
        JAGE_CHECK(renderer.stats().hlod_proxy_draws == 2u);
        JAGE_CHECK(right > 0.1f && right > left * 2.0f);
    };

    // 1. Ordinary cell proxies (append_hlod_proxies)
    JAGE_CHECK(renderer.add_hlod_proxies("hlod-recv", proxies, error));
    check_frame("ordinary");
    renderer.remove_hlod_proxies("hlod-recv");

    // 2. Streamed proxies (add_streamed_hlod_set)
    w.set_enabled(left_e, false);
    w.set_enabled(right_e, false);
    w.advance_tick();
    JAGE_CHECK(renderer.add_streamed_hlod_set("hlod-recv-streamed", rn::Renderer::prepare_hlod_proxies(proxies), error));
    check_frame("streamed");
    renderer.remove_streamed_hlod_set("hlod-recv-streamed");
}

namespace {
// a successful run of the CLI that writes a JSON report, and the report
bool run_report(std::span<const std::string_view> args, const std::string& report, jage::core::json::Value& out) {
    p::ProcessResult res;
    std::string text;
    jage::core::json::ParseError perr;
    return jage::test::run_process(JAGE_CLI_BINARY, args, res) && p::read_text(report, text) && jage::core::json::parse(text, out, perr);
}
std::int64_t field(const std::string& json_text, const char* key) {
    jage::core::json::Value v;
    jage::core::json::ParseError perr;
    const jage::core::json::Value* f = jage::core::json::parse(json_text, v, perr) ? v.find(key) : nullptr;
    return f != nullptr ? f->as_int() : -1;
}
}  // namespace

JAGE_TEST(hlodcli, a_world_bakes_per_chunk_against_each_chunks_files_and_rebakes_only_a_changed_chunk) {
    const jage::test::TempDir dir_tmp_3("hlod-world", false), dir_tmp_away("hlod-world-away", false);
    const std::string& dir = dir_tmp_3.path();
    jage::scene::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 512;
    spec.entities = jage::scene::Distribution{20, 20, 20, 20, 61};
    spec.colliders = jage::scene::Distribution{10, 10, 10, 10, 31};
    spec.render = {std::string(JAGE_ASSET_FIXTURES) + "/model/scene.glb", std::string(JAGE_ASSET_FIXTURES) + "/model/crate_albedo.png"};
    spec.render_copies = 2;
    jage::scene::WorldReport generated;
    std::string error;
    { const bool held = jage::scene::generate_synthetic_world(dir, spec, generated, error); JAGE_CHECK(held); if (!held) { std::printf("    %s\n", error.c_str()); return; } }
    p::ProcessResult res;
    const std::string_view scan[] = {"assets", "scan", "--project", dir};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan, res));
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    const std::string report = p::join(dir, "bake.json");
    const std::string_view bake[] = {"hlod", "bake", dir, "world", "--report", report};
    jage::core::json::Value first, second, third;
    JAGE_CHECK(run_report(bake, report, first));
    const auto num = [](const jage::core::json::Value& v, const char* k) { const jage::core::json::Value* f = v.find(k); return f != nullptr ? f->as_int() : -1; };
    // four chunks of 512 m, each in cells of 256 m, every static render entity merged
    JAGE_CHECK(num(first, "chunks") == 4 && num(first, "chunks_written") == 4 && num(first, "cells") >= 4 && num(first, "cells") <= 16 && num(first, "cells_baked") == num(first, "cells") && num(first, "static_parts") > 0 && num(first, "kept_sources") == 0);
    std::vector<std::string> keys;
    {
        jage::scene::Document world;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(world.load(scene_dir(project, "world"), issues));
        for (std::uint32_t k = 0; k < 4; ++k) keys.push_back(world.grid().key_of(k % 2, k / 2));
    }
    // each chunk's index names the digest of the chunk's files it was baked from
    std::vector<std::string> before;
    for (const std::string& key : keys) {
        std::string text;
        JAGE_CHECK(p::read_text(p::join(p::join(p::join(scene_dir(project, "world"), "hlod"), key), "index.json"), text));
        JAGE_CHECK(text.find(jage::scene::directory_digest(scene_dir(project, "world/" + key)).hex()) != std::string::npos);
        // and the assets whose data its cells carry: the palette's models, materials and textures
        const std::size_t sources = text.find("\"sources\"");
        JAGE_CHECK(sources != std::string::npos && text.find("streaming/mesh_", sources) != std::string::npos && text.find("streaming/material_", sources) != std::string::npos &&
                   text.find("streaming/texture_", sources) != std::string::npos);
        before.push_back(text);
    }
    // nothing changed: nothing baked, nothing written
    JAGE_CHECK(run_report(bake, report, second) && num(second, "cells_baked") == 0 && num(second, "chunks_written") == 0 && num(second, "bytes") == num(first, "bytes"));
    // one entity of the first chunk moved: that chunk's index and only cells of that chunk again
    {
        const std::string chunk_dir = scene_dir(project, "world/" + keys[0]);
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(chunk_dir, issues));
        jage::core::json::Value tr;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(R"({"position": [100.5, 0, 100.5], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]})", tr, perr));
        for (const jage::scene::LocalId id : doc.all()) if (doc.find(id)->components.contains("MeshRenderer")) { doc.find(id)->components["Transform"] = tr; break; }
        JAGE_CHECK(doc.save(chunk_dir, issues, false));
    }
    JAGE_CHECK(run_report(bake, report, third) && num(third, "chunks_written") == 1 && num(third, "cells_baked") >= 1 && num(third, "cells_baked") <= 4);
    for (std::size_t k = 1; k < keys.size(); ++k) {
        std::string text;
        JAGE_CHECK(p::read_text(p::join(p::join(p::join(scene_dir(project, "world"), "hlod"), keys[k]), "index.json"), text) && text == before[k]);
    }
#if !defined(_WIN32)
    // a kept cell that is a link out with the very bytes it had: not kept, and its bake refuses to write through the link
    {
        const std::string chunk_hlod = p::join(p::join(scene_dir(project, "world"), "hlod"), keys[2]);
        std::vector<p::FileInfo> cells;
        JAGE_CHECK(p::list_directory(chunk_hlod, cells));
        std::string cell;
        for (const p::FileInfo& f : cells) if (cell.empty() && p::extension(f.name) == ".jagehlod") cell = p::join(chunk_hlod, f.name);
        const std::string outside = p::join(dir_tmp_away.path(), "kept.jagehlod");
        std::vector<std::uint8_t> bytes, after;
        JAGE_CHECK(!cell.empty() && p::create_directories(dir_tmp_away.path()) && p::read_file(cell, bytes) && p::write_file(outside, bytes) && p::remove_file(cell));
        JAGE_CHECK(::symlink(outside.c_str(), cell.c_str()) == 0);
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res, 1) && res.stdout_text.find("outside its root") != std::string::npos);
        JAGE_CHECK(p::is_link(cell) && p::read_file(outside, after) && after == bytes);
        JAGE_CHECK(p::remove_file(cell) && p::write_file(cell, bytes));
    }
#endif
    const std::string_view info[] = {"hlod", "info", dir, "world"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, info, res) && res.stdout_text.find("4 chunks") != std::string::npos);
    // a chunk's hlod folder that links out of the project: the bake neither sweeps nor writes there
    const std::string chunk_hlod = p::join(p::join(scene_dir(project, "world"), "hlod"), keys[1]);
    const std::string away = p::join(dir_tmp_away.path(), "hlod-chunk");
    JAGE_CHECK(p::create_directories(dir_tmp_away.path()) && p::rename(chunk_hlod, away) && p::write_text(p::join(away, "c9_9.jagehlod"), "stale") && p::create_directory_link(away, chunk_hlod));
    std::string index_before;
    JAGE_CHECK(p::read_text(p::join(away, "index.json"), index_before));
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        const std::string chunk_dir = scene_dir(project, "world/" + keys[1]);
        JAGE_CHECK(doc.load(chunk_dir, issues));
        for (const jage::scene::LocalId id : doc.all()) if (doc.find(id)->components.contains("MeshRenderer")) { doc.destroy(id); break; }
        JAGE_CHECK(doc.save(chunk_dir, issues, false));
    }
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res, 1));
    std::string stale, index_after;
    JAGE_CHECK(p::read_text(p::join(away, "c9_9.jagehlod"), stale) && stale == "stale" && p::read_text(p::join(away, "index.json"), index_after) && index_after == index_before);
    // a folder of no chunk that links out: kept with an issue, the folder it points at untouched
    JAGE_CHECK(p::remove_link(chunk_hlod) && p::create_directories(chunk_hlod));
    const std::string gone_away = p::join(dir_tmp_away.path(), "gone");
    JAGE_CHECK(p::create_directories(gone_away) && p::write_text(p::join(gone_away, "keep.txt"), "keep") && p::create_directory_link(gone_away, p::join(p::join(scene_dir(project, "world"), "hlod"), "999_999")));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res) && p::is_link(p::join(p::join(scene_dir(project, "world"), "hlod"), "999_999")));
    std::string kept;
    JAGE_CHECK(p::read_text(p::join(gone_away, "keep.txt"), kept) && kept == "keep");
    // jage hlod info reads nothing through that link: it names the refusal and fails
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, info, res, 1) && res.stdout_text.find("999_999") != std::string::npos && res.stdout_text.find("outside its root") != std::string::npos);
    // a chunk whose objects folder links to another place inside the project: the bake records the digest the pack takes
    {
        const std::string chunk_dir = scene_dir(project, "world/" + keys[3]), shared = p::join(dir, "shared/objects");
        JAGE_CHECK(p::create_directories(p::join(dir, "shared")) && p::rename(p::join(chunk_dir, "objects"), shared) && p::create_directory_link(shared, p::join(chunk_dir, "objects")));
        const std::string_view pack[] = {"streaming", "pack", dir, "world", "--target", "client"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res));
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, pack, res) && res.stdout_text.find(" 0 baked from older files") != std::string::npos);
        // the link's target edited: that chunk is stale until its hlod is baked again
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(chunk_dir, issues) && !doc.roots().empty());
        doc.find(doc.roots().front())->name = "edited through the link";
        JAGE_CHECK(doc.save(chunk_dir, issues, false) && p::is_link(p::join(chunk_dir, "objects")));
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, pack, res) && res.stdout_text.find(" 1 baked from older files") != std::string::npos);
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res));
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, pack, res) && res.stdout_text.find(" 0 baked from older files") != std::string::npos);
        (void)p::remove_link(p::join(chunk_dir, "objects"));
    }
    // Bug: the bake took the origin's ecef as its frame, and a version 2 document without a frame baked without a word
    {
        const std::string world_dir = scene_dir(project, "world");
        const auto vec = [](double x, double y, double z) { return jage::core::json::Value(jage::core::json::Array{jage::core::json::Value(x), jage::core::json::Value(y), jage::core::json::Value(z)}); };
        const auto with_origin = [&](bool framed) {
            jage::scene::Document doc;
            std::vector<jage::scene::Issue> issues;
            JAGE_CHECK(doc.load(world_dir, issues));
            const jage::scene::Entity* held = doc.find_name("Origin");
            jage::scene::Entity& at = held != nullptr ? *doc.find(held->id) : doc.create("Origin", {});
            jage::core::json::Value o(jage::core::json::Object{{"$v", jage::core::json::Value(std::int64_t{2})}, {"ecef", vec(6378137.0, 0, 0)}});
            if (framed) o.set("frame_ecef", vec(6378000.0, 41000.0, 0));
            at.components["WorldOrigin"] = std::move(o);
            JAGE_CHECK(doc.save(world_dir, issues, false));
        };
        with_origin(true);
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res));
        std::string text;
        jage::core::json::Value index_json;
        jage::core::json::ParseError perr;
        a::HlodIndex index;
        JAGE_CHECK(p::read_text(p::join(p::join(p::join(world_dir, "hlod"), keys[0]), "index.json"), text) && jage::core::json::parse(text, index_json, perr) && a::parse_hlod_index(index_json, index, error));
        JAGE_CHECK(index.has_frame && index.frame_ecef[0] == 6378000.0 && index.frame_ecef[1] == 41000.0 && index.frame_ecef[2] == 0);
        with_origin(false);
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res, 1) && (res.stdout_text + res.stderr_text).find("authored frame_ecef") != std::string::npos);
    }
    (void)p::remove_directory(dir);
}

// jage hlod bake of a scene whose hlod folder links out of the project: refused, and the folder it points at stays as it was.
JAGE_TEST(hlodcli, a_scene_bake_through_an_hlod_link_out_is_refused_and_the_folder_stays) {
    const jage::test::TempDir dir_tmp("hlod-scene-link", false);
    const std::string dir = p::join(dir_tmp.path(), "project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "Hlod", error));
    const std::string away = p::join(dir_tmp.path(), "away");
    JAGE_CHECK(p::create_directories(away) && p::write_text(p::join(away, "c9_9.jagehlod"), "stale") && p::write_text(p::join(away, "index.json"), "keep"));
    JAGE_CHECK(p::create_directory_link(away, p::join(dir, "scenes/main/hlod")));
    p::ProcessResult res;
    const std::string_view bake[] = {"hlod", "bake", dir, "main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res, 1));
    std::string stale, index;
    JAGE_CHECK(p::read_text(p::join(away, "c9_9.jagehlod"), stale) && stale == "stale" && p::read_text(p::join(away, "index.json"), index) && index == "keep");
}

JAGE_TEST(hlodcli, the_holes_command_finds_a_pixel_both_views_cover_and_the_frame_does_not) {
    const jage::test::TempDir dir_tmp_4("image-holes", false);
    const std::string& dir = dir_tmp_4.path();
    JAGE_CHECK(p::create_directories(dir));
    // empty sky, sources over the left half, proxies over the middle; the frame shows sources left and proxies right of x 8
    const auto image = [&](const char* name, auto cover) {
        a::Image img;
        img.width = 16; img.height = 4; img.format = a::PixelFormat::RGBA8;
        for (std::uint32_t y = 0; y < 4; ++y) for (std::uint32_t x = 0; x < 16; ++x) {
            const bool c = cover(x, y);
            const std::uint8_t px[4] = {static_cast<std::uint8_t>(c ? 200 : 40), static_cast<std::uint8_t>(c ? 90 : 120), 200, 255};
            img.pixels.insert(img.pixels.end(), px, px + 4);
        }
        const std::string path = p::join(dir, name);
        JAGE_CHECK(p::write_file(path, a::encode_png(img)));
        return path;
    };
    const std::string empty = image("empty.png", [](std::uint32_t, std::uint32_t) { return false; });
    const std::string sources = image("sources.png", [](std::uint32_t x, std::uint32_t) { return x < 8; });
    const std::string proxies = image("proxies.png", [](std::uint32_t x, std::uint32_t) { return x >= 4 && x < 12; });
    const std::string whole = image("whole.png", [](std::uint32_t x, std::uint32_t) { return x < 12; });
    const std::string holed = image("holed.png", [](std::uint32_t x, std::uint32_t y) { return x < 12 && !(x == 6 && y == 2); });
    p::ProcessResult res;
    const std::string_view pass[] = {"image", "holes", whole, sources, proxies, empty, "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, pass, res, 0));
    JAGE_CHECK(field(res.stdout_text, "both") == 16 && field(res.stdout_text, "holes") == 0);
    const std::string_view fail[] = {"image", "holes", holed, sources, proxies, empty, "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, fail, res, 3));
    JAGE_CHECK(field(res.stdout_text, "holes") == 1 && field(res.stdout_text, "both") == 16);
    (void)p::remove_directory(dir);
}
