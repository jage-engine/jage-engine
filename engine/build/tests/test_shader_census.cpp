// jage build's shader census (manual 28, "Precompiled shaders"): its setting, where it runs, and what its requests become.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "jage/build/metal_library.hpp"
#include "parked_files.hpp"
#include "shader_census.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace d = jage::build::detail;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sh = jage::shaders;

namespace {

j::Value parse(std::string_view text) {
    j::Value v;
    j::ParseError e;
    (void)j::parse(text, v, e);
    return v;
}

struct Census {
    std::vector<d::CensusRun> runs;
    std::vector<std::vector<std::string>> keywords;
    std::string error;
    bool ok = false;
};
Census runs_of(std::string_view spec, const std::string& project, const std::vector<std::string>& presets = {"low", "medium", "high"}) {
    Census c;
    const j::Value v = parse(spec);
    c.ok = d::census_runs(spec.empty() ? nullptr : &v, project, {"Cave"}, presets, c.runs, c.keywords, c.error);
    return c;
}

jage::test::TempDir scratch(const char* name) { return jage::test::TempDir(std::string("shader-census-") + name, false); }

}  // namespace

JAGE_TEST(shader_census, the_setting_gives_the_runs_and_refuses_what_it_does_not_know) {
    const jage::test::TempDir project_dir = scratch("setting");
    const std::string& project = project_dir.path();
    JAGE_CHECK(p::create_directories(p::join(project, "scripts")) && p::write_text(p::join(project, "scripts/census.json"), "[]\n"));
    // without a setting: the boot scenes and every other scene, each at the three tiers for 3 frames
    const Census plain = runs_of("", project);
    JAGE_CHECK(plain.ok && plain.runs.size() == 6 && plain.keywords.empty());
    JAGE_CHECK(plain.runs[0].scene.empty() && plain.runs[0].tier == "low" && plain.runs[0].frames == 3 && plain.runs[5].scene == "Cave" && plain.runs[5].tier == "high");
    // a profile's own tier list: every preset it offers, a project's own tier among them, and only those
    const Census own = runs_of("", project, {"low", "night"});
    JAGE_CHECK(own.ok && own.runs.size() == 4 && own.runs[1].tier == "night" && !runs_of(R"({"tiers": ["high"]})", project, {"low", "night"}).ok);
    const Census set = runs_of(R"({"frames": 5, "tiers": ["high", "medium", "low"], "keywords": [["_ALPHATEST_ON", "!_EMISSION"]],
        "runs": [{"scene": "Cave", "tier": "low", "frames": 9, "input": "scripts/census.json", "arguments": ["--seed", "7"]}]})", project);
    JAGE_CHECK(set.ok && set.runs.size() == 7 && set.runs[0].tier == "high" && set.runs[0].frames == 5);
    const d::CensusRun& declared = set.runs[6];
    JAGE_CHECK(declared.scene == "Cave" && declared.tier == "low" && declared.frames == 9 && declared.input == p::join(project, "scripts/census.json") && declared.arguments == std::vector<std::string>({"--seed", "7"}));
    JAGE_CHECK(set.keywords.size() == 1 && set.keywords[0] == std::vector<std::string>({"_ALPHATEST_ON", "!_EMISSION"}));
    // the keyword sets are part of what the census key hashes
    JAGE_CHECK(d::census_text(set.runs, set.keywords) != d::census_text(set.runs, {}));
    // a tier list never leaves out a tier the build ships
    JAGE_CHECK(runs_of(R"({"tiers": []})", project).error.find("leaves out low") != std::string::npos);
    JAGE_CHECK(runs_of(R"({"tiers": ["high"]})", project).error.find("leaves out low") != std::string::npos);
    JAGE_CHECK(runs_of(R"({"tiers": ["low", "low", "medium", "high"]})", project).error.find("names low twice") != std::string::npos);
    // refused, each with its reason
    JAGE_CHECK(runs_of(R"({"bogus": 1})", project).error == "build.shader_census has no member bogus (frames, tiers, runs, skip_scenes, scripted_only, keywords, flipped_materials)");
    JAGE_CHECK(runs_of(R"({"tiers": ["ultra"]})", project).error.find("names ultra") != std::string::npos);
    JAGE_CHECK(runs_of(R"({"frames": 0})", project).error.find("a count of 1 or more") != std::string::npos);
    JAGE_CHECK(runs_of(R"({"runs": [{"input": "../census.json"}]})", project).error.find("not a file inside the project") != std::string::npos);
    JAGE_CHECK(runs_of(R"({"runs": [{"input": "scripts/absent.json"}]})", project).error.find("does not exist") != std::string::npos);
    JAGE_CHECK(runs_of(R"({"runs": [{"speed": 2}]})", project).error.find("run has no member speed") != std::string::npos);
    // a run of the renderer's test scene plays it with --test-scene and is part of the key
    const Census scene = runs_of(R"({"runs": [{"test_scene": true}]})", project);
    JAGE_CHECK(scene.ok && scene.runs.size() == 7 && scene.runs.back().test_scene && !scene.runs.front().test_scene);
    JAGE_CHECK(d::census_text(scene.runs, {}) != d::census_text(runs_of(R"({"runs": [{}]})", project).runs, {}));
    JAGE_CHECK(runs_of(R"({"runs": [{"test_scene": 1}]})", project).error == "build.shader_census run test_scene is true or false");
    JAGE_CHECK(runs_of(R"({"keywords": ["_ALPHATEST_ON"]})", project).error.find("a list of keyword sets") != std::string::npos);
    const Census flipped = runs_of(R"({"flipped_materials": ["0123456789ABCDEF", "fedcba9876543210"]})", project);
    JAGE_CHECK(flipped.ok);
    std::vector<d::CensusRun> fl_runs;
    std::vector<std::vector<std::string>> fl_kw;
    std::vector<std::string> fl_ids;
    std::string fl_err;
    jage::core::json::Value fl_val;
    jage::core::json::ParseError fl_pe;
    JAGE_CHECK(jage::core::json::parse(R"({"flipped_materials": ["fedcba9876543210", "0123456789ABCDEF"]})", fl_val, fl_pe));
    JAGE_CHECK(d::census_runs(&fl_val, project, {"Cave"}, {"low", "medium", "high"}, fl_runs, fl_kw, fl_err, &fl_ids));
    JAGE_CHECK((fl_ids == std::vector<std::string>{"0123456789abcdef", "fedcba9876543210"}));
    JAGE_CHECK(d::census_text(fl_runs, fl_kw, fl_ids) != d::census_text(fl_runs, fl_kw, {}));
    JAGE_CHECK(!runs_of(R"({"flipped_materials": "0123456789abcdef"})", project).ok);
    JAGE_CHECK(!runs_of(R"({"flipped_materials": [123]})", project).ok);
    JAGE_CHECK(!runs_of(R"({"flipped_materials": ["012345"]})", project).ok);
    JAGE_CHECK(!runs_of(R"({"flipped_materials": ["0123456789abcdeg"]})", project).ok);
    JAGE_CHECK(runs_of(R"({"flipped_materials": ["0123456789abcdef", "0123456789ABCDEF"]})", project).error.find("twice") != std::string::npos);
    JAGE_CHECK(p::remove_directory(project));
}

JAGE_TEST(shader_census, a_script_can_cover_one_scene_or_the_whole_project_at_each_tier) {
    const auto dir = scratch("selection");
    const std::string& project = dir.path();
    JAGE_CHECK(p::create_directories(project) && p::write_text(p::join(project, "tour.json"), "[]\n"));
    std::vector<std::string> scenes;
    for (int i = 1; i < 35; ++i) scenes.push_back("Room" + std::to_string(i));
    const auto plan = [&](std::string_view spec) {
        Census c;
        const j::Value v = parse(spec);
        c.ok = d::census_runs(&v, project, scenes, {"a", "b", "c", "d", "e"}, c.runs, c.keywords, c.error);
        return c;
    };
    const Census all = plan("{}");
    JAGE_CHECK(all.ok && all.runs.size() == 175);
    const Census some = plan(R"({"skip_scenes":["Room1","Room33"],"runs":[{"scene":"Room1","input":"tour.json"}]})");
    JAGE_CHECK(some.ok && some.runs.size() == 166 && some.runs.front().scene.empty());
    if (some.runs.size() != 166) return;
    JAGE_CHECK(some.runs[5].scene == "Room2" && some.runs[164].scene == "Room34" && some.runs.back().scene == "Room1" && some.runs.back().tier.empty());
    JAGE_CHECK(std::ranges::none_of(some.runs, [](const d::CensusRun& run) { return run.scene == "Room33"; }));
    const Census tour = plan(R"({"scripted_only":true,"runs":[{"frames":90,"input":"tour.json","arguments":["tour"]}]})");
    JAGE_CHECK(tour.ok && tour.runs.size() == 5 && tour.runs.front().tier == "a" && tour.runs.back().tier == "e");
    for (const auto& run : tour.runs) JAGE_CHECK(run.frames == 90 && run.input == p::join(project, "tour.json") && run.arguments == std::vector<std::string>{"tour"});
    const Census named = runs_of(R"({"scripted_only":true,"runs":[{"tier":"high"},{"tier":"low"}]})", project, {"low", "high"});
    JAGE_CHECK(named.ok && named.runs.size() == 2 && named.runs.front().tier == "high");
    const Census boot = runs_of(R"({"skip_scenes":["Cave"]})", project);
    JAGE_CHECK(boot.ok && boot.runs.size() == 3 && boot.runs.back().scene.empty());
    JAGE_CHECK(plan(R"({"skip_scenes":["Absent"]})").error.find("Absent") != std::string::npos);
    JAGE_CHECK(plan(R"({"skip_scenes":["Room1","Room1"]})").error.find("twice") != std::string::npos);
    JAGE_CHECK(!plan(R"({"skip_scenes":"Room1"})").ok && !plan(R"({"skip_scenes":[1]})").ok);
    JAGE_CHECK(!plan(R"({"scripted_only":1})").ok && !plan(R"({"scripted_only":true,"runs":[]})").ok);
    JAGE_CHECK(!plan(R"({"scripted_only":true,"skip_scenes":[],"runs":[{}]})").ok);
    JAGE_CHECK(plan(R"({"scripted_only":true,"runs":[{"tier":"a"}]})").error.find("leaves out b") != std::string::npos);
}

// The census is reused only while its kept pipeline list reads as a list of this engine: a corrupted, replaced or older file runs it again.
JAGE_TEST(shader_census, a_kept_pipeline_list_is_reused_only_in_this_engines_format) {
    const jage::test::TempDir dir = scratch("kept-list");
    JAGE_CHECK(p::create_directories(dir.path()));
    const std::string file = p::join(dir.path(), "pipelines-0123456789abcdef.list");
    const std::vector<std::uint8_t> current = jage::rhi::merge_pipeline_lists({}, {});
    std::vector<std::uint8_t> out;
    const auto reads = [&](const std::vector<std::uint8_t>& bytes) { return p::write_file(file, bytes) && d::read_census_pipeline_list(file, out); };
    const bool kept = reads(current) && out == current;
    const bool corrupted = reads({0x00, 0x13, 0x37, 0x42, 'S', 'F', 'P', 'I', 'P', 'E', '0', '3'});
    const bool older = reads({'S', 'F', 'P', 'I', 'P', 'E', '0', '2', 4, 0, 0, 0, 'G', 1, 2, 3});
    const bool empty = reads({});
    (void)p::remove_file(file);
    const bool missing = d::read_census_pipeline_list(file, out);
    std::printf("    reused: this engine's list %d, corrupted %d, older format %d, empty %d, missing %d\n", kept, corrupted, older, empty, missing);
    JAGE_CHECK(kept && !corrupted && !older && !empty && !missing);
}

JAGE_TEST(shader_census, a_client_whose_player_draws_needs_its_own_platform_and_a_graphics_device) {
    d::CensusPlan plan = d::CensusPlan::Play;
    std::string error;
    // Linux's player draws nothing: no census, on any machine
    JAGE_CHECK(d::census_plan("linux", {}, "none", "macos", false, plan, error) && plan == d::CensusPlan::None && error.empty());
    JAGE_CHECK(d::census_plan("macos", {}, "metal", "macos", true, plan, error) && plan == d::CensusPlan::Play);
    JAGE_CHECK(!d::census_plan("macos", {}, "metal", "macos", false, plan, error) && plan == d::CensusPlan::None);
    // the words of the player, which name what to install on a Linux without Vulkan
    JAGE_CHECK(error == "a macos client needs a graphics device for its shader census: " + jage::rhi::no_native_device_message());
    // Windows' player draws through Direct3D 12: elsewhere the census plays on this machine's device and its requests are compiled for DXIL
    JAGE_CHECK(d::census_plan("windows", jage::build::find_exporter("windows")->census("macos"), "d3d12", "macos", true, plan, error) && plan == d::CensusPlan::Retarget);
    // an exporter that says nothing of other hosts: its census plays on its own system
    JAGE_CHECK(!d::census_plan("testbox", {}, "vulkan", "macos", true, plan, error) && error == "a testbox client's shaders are compiled by a census on testbox: build it there");
    // an exporter whose census retargets to a web tool target: the trait names the row of the shader target table
    const jage::build::CensusTraits web_gpu{true, "wgsl", {}, {}}, web_gl{true, "glsl-es", {}, {}};
    JAGE_CHECK(d::census_plan("web", web_gpu, "webgpu", "macos", true, plan, error) && plan == d::CensusPlan::Retarget);
    JAGE_CHECK(d::census_plan("web", web_gl, "webgl2", "macos", true, plan, error) && plan == d::CensusPlan::Retarget);
    JAGE_CHECK(!d::census_plan("web", web_gpu, "webgpu", "macos", false, plan, error) && plan == d::CensusPlan::None);
    sh::Target target = sh::Target::Spirv;
    jage::rhi::TargetLimits limits = jage::rhi::TargetLimits::VulkanCore;
    JAGE_CHECK(d::retarget_of(web_gpu, target, limits, error) && target == sh::Target::Wgsl && limits == jage::rhi::TargetLimits::None);
    JAGE_CHECK(d::retarget_of(web_gl, target, limits, error) && target == sh::Target::GlslEs);
    JAGE_CHECK(d::retarget_of(jage::build::find_exporter("windows")->census("macos"), target, limits, error) && target == sh::Target::Dxil && limits == jage::rhi::TargetLimits::None);
    // Android's player draws through Vulkan: the census plays on this machine's device and its requests are compiled for SPIR-V
    JAGE_CHECK(d::census_plan("android", jage::build::find_exporter("android")->census("macos"), "vulkan", "macos", true, plan, error) && plan == d::CensusPlan::Retarget);
    JAGE_CHECK(!d::census_plan("android", jage::build::find_exporter("android")->census("macos"), "vulkan", "linux", false, plan, error) && plan == d::CensusPlan::None);
    JAGE_CHECK(error == "an android client's shader census plays on this machine's graphics device: " + jage::rhi::no_native_device_message());
}

JAGE_TEST(shader_census, webgpu_leaves_the_host_scene_clipmap_out_of_its_shaders_and_pipeline_keys) {
    if (!sh::compiler_available()) return;
    const auto dir = scratch("web-census");
    const std::string cache = p::join(dir.path(), "cache");
    JAGE_CHECK(p::create_directories(cache));
    const std::string before = sh::cache_directory();
    sh::set_cache_directory(cache);
    const auto rhi = p::join(sh::engine_library_path(), "rhi");
    const auto renderer = p::join(sh::engine_library_path(), "renderer");
    sh::CompileRequest req;
    req.search_paths = {rhi, renderer};
    req.target = sh::Target::Spirv;
    req.source_path = p::join(renderer, "scene_clipmap_probe.slang");
    req.entry = "csProbe";
    req.stage = sh::Stage::Compute;
    const auto probe = sh::compile(req);
    std::map<std::string, d::CensusRequest> requests;
    requests[sh::key_hex(probe.key)] = {"ok", sh::request_line(req)};
    req.source_path = p::join(renderer, "depth_resolve.slang");
    req.entry = "fsResolveLinearDepth";
    req.stage = sh::Stage::Fragment;
    const auto depth = sh::compile(req);
    requests[sh::key_hex(depth.key)] = {"ok", sh::request_line(req)};
    req.source_path = p::join(rhi, "flat.slang");
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    const auto flat = sh::compile(req);
    requests[sh::key_hex(flat.key)] = {"ok", sh::request_line(req)};
    sh::set_cache_directory(before);
    JAGE_CHECK(probe.ok && depth.ok && flat.ok);
    std::map<std::string, d::CensusRequest> out;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> listed;
    std::string error;
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Wgsl, out, listed, error));
    // Bug: the pack left the resolve of the multisampled linear depth out, which WebGPU draws as a pass
    JAGE_CHECK(listed.contains(depth.key));
    JAGE_CHECK(out.size() == 2 && listed.size() == 2 && listed.contains(flat.key) && !listed.contains(probe.key));
    std::vector<d::ShaderEntry> entries;
    std::vector<std::string> warnings;
    JAGE_CHECK(d::census_entries(out, dir.path(), cache, false, entries, warnings, error));
    JAGE_CHECK(entries.size() == 2 && warnings.empty());
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Spirv, out, listed, error));
    JAGE_CHECK(out.size() == 3 && listed.contains(depth.key) && listed.contains(probe.key));
}

// Bug: a web build asked for the compute passes of the host's rain, which have no form for a browser, and held no stage for its drops
JAGE_TEST(shader_census, webgpu_draws_the_rain_with_the_stage_that_lights_each_drop) {
    if (!sh::compiler_available()) return;
    const auto dir = scratch("web-rain");
    const std::string cache = p::join(dir.path(), "cache");
    JAGE_CHECK(p::create_directories(cache));
    const std::string before = sh::cache_directory();
    sh::set_cache_directory(cache);
    const std::string library = sh::engine_library_path(), weather = p::join(library, "weather");
    std::map<std::string, d::CensusRequest> requests;
    std::uint64_t splash = 0;
    const auto add = [&](std::string_view file, std::string_view entry, sh::Stage stage) {
        sh::CompileRequest req;
        req.source_path = p::join(weather, file);
        req.search_paths = {p::join(library, "rhi"), p::join(library, "renderer")};
        req.target = sh::Target::Spirv;
        req.entry = std::string(entry);
        req.stage = stage;
        const sh::CompileResult r = sh::compile(req);
        JAGE_CHECK(r.ok);
        requests[sh::key_hex(r.key)] = {"ok", sh::request_line(req)};
        return r.key;
    };
    (void)add("rain.slang", "csFind", sh::Stage::Compute);
    (void)add("rain.slang", "csDrops", sh::Stage::Compute);
    (void)add("rain_order.slang", "csOrder", sh::Stage::Compute);
    const std::uint64_t drops = add("rain.slang", "vsDrops", sh::Stage::Vertex);
    splash = add("rain.slang", "vsSplash", sh::Stage::Vertex);
    sh::set_cache_directory(before);
    std::map<std::string, d::CensusRequest> out;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> listed;
    std::string error;
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Wgsl, out, listed, error));
    std::size_t lit = 0;
    for (const auto& [key, asked] : out) if (asked.line.find("vsMain") != std::string::npos) ++lit;
    JAGE_CHECK(out.size() == 2 && lit == 1);
    // the host's pipeline of the drops has no twin in a browser
    JAGE_CHECK(listed.size() == 1 && listed.contains(splash) && !listed.contains(drops));
    std::map<std::string, d::CensusRequest> gles;
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::GlslEs, gles, listed, error));
    JAGE_CHECK(gles.size() == 2 && listed.size() == 1 && listed.contains(splash));
    std::vector<d::ShaderEntry> entries;
    std::vector<std::string> warnings;
    JAGE_CHECK(d::census_entries(out, dir.path(), cache, false, entries, warnings, error));
    JAGE_CHECK(entries.size() == 2 && warnings.empty());
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Spirv, out, listed, error));
    JAGE_CHECK(out.size() == 5 && listed.contains(drops));
}

// Bug: a web game ended at its start, for its pack held the particles in the full profile's blended form, which no browser asks for
JAGE_TEST(shader_census, a_web_pack_holds_blended_surfaces_in_the_form_a_browser_asks_for) {
    if (!sh::compiler_available()) return;
    const auto dir = scratch("web-blended");
    const std::string cache = p::join(dir.path(), "cache");
    JAGE_CHECK(p::create_directories(cache));
    const std::string before = sh::cache_directory();
    sh::set_cache_directory(cache);
    const std::string library = sh::engine_library_path();
    std::map<std::string, d::CensusRequest> requests;
    std::uint64_t keys[2] = {};
    for (const bool blended : {false, true}) {
        sh::CompileRequest req;
        req.source_path = p::join(p::join(library, "renderer"), "particles.slang");
        req.search_paths = {p::join(library, "rhi"), p::join(library, "renderer")};
        req.target = sh::Target::Spirv;
        req.entry = "fsMain";
        req.stage = sh::Stage::Fragment;
        if (blended) req.defines.emplace_back("JAGE_BLENDED=1");
        const sh::CompileResult r = sh::compile(req);
        JAGE_CHECK(r.ok);
        requests[sh::key_hex(r.key)] = {"ok", sh::request_line(req)};
        keys[blended ? 1 : 0] = r.key;
    }
    sh::set_cache_directory(before);
    JAGE_CHECK(requests.size() == 2);
    std::map<std::string, d::CensusRequest> out;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> listed;
    std::string error;
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Wgsl, out, listed, error));
    JAGE_CHECK(out.size() == 1 && out.begin()->second.line.find("JAGE_BLENDED") == std::string::npos);
    JAGE_CHECK(listed.size() == 2 && listed.contains(keys[0]) && listed.contains(keys[1]) && listed[keys[0]].key == listed[keys[1]].key);
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Spirv, out, listed, error));
    JAGE_CHECK(out.size() == 2);
}

JAGE_TEST(shader_census, a_web_pack_omits_the_native_hosts_upscaler_keys) {
    if (!sh::compiler_available()) return;
    const auto dir = scratch("web-upscalers");
    const std::string cache = p::join(dir.path(), "cache");
    JAGE_CHECK(p::create_directories(cache));
    const std::string before = sh::cache_directory();
    sh::set_cache_directory(cache);
    const auto renderer = p::join(sh::engine_library_path(), "renderer");
    std::map<std::string, d::CensusRequest> requests;
    const auto add = [&](std::string_view file, std::string_view entry) {
        sh::CompileRequest req;
        req.target = sh::Target::Spirv;
        req.source_path = p::join(renderer, file);
        req.search_paths = sh::library_search_paths(req.source_path);
        req.stage = sh::Stage::Compute;
        req.entry = entry;
        const auto result = sh::compile(req);
        JAGE_CHECK(result.ok);
        requests[sh::key_hex(result.key)] = {"ok", sh::request_line(req)};
    };
    add("fsr3_prepare_inputs.slang", "csPrepareInputs");
    add("upscaler_xess_inputs.slang", "csFallback");
    sh::set_cache_directory(before);
    std::map<std::string, d::CensusRequest> out;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> listed;
    std::string error;
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Wgsl, out, listed, error));
    JAGE_CHECK(out.empty() && listed.empty());
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Spirv, out, listed, error));
    JAGE_CHECK(out.size() == 2 && listed.size() == 2);
}

// Bug: a web build, and with a sky one for OpenGL ES, was refused for passes their devices never draw: the mist, the traced reflections
JAGE_TEST(shader_census, a_slots_pack_omits_the_mist_and_a_web_pack_the_traced_reflections) {
    if (!sh::compiler_available()) return;
    const auto dir = scratch("slots-passes");
    const std::string cache = p::join(dir.path(), "cache");
    JAGE_CHECK(p::create_directories(cache));
    std::map<std::string, d::CensusRequest> requests;
    const auto ask = [&](std::string_view folder, std::string_view file, std::string_view entry, sh::Stage stage) {
        const std::string before = sh::cache_directory();
        sh::set_cache_directory(cache);
        sh::CompileRequest req;
        req.target = sh::Target::Spirv;
        req.source_path = p::join(p::join(sh::engine_library_path(), folder), file);
        req.search_paths = sh::library_search_paths(req.source_path);
        req.stage = stage;
        req.entry = entry;
        const auto result = sh::compile(req);
        sh::set_cache_directory(before);
        JAGE_CHECK(result.ok);
        requests[sh::key_hex(result.key)] = d::CensusRequest{"ok", sh::request_line(req)};
    };
    std::map<std::string, d::CensusRequest> out;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> listed;
    std::string error;
    ask("weather", "mist.slang", "vsMain", sh::Stage::Vertex);
    for (const sh::Target target : {sh::Target::GlslEs, sh::Target::GlslEsIndexed}) {
        JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, target, out, listed, error));
        JAGE_CHECK(out.empty() && listed.empty());
    }
    ask("renderer", "lit_history.slang", "csReduce", sh::Stage::Compute);
    ask("renderer", "reflections_filter.slang", "csHistory", sh::Stage::Compute);
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Wgsl, out, listed, error));
    JAGE_CHECK(out.empty() && listed.empty());
    JAGE_CHECK(d::retarget_requests(requests, dir.path(), cache, sh::Target::Spirv, out, listed, error));
    JAGE_CHECK(out.size() == 3 && listed.size() == 3);
}

JAGE_TEST(shader_census, a_retargeted_request_compiles_for_spirv_and_a_stale_one_runs_the_census_again) {
    if (!sh::compiler_available()) return;
    const jage::test::TempDir base_dir = scratch("retarget");
    const std::string& base = base_dir.path();
    const std::string cache = p::join(base, "cache");
    JAGE_CHECK(p::create_directories(cache));
    const std::string before = sh::cache_directory();
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "flat.slang");
    req.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Metal;
    sh::set_cache_directory(cache);
    const sh::CompileResult metal = sh::compile(req);
    sh::CompileRequest spirv_req = req;
    spirv_req.target = sh::Target::Spirv;
    const sh::CompileResult spirv = sh::compile(spirv_req);
    sh::set_cache_directory(before);
    JAGE_CHECK(metal.ok && spirv.ok);
    std::map<std::string, d::CensusRequest> out;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> listed;
    std::string error;
    // the census's Metal request becomes the SPIR-V one, and the pipeline list finds its key and bindings under the Metal key
    JAGE_CHECK(d::retarget_requests({{sh::key_hex(metal.key), d::CensusRequest{"ok", sh::request_line(req)}}}, base, cache, sh::Target::Spirv, out, listed, error));
    JAGE_CHECK(out.size() == 1 && out.begin()->first == sh::key_hex(spirv.key) && out.begin()->second.line == sh::request_line(spirv_req));
    JAGE_CHECK(listed.size() == 1 && listed.count(metal.key) == 1 && listed[metal.key].key == spirv.key && listed[metal.key].bindings.size() == spirv.bindings.size());
    // a request whose sources changed since the census answers under another key: the previous census does not hold
    JAGE_CHECK(!d::retarget_requests({{"0123456789abcdef", d::CensusRequest{"ok", sh::request_line(req)}}}, base, cache, sh::Target::Spirv, out, listed, error));
    JAGE_CHECK(error.find("flat.slang fsMain under the key 0123456789abcdef and the build compiles it under " + sh::key_hex(metal.key)) != std::string::npos);
    JAGE_CHECK(sh::cache_directory() == before);
    JAGE_CHECK(p::remove_directory(base));
}

JAGE_TEST(shader_census, a_census_of_another_host_becomes_the_dxil_a_windows_player_asks_for) {
    std::string why;
    if (!sh::target_compiles(sh::Target::Dxil, why)) {
        std::printf("    dxil: skipped (%s)\n", why.c_str());
        return;
    }
    const jage::test::TempDir base_dir = scratch("retarget-dxil");
    const std::string& base = base_dir.path();
    const std::string cache = p::join(base, "cache");
    JAGE_CHECK(p::create_directories(cache));
    const std::string before = sh::cache_directory();
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "flat.slang");
    req.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Metal;
    sh::set_cache_directory(cache);
    const sh::CompileResult metal = sh::compile(req);
    sh::CompileRequest dxil_req = req;
    dxil_req.target = sh::Target::Dxil;
    const sh::CompileResult dxil = sh::compile(dxil_req);
    sh::set_cache_directory(before);
    JAGE_CHECK(metal.ok && dxil.ok);
    std::map<std::string, d::CensusRequest> out;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> listed;
    std::string error;
    JAGE_CHECK(d::retarget_requests({{sh::key_hex(metal.key), d::CensusRequest{"ok", sh::request_line(req)}}}, base, cache, sh::Target::Dxil, out, listed, error));
    JAGE_CHECK(out.size() == 1 && out.begin()->first == sh::key_hex(dxil.key) && out.begin()->second.line == sh::request_line(dxil_req));
    // Direct3D 12 without the developer mode takes a container whose hash, the 16 bytes behind "DXBC", DXC's validator wrote
    JAGE_CHECK(dxil.code.size() > 20 && std::equal(dxil.code.begin(), dxil.code.begin() + 4, "DXBC"));
    JAGE_CHECK(dxil.code.size() > 20 && std::any_of(dxil.code.begin() + 4, dxil.code.begin() + 20, [](std::uint8_t b) { return b != 0; }));
    JAGE_CHECK(p::remove_directory(base));
}

JAGE_TEST(shader_census, an_entry_keeps_the_census_key_and_a_shader_that_does_not_compile_fails_the_build) {
    if (!sh::compiler_available()) return;  // a cache-only engine build has no census
    const jage::test::TempDir base_dir = scratch("entries");
    const std::string& base = base_dir.path();
    const std::string cache = p::join(base, "cache");
    JAGE_CHECK(p::create_directories(cache));
    const std::string before = sh::cache_directory();
    sh::set_cache_directory(cache);
    // a generated shader graph's request: the warnings it turns off are part of its key
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "flat.slang");
    req.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    req.entry = "vsMain";
    req.stage = sh::Stage::Vertex;
    req.target = sh::Target::Spirv;
    req.disabled_warnings = {"30081", "15205"};
    const sh::CompileResult asked = sh::compile(req);
    JAGE_CHECK(asked.ok);
    const std::string hex = sh::key_hex(asked.key), line = sh::request_line(req);
    std::vector<d::ShaderEntry> entries;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(d::census_entries({{hex, d::CensusRequest{"ok", line}}}, base, cache, false, entries, warnings, error));
    JAGE_CHECK(entries.size() == 1 && entries[0].path == "cache/shaders/" + hex + ".bin" && entries[0].bytes == sh::compiled_entry(asked) && warnings.empty());
    auto alias = req;
    alias.search_paths.push_back(base);
    d::CensusRequest variants{"ok", line};
    {
        const sh::ProjectRootScope game(base);  // the census records in the game's project
        variants.add("ok", sh::request_line(alias));
    }
    // another place of the engine that asks for the same shader first leaves the pack as it is
    auto elsewhere = req;
    elsewhere.site = "another place";
    const std::string moved = sh::request_line(elsewhere);
    std::vector<std::uint8_t> once, twice;
    JAGE_CHECK(d::census_entries({{hex, d::CensusRequest{"ok", line}}}, base, cache, false, entries, warnings, error, nullptr, &once) && !once.empty());
    for (const auto& [first, second] : {std::pair{line, moved}, std::pair{moved, line}}) {
        d::CensusRequest both;
        both.add("ok", first);
        both.add("ok", second);
        JAGE_CHECK(both.line == first && both.aliases.empty());
        JAGE_CHECK(d::census_entries({{hex, both}}, base, cache, false, entries, warnings, error, nullptr, &twice) && twice == once);
    }
    sh::KeyInputs record;
    JAGE_CHECK(sh::key_inputs(req, record, error) && sh::key_inputs_file({record, record}) == sh::key_inputs_file({record}));
    std::vector<std::uint8_t> index, expected;
    JAGE_CHECK(d::census_entries({{hex, variants}}, base, cache, false, entries, warnings, error, nullptr, nullptr, {}, &index));
    const sh::PackedRequest rows[] = {{req, asked.key}, {alias, asked.key}};
    const auto original_root = sh::project_resolved_root();
    sh::set_project_root(base);
    const bool made = sh::make_request_index(rows, expected, error);
    const jage::test::TempDir other = scratch("outside-request-roots");
    const std::string outside = p::join(other.path(), "outside.slang");
    sh::PackedRequest unrooted[] = {{req, asked.key}};
    std::vector<std::uint8_t> rejected;
    unrooted[0].request.source_path = outside;
    JAGE_CHECK(!sh::make_request_index(unrooted, rejected, error) && error.find("outside.slang") != std::string::npos && rejected.empty());
    unrooted[0].request = req;
    unrooted[0].request.search_paths.push_back(other.path());
    JAGE_CHECK(!sh::make_request_index(unrooted, rejected, error) && error.find(other.path()) != std::string::npos && rejected.empty());
    error.clear();
    sh::set_project_resolved_root(original_root);
    JAGE_CHECK(made && entries.size() == 1 && !index.empty() && index == expected);
    JAGE_CHECK(d::census_entries({{hex, variants}}, base, cache, true, entries, warnings, error, nullptr, nullptr, {}, &index) && index.empty());
    // a pass whose census compiled into another folder: a stage generated there is asked for in the game's own cache
    {
        const sh::ProjectRootScope game(base);
        const std::string census = p::join(base, "census"), name = "shadergraph/sg_1.slang";
        std::string text;
        JAGE_CHECK(p::read_text(req.source_path, text));
        for (const std::string& folder : {census, cache}) JAGE_CHECK(p::create_directories(p::join(folder, "shadergraph")) && p::write_text(p::join(folder, name), text));
        sh::CompileRequest made_there = req, asked_here = req;
        made_there.source_path = p::join(census, name);
        asked_here.source_path = p::join(cache, name);
        const sh::CompileResult r = sh::compile(made_there);
        const sh::PackedRequest row[] = {{asked_here, r.key}};
        JAGE_CHECK(r.ok && sh::make_request_index(row, expected, error));
        JAGE_CHECK(d::census_entries({{sh::key_hex(r.key), d::CensusRequest{"ok", sh::request_line(made_there)}}}, base, cache, false, entries, warnings, error, nullptr, nullptr, census, &index));
        JAGE_CHECK(!index.empty() && index == expected);
        // the player names its cache as the system does: a folder given through a link or by a short name of Windows is the same folder
        const jage::test::TempDir link_dir = scratch("entries-link");
        const std::string linked = p::join(link_dir.path(), "game");
        JAGE_CHECK(p::create_directories(link_dir.path()) && p::create_directory_link(base, linked));
        made_there.source_path = p::join(p::resolved_path(census), name);
        JAGE_CHECK(d::census_entries({{sh::key_hex(r.key), d::CensusRequest{"ok", sh::request_line(made_there)}}}, linked, p::join(linked, cache.substr(base.size() + 1)), false, entries, warnings, error,
                                     nullptr, nullptr, p::join(linked, "census"), &index));
        JAGE_CHECK(!index.empty() && index == expected && p::remove_link(linked));
    }
    // a line that lost a field of the key compiles under another key: an error that names both, never an entry the player cannot find
    const std::string older = line.substr(0, line.rfind('\t'));
    JAGE_CHECK(!d::census_entries({{hex, d::CensusRequest{"ok", older}}}, base, cache, false, entries, warnings, error));
    JAGE_CHECK(error.find("flat.slang vsMain under the key " + hex + " and the build compiles it under ") != std::string::npos);
    // a shader that does not compile fails a shipping build with its diagnostics; a development build ships it as a failed entry and warns
    const std::string broken = p::join(base, "broken.slang");
    JAGE_CHECK(p::write_text(broken, "float4 vsMain() : SV_Position { return no_such_value; }\n"));
    sh::CompileRequest bad;
    bad.source_path = broken;
    bad.search_paths.push_back(base);  // a file the test wrote: its folder is a search folder (manual 07, "Shader roots")
    bad.entry = "vsMain";
    bad.stage = sh::Stage::Vertex;
    bad.target = sh::Target::Spirv;
    const sh::CompileResult failed = sh::compile(bad);
    JAGE_CHECK(!failed.ok && !failed.missing);
    std::string bad_line;
    {
        const sh::ProjectRootScope scope(base);
        bad_line = sh::request_line(bad);
    }
    const std::map<std::string, d::CensusRequest> bad_requests{{sh::key_hex(failed.key), d::CensusRequest{"failed", bad_line}}};
    JAGE_CHECK(!d::census_entries(bad_requests, base, cache, false, entries, warnings, error));
    JAGE_CHECK(error.find("do not compile") != std::string::npos && error.find("broken.slang vsMain: ") != std::string::npos && error.find("no_such_value") != std::string::npos);
    JAGE_CHECK(d::census_entries(bad_requests, base, cache, true, entries, warnings, error));
    JAGE_CHECK(entries.size() == 1 && warnings.size() == 1 && entries[0].bytes == sh::failed_entry("broken.slang vsMain (spirv) did not compile when the game was built"));
    // the build's cache and project root are its own for the call only
    JAGE_CHECK(sh::cache_directory() == cache);
    sh::set_cache_directory(before);
    JAGE_CHECK(p::remove_directory(base));
}

namespace {
bool apple_host() {
#if defined(__APPLE__)
    return true;
#else
    return false;
#endif
}
}  // namespace

JAGE_TEST(shader_census, a_machine_without_the_metal_toolchain_is_refused_naming_its_download) {
    jage::build::MetalToolchain toolchain;
    std::string error;
    const jage::test::TempDir no_xcrun = scratch("no-xcrun");
    JAGE_CHECK(!jage::build::find_metal_toolchain(p::join(no_xcrun.path(), "xcrun"), "15.0", toolchain, error));
    JAGE_CHECK(error.find("install Xcode from the App Store") != std::string::npos && error.find("xcodebuild -downloadComponent MetalToolchain") != std::string::npos);
    if (!apple_host()) return;
    // an xcrun whose Xcode lacks the component, as Xcode 27 answers without it
    const jage::test::TempDir base_dir = scratch("toolchain");
    const std::string& base = base_dir.path();
    const std::string xcrun = p::join(base, "xcrun");
    JAGE_CHECK(p::create_directories(base));
    JAGE_CHECK(p::write_text(xcrun, "#!/bin/sh\nset -eu\necho 'error: missing Metal Toolchain; use: xcodebuild -downloadComponent MetalToolchain' >&2\nexit 72\n") && p::set_executable(xcrun));
    error.clear();
    JAGE_CHECK(!jage::build::find_metal_toolchain(xcrun, "15.0", toolchain, error));
    JAGE_CHECK(error.find("has Xcode without its Metal toolchain (error: missing Metal Toolchain") != std::string::npos && error.find("): run xcodebuild -downloadComponent MetalToolchain") != std::string::npos);
    JAGE_CHECK(error.find("App Store") == std::string::npos && toolchain.install == "xcodebuild -downloadComponent MetalToolchain");
    // a Mac without Xcode: the component's own command needs an Xcode, so the message starts with it
    JAGE_CHECK(p::write_text(xcrun, "#!/bin/sh\nset -eu\necho 'xcrun: error: invalid active developer path (/Library/Developer/CommandLineTools)' >&2\nexit 1\n") && p::set_executable(xcrun));
    error.clear();
    JAGE_CHECK(!jage::build::find_metal_toolchain(xcrun, "15.0", toolchain, error));
    JAGE_CHECK(error.find("has no Xcode (xcrun: error: invalid active developer path") != std::string::npos && error.find(": install Xcode from the App Store") != std::string::npos && toolchain.install.starts_with("install Xcode"));
    JAGE_CHECK(p::remove_directory(base));
}

JAGE_TEST(shader_census, a_metal_entry_ships_the_library_the_toolchain_compiled_the_same_bytes_from_any_cache) {
    if (!sh::compiler_available() || !apple_host()) return;
    jage::build::MetalToolchain toolchain;
    std::string error;
    JAGE_CHECK(jage::build::find_metal_toolchain("/usr/bin/xcrun", "15.0", toolchain, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(toolchain.identity.find("metal version") != std::string::npos);
    const jage::test::TempDir base_dir = scratch("libraries");
    const std::string& base = base_dir.path();
    const std::string cache = p::join(base, "cache"), other = p::join(base, "other"), pack = p::join(base, "pack");
    JAGE_CHECK(p::create_directories(cache) && p::create_directories(other) && p::create_directories(pack));
    const std::string before = sh::cache_directory();
    sh::set_cache_directory(cache);
    sh::CompileRequest req;
    req.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "flat.slang");
    req.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    req.entry = "fsMain";
    req.stage = sh::Stage::Fragment;
    req.target = sh::Target::Metal;
    const sh::CompileResult source = sh::compile(req);
    JAGE_CHECK(source.ok && !jage::rhi::is_metal_library(source.code));
    const std::string hex = sh::key_hex(source.key);
    const std::map<std::string, d::CensusRequest> requests{{hex, d::CensusRequest{"ok", sh::request_line(req)}}};
    std::vector<d::ShaderEntry> first, again, elsewhere;
    std::vector<std::string> warnings;
    jage::build::MetalCount made, reused, fresh;
    const jage::build::StageLibraries libraries_made = jage::build::metal_stage_libraries(toolchain, made), libraries_reused = jage::build::metal_stage_libraries(toolchain, reused),
                                      libraries_fresh = jage::build::metal_stage_libraries(toolchain, fresh);
    JAGE_CHECK(d::census_entries(requests, base, cache, false, first, warnings, error, &libraries_made));
    JAGE_CHECK(d::census_entries(requests, base, cache, false, again, warnings, error, &libraries_reused));
    JAGE_CHECK(d::census_entries(requests, base, other, false, elsewhere, warnings, error, &libraries_fresh));
    // compiled once, then taken from the build's cache; another cache compiles the same bytes
    JAGE_CHECK(made.libraries == 1 && made.compiled == 1 && reused.libraries == 1 && reused.compiled == 0 && fresh.compiled == 1);
    JAGE_CHECK(first.size() == 1 && first[0].bytes == again[0].bytes && first[0].bytes == elsewhere[0].bytes && first[0].bytes != sh::compiled_entry(source));
    // the entry as the player reads it out of the pack: a Metal library with the source's bindings, no shading language text
    JAGE_CHECK(p::write_file(p::join(pack, hex + ".bin"), first[0].bytes));
    sh::set_precompiled_directory(pack);
    sh::CompileResult shipped;
    JAGE_CHECK(sh::read_entry(source.key, shipped));
    sh::set_precompiled_directory("");
    JAGE_CHECK(jage::rhi::is_metal_library(shipped.code) && shipped.bindings.size() == source.bindings.size());
    const std::string text(shipped.code.begin(), shipped.code.end());
    JAGE_CHECK(text.find("metal_stdlib") == std::string::npos && text.find("fsMain(") == std::string::npos);
    sh::set_cache_directory(before);
    JAGE_CHECK(p::remove_directory(base));
}

JAGE_TEST(shader_census, the_library_cache_replaces_a_damaged_entry_stops_at_the_first_failure_and_keeps_the_last_builds) {
    if (!apple_host()) return;
    jage::build::MetalToolchain toolchain;
    std::string error;
    JAGE_CHECK(jage::build::find_metal_toolchain("/usr/bin/xcrun", "15.0", toolchain, error));
    const jage::test::TempDir base_dir = scratch("library-cache");
    const std::string& base = base_dir.path();
    const std::string cache = p::join(base, "metal");
    JAGE_CHECK(p::create_directories(p::join(cache, "scratch")) && p::write_text(p::join(p::join(cache, "scratch"), "left.metal"), "a killed build's file"));
    const std::string good = "#include <metal_stdlib>\nusing namespace metal;\nfragment float4 fsMain() { return float4(1.0); }\n";
    const std::string bad = "#include <metal_stdlib>\nfragment float4 fsMain() { return no_such_value; }\n";
    auto span_of = [](const std::string& s) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()); };
    const std::vector<std::span<const std::uint8_t>> one{span_of(good)};
    const std::vector<std::string> names{"good fsMain", "other fsMain"};
    std::vector<std::vector<std::uint8_t>> libraries;
    jage::build::MetalCount count;
    JAGE_CHECK(jage::build::metal_libraries(toolchain, one, names, cache, 1, libraries, count, error));
    JAGE_CHECK(count.compiled == 1 && count.files.size() == 1 && jage::rhi::is_metal_library(libraries[0]) && !p::exists(p::join(cache, "scratch")));
    // a truncated entry is no library: compiled again, and the file replaced by a whole one
    const std::string entry = p::join(cache, count.files[0]);
    std::vector<std::uint8_t> whole = libraries[0];
    JAGE_CHECK(p::write_file(entry, std::span<const std::uint8_t>(whole.data(), whole.size() / 2)));
    JAGE_CHECK(jage::build::metal_libraries(toolchain, one, names, cache, 1, libraries, count, error) && count.compiled == 1 && libraries[0] == whole);
    std::vector<std::uint8_t> on_disk;
    JAGE_CHECK(p::read_file(entry, on_disk) && on_disk == whole);
    // the first failure stops the other compiles and its error holds the compiler's root error
    const std::string other = good + "\n";
    const std::vector<std::span<const std::uint8_t>> two{span_of(bad), span_of(other)};
    error.clear();
    JAGE_CHECK(!jage::build::metal_libraries(toolchain, two, names, cache, 1, libraries, count, error));
    JAGE_CHECK(error.find("the Metal library of good fsMain: the Metal compiler failed") != std::string::npos && error.find("no_such_value") != std::string::npos);
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(cache, files) && files.size() == 1);
    // the cache keeps the files of the last four builds
    const auto library_of = [&](int b) { return p::join(cache, std::string(64, static_cast<char>('0' + b)) + ".metallib"); };
    const std::string mine = p::join(cache, "mine.metallib");  // no name of a cache: a person's own file
    JAGE_CHECK(p::write_text(mine, "x"));
    for (int b = 0; b < 5; ++b) JAGE_CHECK(p::write_text(library_of(b), "x") && jage::build::sweep_metal_cache(cache, {std::string(p::file_name(library_of(b)))}, error));
    JAGE_CHECK(!p::exists(library_of(0)) && !p::exists(entry) && p::exists(library_of(1)) && p::exists(library_of(4)) && p::exists(mine));
    JAGE_CHECK(p::remove_directory(base));
}

JAGE_TEST(shader_census, the_engines_own_libraries_answer_without_a_compiler_and_a_changed_source_never_takes_one) {
    const jage::test::TempDir base_dir = scratch("engine-set");
    const std::string &base = base_dir.path(), cache = p::join(base, "shaders-macos"), set = p::join(base, "set");
    const std::string mine = "fragment float4 fsMain() { return 1; }\n", changed = "fragment float4 fsMain() { return 2; }\n";
    auto span_of = [](const std::string& s) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()); };
    const std::vector<std::span<const std::uint8_t>> one{span_of(mine)}, two{span_of(mine), span_of(changed)};
    const std::vector<std::string> names{"glow.slang fsMain", "glow.slang fsChanged"};
    // a library's header: the magic and the whole size at byte 16
    std::vector<std::uint8_t> library(64, 7);
    const std::uint64_t size = library.size();
    std::memcpy(library.data(), "MTLB", 4);
    std::memcpy(library.data() + 16, &size, sizeof size);
    JAGE_CHECK(jage::rhi::is_metal_library(library));
    // what a build on a Mac with Xcode leaves in its cache
    jage::build::MetalToolchain toolchain;
    toolchain.identity = "Apple metal version 1 (stand-in)";
    toolchain.minimum_system = "15.0";
    toolchain.missing = "no Xcode: two steps";
    std::vector<std::vector<std::uint8_t>> libraries;
    jage::build::MetalCount count;
    std::string error;
    JAGE_CHECK(!jage::build::metal_libraries(toolchain, one, names, p::join(cache, "metal"), 1, libraries, count, error) && count.files.size() == 1);
    JAGE_CHECK(p::create_directories(p::join(cache, "metal")) && p::write_file(p::join(p::join(cache, "metal"), count.files[0]), library));
    JAGE_CHECK(jage::build::sweep_metal_cache(p::join(cache, "metal"), count.files, error));
    std::size_t written = 0;
    error.clear();
    const std::vector<std::string> caches{cache, cache};  // the same library of two projects is written once
    JAGE_CHECK(jage::build::write_metal_set(caches, toolchain.identity, set, written, error) && written == 1);
    // the engine's build leaves a whole set alone, and no set whose store is short or gone
    {
        jage::build::MetalSet held;
        JAGE_CHECK(jage::build::read_metal_set(set, held) && held.libraries.size() == 1);
        const std::vector<std::string> keys{held.libraries.begin()->first}, more{keys[0], std::string(64, 'd')};
        const std::string store = p::join(set, jage::build::kMetalSetStore);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(jage::build::is_whole_metal_set(set, toolchain.identity, keys) && !jage::build::is_whole_metal_set(set, toolchain.identity, more) && !jage::build::is_whole_metal_set(set, "another compiler", keys));
        JAGE_CHECK(p::read_file(store, bytes) && p::write_file(store, std::span(bytes).first(bytes.size() / 2)) && !jage::build::is_whole_metal_set(set, toolchain.identity, keys));
        JAGE_CHECK(p::remove_file(store) && !jage::build::is_whole_metal_set(set, toolchain.identity, keys));
        JAGE_CHECK(p::write_file(store, bytes) && jage::build::is_whole_metal_set(set, toolchain.identity, keys));
    }
    // a second run keeps what the folder's set holds: the build's own set and what a package adds
    {
        const std::string both = p::join(base, "both"), more = p::join(base, "more"), file = std::string(64, 'c') + ".metallib";
        std::vector<std::uint8_t> other = library;
        other[40] = 9;
        JAGE_CHECK(p::create_directories(p::join(more, "metal")) && p::write_file(p::join(p::join(more, "metal"), file), other));
        JAGE_CHECK(jage::build::sweep_metal_cache(p::join(more, "metal"), std::vector<std::string>{file}, error));
        JAGE_CHECK(jage::build::write_metal_set(caches, toolchain.identity, both, written, error) && written == 1);
        JAGE_CHECK(!jage::build::write_metal_set(caches, "another compiler", both, written, error) && error.find("holds the libraries of another compiler, " + toolchain.identity) != std::string::npos);
        error.clear();
        JAGE_CHECK(jage::build::write_metal_set(std::vector<std::string>{more}, toolchain.identity, both, written, error) && written == 2);
        jage::build::MetalSet held;
        std::vector<std::uint8_t> bytes, back;
        JAGE_CHECK(jage::build::read_metal_set(both, held) && held.libraries.size() == 2 && jage::build::read_metal_set_store(held, bytes, error));
        JAGE_CHECK(jage::build::restore_metal_library(held, bytes, std::string(64, 'c'), back, error) && back == other);
        JAGE_CHECK(p::write_text(p::join(both, "notes.txt"), "mine") && !jage::build::write_metal_set(caches, toolchain.identity, both, written, error) && error.find("is not empty") != std::string::npos);
        error.clear();
    }
    // a machine without a compiler, and with another one: the engine's library, nothing in the project's cache
    jage::build::MetalToolchain bare;
    bare.minimum_system = "15.0";
    bare.missing = "no Xcode: two steps";
    JAGE_CHECK(!jage::build::read_metal_set(base, bare.shipped) && jage::build::read_metal_set(set, bare.shipped) && bare.shipped.identity == toolchain.identity);
    const std::string elsewhere = p::join(base, "elsewhere");
    JAGE_CHECK(jage::build::metal_libraries(bare, one, names, elsewhere, 1, libraries, count, error));
    JAGE_CHECK(count.shipped == 1 && count.compiled == 0 && count.files.empty() && libraries[0] == library && !p::exists(elsewhere));
    // a source that differs by one character has no library here, and the message names it and what to do
    error.clear();
    JAGE_CHECK(!jage::build::metal_libraries(bare, two, names, elsewhere, 1, libraries, count, error));
    JAGE_CHECK(error == "1 shader of this game is not among those the engine brings compiled (glow.slang fsChanged): no Xcode: two steps");
    // a development build keeps it as source for the system's own compiler, beside the engine's library
    bare.keep_source = true;
    JAGE_CHECK(jage::build::metal_libraries(bare, two, names, elsewhere, 1, libraries, count, error) && count.libraries == 1 && count.shipped == 1 && count.files.empty());
    JAGE_CHECK(count.sources == std::vector<std::string>{"glow.slang fsChanged"} && libraries[0] == library && libraries[1] == std::vector<std::uint8_t>(changed.begin(), changed.end()));
    bare.keep_source = false;
    // the same text for another system is another library
    bare.minimum_system = "16.0";
    JAGE_CHECK(!jage::build::metal_libraries(bare, one, names, elsewhere, 1, libraries, count, error));
    // the set is one store and set.json, the same bytes from a second run and from the caches in another order
    bare.minimum_system = "15.0";
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(set, files) && files.size() == 2);
    const std::string store_file = p::join(set, std::string(jage::build::kMetalSetStore)), set_file = p::join(set, "set.json"), again = p::join(base, "again");
    std::vector<std::uint8_t> store, store_again;
    std::string text, text_again;
    JAGE_CHECK(jage::build::write_metal_set(caches, toolchain.identity, again, written, error) && written == 1);
    JAGE_CHECK(p::read_file(store_file, store) && p::read_file(p::join(again, std::string(jage::build::kMetalSetStore)), store_again) && store == store_again && store == library);
    JAGE_CHECK(p::read_text(set_file, text) && p::read_text(p::join(again, "set.json"), text_again) && text == text_again && text.find("\"version\":2") != std::string::npos);
    // one flipped bit in the store: an error that names the file, and no library
    std::vector<std::uint8_t> flipped = store;
    flipped[40] ^= 0x04;
    error.clear();
    JAGE_CHECK(p::write_file(store_file, flipped) && !jage::build::metal_libraries(bare, one, names, elsewhere, 1, libraries, count, error));
    JAGE_CHECK(error.find(store_file + " is damaged") != std::string::npos && libraries[0].empty());
    // a cut store
    error.clear();
    JAGE_CHECK(p::write_file(store_file, std::span<const std::uint8_t>(store.data(), 32)) && !jage::build::metal_libraries(bare, one, names, elsewhere, 1, libraries, count, error));
    JAGE_CHECK(error.find(store_file + " has 32 bytes and set.json names 64") != std::string::npos);
    JAGE_CHECK(p::remove_file(store_file) && !jage::build::metal_libraries(bare, one, names, elsewhere, 1, libraries, count, error) && error.find("cannot read " + store_file) != std::string::npos);
    JAGE_CHECK(p::write_file(store_file, store) && jage::build::metal_libraries(bare, one, names, elsewhere, 1, libraries, count, error) && libraries[0] == library);
    // a store that holds what set.json says, and a library whose ranges name other bytes of it: the library's own hash decides
    jage::build::MetalSet wrong = bare.shipped;
    wrong.libraries.begin()->second.chunks = {jage::core::ChunkRange{32, 32}, jage::core::ChunkRange{0, 32}};
    std::vector<std::uint8_t> out;
    error.clear();
    JAGE_CHECK(!jage::build::restore_metal_library(wrong, store, wrong.libraries.begin()->first, out, error) && out.empty() && error.find("does not come back whole") != std::string::npos && error.find(set_file) != std::string::npos);
    JAGE_CHECK(!jage::build::restore_metal_library(bare.shipped, store, std::string(64, '0'), out, error) && error.find("holds no library") != std::string::npos);
}

JAGE_TEST(shader_census, a_set_file_that_is_cut_changed_or_of_another_version_is_refused_by_name) {
    const jage::test::TempDir base_dir = scratch("engine-set-file");
    const std::string set = p::join(base_dir.path(), "set"), file = p::join(set, "set.json");
    JAGE_CHECK(p::create_directories(set));
    jage::build::MetalSet made;
    made.identity = "Apple metal version 1 (stand-in)";
    made.store_bytes = 64;
    made.store_hash = jage::core::sha256(std::string_view("store"));
    made.libraries.emplace(std::string(64, 'a'), jage::build::MetalSetLibrary{jage::core::sha256(std::string_view("a")), {jage::core::ChunkRange{0, 40}, jage::core::ChunkRange{48, 16}}});
    made.libraries.emplace(std::string(64, 'b'), jage::build::MetalSetLibrary{jage::core::sha256(std::string_view("b")), {jage::core::ChunkRange{8, 56}}});
    const std::string text = jage::build::metal_set_text(made);
    jage::build::MetalSet read;
    std::string why;
    JAGE_CHECK(p::write_text(file, text) && jage::build::read_metal_set(set, read, &why) && why.empty() && read.folder == set);
    JAGE_CHECK(read.identity == made.identity && read.store_bytes == 64 && read.store_hash == made.store_hash && read.libraries.size() == 2 && jage::build::metal_set_text(read) == text);
    JAGE_CHECK(read.libraries.begin()->second.chunks == made.libraries.begin()->second.chunks && read.libraries.begin()->second.hash == made.libraries.begin()->second.hash);
    // no file is no set and no complaint
    JAGE_CHECK(!jage::build::read_metal_set(base_dir.path(), read, &why) && why.empty());
    struct Row { std::string from, to, says; };
    const Row rows[] = {
        {"\"version\":2", "\"version\":1", "is version 1 of the engine's Metal libraries, and this engine reads version 2"},
        {"\"version\":2", "\"version\":3", "is version 3"},
        {"jage-metal-libraries", "jage-metal", "is not of the format"},
        {"[0,40,48,16]", "[0,40,48,17]", "outside the store's 64 bytes"},
        {"[0,40,48,16]", "[64,1]", "outside the store's 64 bytes"},
        {"[0,40,48,16]", "[0,40,48]", "half a chunk range"},
        {"[0,40,48,16]", "[0,40,-48,16]", "no offset and length"},
        {"[0,40,48,16]", "[0,40,48,1.5]", "no offset and length"},
        {"[0,40,48,16]", "[0,40,48,8]", "names 48 bytes in its chunks and 56 as its length"},
        {"[8,56]", "[8,18446744073709551615]", "outside the store's 64 bytes"},
        {std::string(64, 'b'), std::string(64, 'a'), "has the key of a library before it"},
        {std::string(64, 'b'), std::string(63, 'b') + "g", "not 64 hex digits"},
        {"\"compiler\":\"Apple metal version 1 (stand-in)\"", "\"compiler\":\"\"", "names no compiler"},
        {"libraries.store", "../other.store", "names a store that is not libraries.store"},
        {"\"libraries\":[", "\"libraries\":2,\"was\":[", "has no array member 'libraries'"},
    };
    for (const Row& r : rows) {
        std::string changed = text;
        const std::size_t at = changed.find(r.from);
        JAGE_CHECK(at != std::string::npos);
        if (at == std::string::npos) continue;
        changed.replace(at, r.from.size(), r.to);
        why.clear();
        jage::test::check(p::write_text(file, changed) && !jage::build::read_metal_set(set, read, &why) && why.starts_with(file + " ") && why.find(r.says) != std::string::npos && read.folder.empty() && read.libraries.empty(),
                          r.to + ": " + why);
    }
    // a file cut anywhere reads as no set, with the file's name
    for (const std::size_t length : {std::size_t{0}, std::size_t{1}, text.size() / 2, text.size() - 3}) {
        why.clear();
        JAGE_CHECK(p::write_text(file, text.substr(0, length)) && !jage::build::read_metal_set(set, read, &why) && why.starts_with(file + " "));
    }
    // a set of no library reads, and answers for no shader
    jage::build::MetalSet none;
    none.identity = made.identity;
    none.store_hash = jage::core::sha256(std::string_view());
    JAGE_CHECK(p::write_text(file, jage::build::metal_set_text(none)) && jage::build::read_metal_set(set, read, &why) && read.libraries.empty());
    jage::build::MetalToolchain bare;
    bare.minimum_system = "15.0";
    bare.missing = "no Xcode: two steps";
    bare.shipped = read;
    const std::string mine = "fragment float4 fsMain() { return 1; }\n";
    const std::vector<std::span<const std::uint8_t>> one{std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(mine.data()), mine.size())};
    const std::vector<std::string> names{"glow.slang fsMain"};
    std::vector<std::vector<std::uint8_t>> libraries;
    jage::build::MetalCount count;
    std::string error;
    JAGE_CHECK(!jage::build::metal_libraries(bare, one, names, p::join(base_dir.path(), "elsewhere"), 1, libraries, count, error) && error.starts_with("1 shader of this game is not among those the engine brings compiled"));
}

// A built player killed in the shader check names the signal and its peak memory, and its home (the player log) and run.txt stay in the
// folder the check keeps; a later check clears that folder (manual 28, "Precompiled shaders").
JAGE_TEST(shader_census, a_player_killed_in_the_check_names_its_signal_and_keeps_its_log) {
#if defined(_WIN32)
    std::printf("    a POSIX signal: skipped on Windows\n");
#else
    const jage::test::TempDir dir_tmp("shader-check-killed");
    const std::string& dir = dir_tmp.path();
    const std::string player = p::join(dir, "player.sh");
    JAGE_CHECK(p::write_text(player, "#!/bin/sh\nset -eu\nmkdir -p \"$HOME/Library/Logs\"\necho 'the last line before the end' > \"$HOME/Library/Logs/player.log\"\nkill -KILL $$\n") && p::set_executable(player));
    std::vector<d::CensusRun> runs(1);
    runs[0].tier = "high";
    std::vector<std::string> misses;
    std::string error;
    const std::string keep = p::join(dir, "shader-check-failed");
    JAGE_CHECK(!d::check_built(player, runs, misses, error, keep));
    std::printf("    %s\n", error.substr(0, error.find('\n')).c_str());
    JAGE_CHECK(error.find("killed by signal 9 (SIGKILL), peak resident ") != std::string::npos && error.find("kept in " + keep) != std::string::npos);
    std::string log, run;
    JAGE_CHECK(p::read_text(p::join(keep, "home/Library/Logs/player.log"), log) && log == "the last line before the end\n");
    JAGE_CHECK(p::read_text(p::join(keep, "run.txt"), run) && run.find("killed by signal 9 (SIGKILL)") != std::string::npos);
    // a check that passes clears the record of the failed one
    JAGE_CHECK(p::write_text(player, "#!/bin/sh\nset -eu\nexit 0\n") && p::set_executable(player));
    std::uint64_t peak = 0;
    JAGE_CHECK(d::check_built(player, runs, misses, error, keep, &peak) && misses.empty() && !p::exists(keep));
    // a green check records the player's peak resident memory as well
    std::printf("    a passing check's player: peak resident %llu bytes\n", static_cast<unsigned long long>(peak));
    JAGE_CHECK(peak > 0);
    (void)p::remove_directory(dir);
#endif
}

JAGE_TEST(shader_census, tier_pipeline_ceiling_defaults_to_1024_and_enforces_project_override) {
    std::uint64_t ceiling = 0;
    std::string error;
    JAGE_CHECK(d::parse_max_pipelines_per_tier(nullptr, ceiling, error) && ceiling == jage::build::kDefaultMaxPipelinesPerTier && ceiling == 1024);
    const j::Value ok_override = parse(R"({"max_pipelines_per_tier": 2048})");
    JAGE_CHECK(d::parse_max_pipelines_per_tier(&ok_override, ceiling, error) && ceiling == 2048);
    const j::Value bad_zero = parse(R"({"max_pipelines_per_tier": 0})");
    JAGE_CHECK(!d::parse_max_pipelines_per_tier(&bad_zero, ceiling, error) && error.find("build.max_pipelines_per_tier") != std::string::npos);
    const j::Value bad_str = parse(R"({"max_pipelines_per_tier": "1024"})");
    JAGE_CHECK(!d::parse_max_pipelines_per_tier(&bad_str, ceiling, error));
    const std::vector<jage::build::TierPipelineCount> tiers{{"low", 94, 52549}, {"high", 1100, 600000}};
    error.clear();
    JAGE_CHECK(!d::check_tier_pipeline_ceiling(tiers, 1024, error));
    JAGE_CHECK(error.find("tier high") != std::string::npos && error.find("1100") != std::string::npos && error.find("600000") != std::string::npos && error.find("1024") != std::string::npos);
    error.clear();
    JAGE_CHECK(d::check_tier_pipeline_ceiling(tiers, 2048, error) && error.empty());
}

namespace {
// This test binary as a census or check child of the given mode (main.cpp), with a stall limit (2 s), while it lives.
struct StandIn {
    explicit StandIn(const char* mode, const char* stall = "2") {
        JAGE_CHECK(p::set_env("JAGE_BUILD_TEST_CHILD", mode));
        JAGE_CHECK(p::set_env("JAGE_BUILD_STALL_SECONDS", stall));
    }
    ~StandIn() {
        (void)p::unset_env("JAGE_BUILD_TEST_CHILD");
        (void)p::unset_env("JAGE_BUILD_STALL_SECONDS");
    }
    StandIn(const StandIn&) = delete;
    StandIn& operator=(const StandIn&) = delete;
};
std::uint32_t process_named(const std::string& error) {
    const std::size_t at = error.find("(process ");
    return at == std::string::npos ? 0u : static_cast<std::uint32_t>(std::strtoul(error.c_str() + at + 9, nullptr, 10));
}
}  // namespace

JAGE_TEST(shader_census, the_same_unmapped_shader_counts_once_across_sites_but_keeps_distinct_options) {
    const StandIn child("sites");
    std::vector<d::CensusRun> runs(1);
    runs[0].frames = 1;
    std::vector<std::string> misses;
    std::string error;
    JAGE_CHECK(d::check_built(p::executable_path(), runs, misses, error, {}));
    JAGE_CHECK(misses.size() == 2 && misses.front().find("first") != std::string::npos && misses.back().find("30081") != std::string::npos);
}

// Every tier names its forms before a run compiles, so a small tier that plays first compiles nothing for a build that stops: the error names the largest groups first and the file that holds every form.
JAGE_TEST(shader_census, a_tier_above_the_ceiling_stops_before_any_run_compiles_and_names_its_largest_groups) {
    const jage::test::TempDir project_dir = scratch("ceiling");
    const std::string& project = project_dir.path();
    const StandIn child("over", "20");
    std::vector<d::CensusRun> runs(2);
    runs[0].tier = "low";
    runs[1].tier = "high";
    std::map<std::string, d::CensusRequest> requests;
    std::vector<std::uint8_t> pipelines;
    std::string error, text;
    const auto compiled = [&](const char* tier) { return p::exists(p::join(project, std::string("cache/build/shaders-test/compiled-") + tier)); };
    const std::string lists = p::join(project, "cache/build/pipelines-test"), file = d::tier_list_file(lists, "high");
    const auto census = [&](std::uint64_t ceiling) {
        return d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache/build/shaders-test"), requests, pipelines, error,
                             jage::rhi::TargetLimits::None, {}, nullptr, nullptr, nullptr, {}, nullptr, false, {}, ceiling, lists);
    };
    JAGE_CHECK(!census(4) && !compiled("low") && !compiled("high"));
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(error == "the materials of the quality tier high ask for 5 pipelines, above build.max_pipelines_per_tier (4): the build stopped before it compiled their shaders. "
                        "Most of them: 3 Lit, opaque, under decals; 1 Foliage, opaque; 1 Lit, shadow. Every one is in " + file);
    JAGE_CHECK(p::read_text(file, text) && text.find("The project's materials ask for 5:\n3  Lit, opaque, under decals\n") != std::string::npos && text.find("variant 7\n") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(project, "cache/build/census-failed")));
    // at the ceiling the census ends as ever; a tier the exact list puts above it later is named from the same file
    JAGE_CHECK(p::remove_file(file) && census(5) && compiled("low") && compiled("high") && p::read_text(file, text) && text.find("variant 7\n") != std::string::npos);
    JAGE_CHECK(!d::check_tier_pipeline_ceiling({{"high", 9, 100}}, 5, error, lists) && error.find("tier high") != std::string::npos &&
               error.find("Most of them: 3 Lit, opaque, under decals; ") != std::string::npos && error.ends_with("Every one is in " + file));
}

// A census or check child that never answers is ended at its stall limit, and the error names the run, its last step and its record.
JAGE_TEST(shader_census, a_child_that_never_answers_ends_at_its_stall_limit_naming_the_run_and_its_record) {
    const jage::test::TempDir project_dir = scratch("stall");
    const std::string& project = project_dir.path();
    std::vector<d::CensusRun> runs(1);
    runs[0].frames = 3;
    std::map<std::string, d::CensusRequest> requests;
    std::vector<std::uint8_t> pipelines;
    std::string error;
    {
        const StandIn child("silent");
        const std::int64_t start = p::monotonic_ns();
        JAGE_CHECK(!d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache/build/shaders-test"), requests, pipelines, error));
        const std::int64_t took_ms = (p::monotonic_ns() - start) / 1'000'000;
        std::printf("    the silent census child ended after %lld ms: %s\n", static_cast<long long>(took_ms), error.c_str());
        (void)jage::test::hang_guard("shader_census a silent child ended at its 2 s stall limit", static_cast<double>(took_ms), 60'000, "ms");
    }
    const std::string record = p::join(project, "cache/build/census-failed");
    JAGE_CHECK(error.find("the shader census run 1 of 1 (the boot scenes, 3 frames) made no progress for 2 s and was ended (process ") == 0);
    JAGE_CHECK(error.find("; it wrote no step after it started; its output and steps are kept in " + record + " (run-1.txt, steps-1.txt)") != std::string::npos);
    const std::uint32_t pid = process_named(error);
    JAGE_CHECK(pid != 0 && !p::process_alive(pid));
    JAGE_CHECK(p::exists(p::join(record, "run-1.txt")) && p::exists(p::join(record, "steps-1.txt")));
    // where it stood, in the record too
    std::string stacks;
    JAGE_CHECK(error.find("; the stacks of its threads are in " + p::join(record, "stacks-1.txt")) != std::string::npos);
    JAGE_CHECK(p::read_text(p::join(record, "stacks-1.txt"), stacks) && stacks.find("stand_in") != std::string::npos);
    // the check's player alike, its last step named
    std::vector<std::string> misses;
    const std::string keep = p::join(project, "shader-check-failed");
    {
        const StandIn child("stuck");
        JAGE_CHECK(!d::check_built(p::executable_path(), runs, misses, error, keep));
    }
    std::printf("    the stuck check child: %s\n", error.c_str());
    JAGE_CHECK(error.find("the shader check of " + p::executable_path() + " playing the boot scenes, 3 frames made no progress for 2 s and was ended") == 0);
    JAGE_CHECK(error.find(", was \"compile Stand-in.slang fsStuck\"; its player log, run.txt and steps.txt are kept in " + keep) != std::string::npos);
    JAGE_CHECK(error.find("; the stacks of its threads are in " + p::join(keep, "stacks.txt")) != std::string::npos && p::read_text(p::join(keep, "stacks.txt"), stacks) &&
               stacks.find("stand_in") != std::string::npos);
    const std::uint32_t check_pid = process_named(error);
    JAGE_CHECK(check_pid != 0 && !p::process_alive(check_pid));
    std::string steps;
    JAGE_CHECK(p::read_text(p::join(keep, "steps.txt"), steps) && steps.find("\tcompile Stand-in.slang fsStuck\n") != std::string::npos);
}

namespace {
// census-build <folder> (main.cpp): a census whose player names its pid in <folder>/census.pid and then waits 120 s
int census_in(const char* folder, bool check) {
    if (!p::set_env("JAGE_BUILD_TEST_CHILD", std::string(check ? "check-files:" : "silent:") + folder) || !p::set_env("JAGE_BUILD_STALL_SECONDS", "110")) return 2;
    if (check) {
        std::vector<std::string> scenes, misses;
        for (int i = 1; i < 10; ++i) scenes.push_back("Room" + std::to_string(i));
        std::vector<d::CensusRun> checks;
        std::vector<std::vector<std::string>> keywords;
        std::string why;
        if (!d::census_runs(nullptr, folder, scenes, {"low", "medium", "high"}, checks, keywords, why) || checks.size() != 30) return 2;
        if (!d::check_built(p::executable_path(), checks, misses, why, {}, nullptr, nullptr, 0)) return 3;
        return misses == std::vector<std::string>{"stage-0", "stage-29"} ? 0 : 4;
    }
    std::vector<d::CensusRun> runs(1);
    runs[0].frames = 3;
    std::map<std::string, d::CensusRequest> requests;
    std::vector<std::uint8_t> pipelines;
    std::string error;
    return d::run_census(folder, "desktop", {}, {}, runs, p::join(folder, "cache/build/shaders-test"), requests, pipelines, error) ? 0 : 1;
}
}  // namespace
extern int (*census_build)(const char* folder, bool check);
[[maybe_unused]] static const bool g_census_build = (census_build = &census_in, true);

JAGE_TEST(shader_census, thirty_checks_hold_one_home_at_a_time_unless_kept) {
    for (const bool keep : {false, true}) {
        const auto folder = scratch("check-files");
        JAGE_CHECK(p::create_directories(folder.path()));
        const std::string_view args[] = {"check-build", folder.path()};
        const std::pair<std::string, std::string> env[] = {{"JAGE_KEEP_TEST_TEMP", keep ? "1" : "0"}, {"TMPDIR", folder.path()}, {"TMP", folder.path()}, {"TEMP", folder.path()}};
        p::ProcessResult result;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, result, {}, env) && result.exit_code == 0);
        std::string root;
        int peak = 0;
        for (int i = 0; i < 30; ++i) {
            std::string sample;
            JAGE_CHECK(p::read_text(p::join(folder.path(), "sample-" + std::to_string(i)), sample));
            const auto end = sample.find('\n');
            if (end == std::string::npos) { JAGE_CHECK(false); return; }
            peak = std::max(peak, std::atoi(sample.c_str()));
            if (i == 0) root = sample.substr(end + 1);
            JAGE_CHECK(root == sample.substr(end + 1));
        }
        std::printf("    10 scenes, 3 tiers, serial checks, keep %d: peak %d run folders\n", keep ? 1 : 0, peak);
        JAGE_CHECK(peak == (keep ? 30 : 1));
        if (!keep) {
            JAGE_CHECK(!p::exists(root));
            continue;
        }
        const std::string owner(p::parent_path(root));
        JAGE_CHECK(p::exists(p::join(owner, ".jage-keep")) && p::exists(p::join(root, "0/home/pages")) && p::exists(p::join(root, "29/shaders/missing.txt")));
        JAGE_CHECK(p::normalize(p::parent_path(owner)) == p::normalize(folder.path()));
    }
}

// Bug: a build killed during its census left the players compiling for many minutes, with nobody to read what they found.
JAGE_TEST(shader_census, a_killed_build_leaves_no_census_player) {
    const jage::test::TempDir folder = scratch("killed-build");
    p::Process build;
    const std::string_view args[] = {"census-build", folder.path()};
    JAGE_CHECK(build.start(p::ProgramClass::Engine, p::executable_path(), args));
    std::string text;
    for (const jage::test::HangDeadline wait; !(p::read_text(p::join(folder.path(), "census.pid"), text) && text.ends_with('\n')) && wait.open();) p::sleep_ns(10'000'000);
    const std::uint32_t player = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
    JAGE_CHECK(player != 0 && player != build.pid() && p::process_alive(player));
    if (player == 0) return;
    build.kill();
    const std::int64_t killed = p::monotonic_ns();
    for (const jage::test::HangDeadline wait(30.0); (build.running() || p::process_alive(player)) && wait.open();) p::sleep_ns(20'000'000);
    std::printf("    the census player was %s %lld ms after its build was killed\n", p::process_alive(player) ? "alive" : "gone", static_cast<long long>((p::monotonic_ns() - killed) / 1'000'000));
    JAGE_CHECK(!build.running() && !p::process_alive(player));
}

// Bug: the check of a built player played three runs side by side whatever they took: 21 GB each in one game, on a machine of 24.
JAGE_TEST(shader_census, players_side_by_side_fit_into_half_the_memory) {
    constexpr std::uint64_t kGiB = std::uint64_t{1} << 30;
    JAGE_CHECK(d::census_players(3, 21 * kGiB, 24 * kGiB, 18) == 1);
    JAGE_CHECK(d::census_players(3, 21 * kGiB, 125 * kGiB, 48) == 2);
    JAGE_CHECK(d::census_players(3, 47 * kGiB, 125 * kGiB, 48) == 1);
    JAGE_CHECK(d::census_players(3, 2 * kGiB, 24 * kGiB, 18) == 3 && d::census_players(2, 2 * kGiB, 24 * kGiB, 18) == 2 && d::census_players(9, 1, 125 * kGiB, 48) == d::kMostCensusPlayers);
    JAGE_CHECK(d::census_players(3, 2 * kGiB, 24 * kGiB, 4) == 1);
    // a memory or a peak nobody could read
    JAGE_CHECK(d::census_players(3, 21 * kGiB, 0, 48) == 1 && d::census_players(3, 0, 125 * kGiB, 48) == 1);
}

// Bug: a build in a container of 24 GB on a machine of 122 played three runs of 6 GB side by side and the kernel ended it.
JAGE_TEST(shader_census, players_side_by_side_count_with_the_containers_limits) {
    constexpr std::uint64_t kGiB = std::uint64_t{1} << 30;
    const jage::test::TempDir tree("census-cgroup", false);
    const std::string cgroups = p::join(tree.path(), "cgroup"), root = p::join(tree.path(), "fs");
    JAGE_CHECK(p::create_directories(root) && p::write_text(cgroups, "0::/\n") && p::write_text(p::join(root, "memory.max"), "25769803776\n") && p::write_text(p::join(root, "cpu.max"), "max 100000\n"));
    const p::MemoryAllowance memory{122 * kGiB, p::cgroup_memory_limit_bytes(root, cgroups)};
    const p::CpuAllowance cpus{24, 8, p::cgroup_quota_millicpus(root, cgroups)};
    const std::string text = d::allowance_text(memory, cpus);
    std::printf("    %s\n", text.c_str());
    JAGE_CHECK(d::census_players(3, 5 * kGiB, memory.bytes(), p::usable_threads(cpus)) == 2);
    JAGE_CHECK(d::census_players(3, 7 * kGiB, memory.bytes(), p::usable_threads(cpus)) == 1);
    JAGE_CHECK(d::census_players(3, 5 * kGiB, memory.bytes(), 24) == 2);  // the memory alone holds it to two
    JAGE_CHECK(text == "24.0 GiB of memory (its container's limit, the machine has 122.0 GiB) and 8 of 24 CPUs");
    JAGE_CHECK(d::allowance_text({122 * kGiB, 0}, {24, 24, 0}) == "122.0 GiB of memory and 24 of 24 CPUs" && d::allowance_text({}, {}) == "an unknown amount of memory and 1 of 1 CPUs");
}

// The finished packs lie on disk while a census plays; a killed build's folder goes with the next build, a running one's stays.
JAGE_TEST(shader_census, parked_files_give_their_bytes_back_and_leave_no_folder) {
    const jage::test::TempDir dir("parked");
    const std::string dead = dir.child("parked-2147483646"), other = dir.child("parked-notes");
    JAGE_CHECK(p::create_directories(dead) && p::write_text(p::join(dead, "0"), "x") && p::create_directories(other));
    std::string mine;
    {
        d::ParkedFiles parked(dir.path());
        std::vector<std::uint8_t> one(std::size_t{3} << 20, 7), two{1, 2, 3}, back;
        std::string first, second, error;
        JAGE_CHECK(parked.park(one, first, error) && parked.park(two, second, error) && error.empty());
        JAGE_CHECK(one.capacity() == 0 && two.capacity() == 0 && first != second);
        JAGE_CHECK(p::read_file(first, back) && back == std::vector<std::uint8_t>(std::size_t{3} << 20, 7) && p::read_file(second, back) && back == std::vector<std::uint8_t>({1, 2, 3}));
        JAGE_CHECK(!p::exists(dead) && p::exists(other));
        mine = std::string(p::parent_path(first));
    }
    JAGE_CHECK(!mine.empty() && !p::exists(mine));
}

// The check's first run plays alone and its peak limits the others; the misses keep the runs' order either way.
JAGE_TEST(shader_census, the_check_plays_as_many_runs_side_by_side_as_its_first_runs_peak_allows) {
    std::vector<d::CensusRun> runs;
    for (const char* tier : {"a", "b", "c", "d"}) {
        runs.emplace_back().frames = 1;
        runs.back().tier = tier;
    }
    std::vector<std::string> serial, misses;
    std::string error;
    std::uint64_t peak = 0;
    {
        const StandIn child("check-serial", "120");
        JAGE_CHECK(d::check_built(p::executable_path(), runs, serial, error, {}, &peak, nullptr, 0));
        JAGE_CHECK(peak > 0);
        JAGE_CHECK(d::check_built(p::executable_path(), runs, misses, error, {}, nullptr, nullptr, peak) && misses == serial);
    }
    std::printf("    a check run's peak %llu bytes, %zu misses: %s\n", static_cast<unsigned long long>(peak), serial.size(), error.c_str());
    JAGE_CHECK(serial.size() == 5 && serial[0].find("\tfsa\t") != std::string::npos && serial[1].find("\tfsShared\t") != std::string::npos && serial[4].find("\tfsd\t") != std::string::npos);
    if (d::census_players(3, 1) < 2) return;
    const StandIn child("check-meet", "120");
    d::ChildSteps steps;
    JAGE_CHECK(d::check_built(p::executable_path(), runs, misses, error, {}, nullptr, &steps, 5 * peak) && misses == serial);
    JAGE_CHECK(steps.players == 2);  // half of five peaks holds two
}

// The first run fills the shader cache alone, the others play side by side; what they asked merges in the runs' order, and so does a failure.
JAGE_TEST(shader_census, the_runs_after_the_first_play_side_by_side_and_merge_in_their_order) {
    const jage::test::TempDir project_dir = scratch("side-by-side");
    const std::string& project = project_dir.path();
    // the developer has played the game: no run reads that folder or leaves one beside it
    std::string saved_root;
    const bool had_root = p::get_env("JAGE_USER_DATA_DIR", saved_root);
    const std::string user = p::absolute_path(p::join(project, "user")), game = p::join(user, "jage-census-test");
    JAGE_CHECK(p::create_directories(p::join(game, "client")) && p::write_text(p::join(game, "client/preferences.json"), "de") && p::write_text(p::join(game, "jage-layout"), "2\n") && p::set_env("JAGE_USER_DATA_DIR", user));
    std::vector<d::CensusRun> runs;
    for (const char* tier : {"a", "b", "c", "d"}) {
        runs.emplace_back().frames = 1;
        runs.back().tier = tier;
    }
    std::map<std::string, d::CensusRequest> requests;
    std::vector<std::uint8_t> pipelines;
    std::string error;
    JAGE_CHECK(d::census_players(0, 1) == 1 && d::census_players(1, 1) == 1 && d::census_players(100, 1) <= d::kMostCensusPlayers && d::census_players(100, p::memory_allowance().bytes()) == 1);
    {
        const StandIn child(d::census_players(3, 1) > 1 ? "meet" : "runs", "120");
        JAGE_CHECK(d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache-a"), requests, pipelines, error));
    }
    std::printf("    %zu players side by side: %s\n", d::census_players(3, 1), error.c_str());
    JAGE_CHECK(requests.size() == 5 && requests["shared"].line == "a" && requests["d"].line == "d");
    runs[1].tier = "refused";
    const StandIn child("runs", "120");
    JAGE_CHECK(!d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache-b"), requests, pipelines, error));
    JAGE_CHECK(error.starts_with("the shader census run of the boot scenes at tier refused, 1 frames ended with exit code 7"));
    JAGE_CHECK(p::exists(p::join(project, "cache/build/census-failed/run-2.txt")) && !p::exists(p::join(project, "cache/build/census-failed/run-3.txt")));
#if !defined(_WIN32)
    // a run a signal ended names the signal and its peak memory in the message itself, and after SIGKILL who may have sent it
    runs[1].tier = "killed";
    JAGE_CHECK(!d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache-c"), requests, pipelines, error));
    std::printf("    %s\n", error.substr(0, error.find('\n')).c_str());
    JAGE_CHECK(error.starts_with("the shader census run of the boot scenes at tier killed, 1 frames was killed by signal 9 (SIGKILL), peak resident "));
    JAGE_CHECK(error.find(" (nothing of the build sent it: the system or the memory limit of its container may have ended the run); its output and steps are kept in ") != std::string::npos);
#endif
    JAGE_CHECK(had_root ? p::set_env("JAGE_USER_DATA_DIR", saved_root) : p::unset_env("JAGE_USER_DATA_DIR"));
    std::string kept;
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::read_text(p::join(game, "client/preferences.json"), kept) && kept == "de" && p::list_directory(game, left) && left.size() == 2);
}

// Bug: a build an MCP call started kept its census files in its own temp folder, where the confined players may not write: "wrote no request log".
JAGE_TEST(shader_census, a_confined_builds_players_write_their_census_below_the_project) {
    const jage::test::TempDir project_dir = scratch("confined"), other_dir = scratch("confined-other");
    const std::string& project = project_dir.path();
    std::vector<d::CensusRun> runs(2);
    runs[0].frames = runs[1].frames = 1;
    runs[0].tier = "a";
    runs[1].tier = "b";
    // of a build that was ended: no process has this id
    JAGE_CHECK(p::create_directories(p::join(project, "cache/build/census-run-4294967294-0")));
    std::map<std::string, d::CensusRequest> requests;
    std::vector<std::uint8_t> pipelines;
    std::string error;
    {
        const StandIn child("runs", "120");
        const p::ConfinementScope held({{project}, {}});
        JAGE_CHECK(!p::write_text(p::join(other_dir.path(), "a"), ""));
        JAGE_CHECK(d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache/build/shaders-test"), requests, pipelines, error));
    }
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    std::vector<p::FileInfo> left;
    JAGE_CHECK(requests.size() == 3 && p::list_directory(p::join(project, "cache/build"), left) && left.size() == 1 && left[0].name == "shaders-test");
}

JAGE_TEST(shader_census, the_list_of_a_census_names_the_pipelines_of_each_tier) {
    const jage::test::TempDir project_dir = scratch("tiers");
    const std::string& project = project_dir.path();
    std::vector<d::CensusRun> runs(2);
    runs[0].frames = runs[1].frames = 1;
    runs[0].tier = "a";
    runs[1].tier = "b";
    std::map<std::string, d::CensusRequest> requests;
    std::vector<std::uint8_t> pipelines;
    std::vector<jage::build::TierPipelineCount> counts;
    std::string error;
    const StandIn child("tiers", "120");
    JAGE_CHECK(d::run_census(project, "desktop", {}, {}, runs, p::join(project, "shaders"), requests, pipelines, error, jage::rhi::TargetLimits::None, {}, nullptr, &counts));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const auto keys = [&](std::string_view tier) {
        std::vector<std::uint64_t> out;
        for (const jage::rhi::ListedPipeline& listed : jage::rhi::describe_pipeline_list(jage::rhi::pipeline_list_of_tier(pipelines, tier))) out.push_back(listed.first_key);
        return out;
    };
    JAGE_CHECK(counts.size() == 2 && counts[0].pipelines == 2 && counts[1].pipelines == 2 && jage::rhi::pipeline_list_size(pipelines) == 3);
    JAGE_CHECK(keys("a") == std::vector<std::uint64_t>({1, 2}) && keys("b") == std::vector<std::uint64_t>({2, 3}));
}

// Bug: a census run read the whole project, development scenes and all; the build names what it leaves out to every run, and to none when that is nothing.
JAGE_TEST(shader_census, a_census_run_gets_the_list_of_what_the_build_leaves_out) {
    const jage::test::TempDir project_dir = scratch("left-out");
    const std::string& project = project_dir.path();
    std::vector<d::CensusRun> runs(1);
    runs[0].frames = 1;
    runs[0].tier = "a";
    std::map<std::string, d::CensusRequest> requests, whole;
    std::vector<std::uint8_t> pipelines;
    std::string error;
    const std::vector<std::string> left_out{"assets/dev/grey.png", "scenes/greybox/"};
    const StandIn child("runs", "120");
    JAGE_CHECK(d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache-a"), requests, pipelines, error, jage::rhi::TargetLimits::None, {}, nullptr, nullptr, nullptr, left_out));
    const std::string& got = requests["left-out"].line;
    JAGE_CHECK(requests.size() == 1 && got.find("\"assets/dev/grey.png\"") != std::string::npos && got.find("\"scenes/greybox/\"") != std::string::npos);
    JAGE_CHECK(d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache-b"), whole, pipelines, error));
    JAGE_CHECK(whole.size() == 2 && whole.contains("shared"));
}

// What the engine's package proved is not made in a census, and what the census made is not made in the check of the same build.
JAGE_TEST(shader_census, a_census_takes_the_engines_pipelines_and_its_check_the_censuses) {
    const jage::test::TempDir project_dir = scratch("proven");
    const std::string& project = project_dir.path();
    struct Restore {
        std::string shipped = sh::shipped_directory();
        ~Restore() { sh::set_shipped_directory(shipped); }
    } restore;
    std::vector<d::CensusRun> runs(1);
    runs[0].frames = 1;
    std::map<std::string, d::CensusRequest> requests;
    std::vector<std::uint8_t> pipelines;
    std::string error;
    const StandIn child("proven", "120");
    const auto census = [&](sh::MadePipelines& made, bool list_only = false) {
        return d::run_census(project, "desktop", {}, {}, runs, p::join(project, "shaders"), requests, pipelines, error, jage::rhi::TargetLimits::None, {}, nullptr, nullptr, nullptr, {}, &made, list_only);
    };
    sh::set_shipped_directory(p::join(project, "engine"));
    sh::MadePipelines alone, made;
    JAGE_CHECK(d::engine_made_pipelines().empty() && census(alone) && alone.backend == "stand-in" && alone.hashes == std::set<std::uint64_t>({6}));
    sh::MadePipelines listed;
    JAGE_CHECK(census(listed, true) && listed.hashes.empty());  // the census of jage build --shaders-only
    JAGE_CHECK(p::create_directories(p::join(project, "engine")) && sh::write_made_pipelines(p::join(p::join(project, "engine"), sh::kMadePipelinesFile), {"stand-in", {5}}));
    JAGE_CHECK(census(made) && made.hashes == std::set<std::uint64_t>({5, 6}));
    std::printf("    the census's pipelines: %zu without the engine's, %zu with them; %s\n", alone.hashes.size(), made.hashes.size(), error.c_str());
    const std::string file = p::join(project, "pipelines.made");
    std::vector<std::string> misses;
    JAGE_CHECK(sh::write_made_pipelines(file, made) && d::check_built(p::executable_path(), runs, misses, error, {}, nullptr, nullptr, {}, file) && misses.empty());
    JAGE_CHECK(!d::check_built(p::executable_path(), runs, misses, error, {}) && error.find("exit code 9") != std::string::npos);
}

// A build whose pipelines no driver checked is no game: it is refused beside whatever makes one, before anything is read.
JAGE_TEST(shader_census, a_shaders_only_build_is_refused_as_a_release_a_server_and_with_an_out_folder) {
    const jage::test::TempDir tmp("shaders-only");
    const std::string out = p::join(tmp.path(), "out"), host = jage::build::host_platform();
    using Args = std::vector<std::string_view>;
    for (const Args& more : {Args{"--out", out}, Args{"--release"}, Args{"--server"}, Args{"--base", out}}) {
        Args args{"build", tmp.path(), "--platform", host, "--shaders-only"};
        args.insert(args.end(), more.begin(), more.end());
        jage::platform::ProcessResult pr;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, pr) && pr.exit_code == 2 && pr.stdout_text.starts_with("--shaders-only makes no game"));
    }
    jage::build::BuildOptions o;
    o.project = tmp.path();
    o.platform = host;
    o.shaders_only = o.release = true;
    jage::build::BuildResult r;
    std::string error;
    JAGE_CHECK(!jage::build::build_project(o, r, error) && error.starts_with("--shaders-only makes no game"));
    o.release = false;
    o.out = out;
    error.clear();
    JAGE_CHECK(!jage::build::build_project(o, r, error) && error.starts_with("--shaders-only makes no game") && !p::exists(out));
}

// The limit is time without a step, not the run's time: a child that keeps stepping past it is not ended; a refused limit is the default.
JAGE_TEST(shader_census, a_child_that_keeps_stepping_past_the_stall_limit_is_not_ended) {
    const jage::test::TempDir project_dir = scratch("stepping");
    const std::string& project = project_dir.path();
    std::vector<d::CensusRun> runs(1);
    runs[0].frames = 3;
    std::map<std::string, d::CensusRequest> requests;
    std::vector<std::uint8_t> pipelines;
    std::string error;
    d::ChildSteps steps;
    // a limit that is no whole number of seconds from 1 to 3600 is refused for the default
    JAGE_CHECK(p::set_env("JAGE_BUILD_STALL_SECONDS", "10m") && d::child_stall_ms() == d::kDefaultChildStallMs);
    // 5 s: headroom for a slow start of the stand-in on a loaded machine, which is its first step
    const StandIn child("stepping", "5");
    const std::int64_t start = p::monotonic_ns();
    JAGE_CHECK(d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache/build/shaders-test"), requests, pipelines, error, jage::rhi::TargetLimits::None, {}, nullptr, nullptr, &steps));
    const std::int64_t took_ms = (p::monotonic_ns() - start) / 1'000'000;
    std::printf("    the stepping child ran %lld ms, longest step %lld ms at %s; %s\n", static_cast<long long>(took_ms), static_cast<long long>(steps.longest_ms), steps.longest.c_str(), error.c_str());
    // 21 steps 300 ms apart: the run outlasts the 5 s limit while no step does
    JAGE_CHECK(!steps.longest.empty() && steps.longest_ms > 0);
    (void)jage::test::hang_guard("shader_census the stepping child's longest step, under its 5 s stall limit", static_cast<double>(steps.longest_ms), 5'000, "ms");
}

// Bug: a census or check run that had written its lists failed the build as silent while its device ended.
JAGE_TEST(shader_census, a_child_that_told_its_result_and_does_not_end_is_ended_and_its_lists_are_taken) {
    const jage::test::TempDir project_dir = scratch("told");
    const std::string& project = project_dir.path();
    std::vector<d::CensusRun> runs(1);
    runs[0].frames = 3;
    std::map<std::string, d::CensusRequest> requests;
    std::vector<std::uint8_t> pipelines;
    std::vector<std::string> misses;
    std::string error;
    const StandIn child("told");
    const std::int64_t start = p::monotonic_ns();
    JAGE_CHECK(d::run_census(project, "desktop", {}, {}, runs, p::join(project, "cache/build/shaders-test"), requests, pipelines, error));
    JAGE_CHECK(d::check_built(p::executable_path(), runs, misses, error, p::join(project, "shader-check-failed")) && misses.empty());
    const std::int64_t took_ms = (p::monotonic_ns() - start) / 1'000'000;
    std::printf("    a census and a check child ended after %lld ms: %s\n", static_cast<long long>(took_ms), error.c_str());
    (void)jage::test::hang_guard("shader_census two told children ended at their 2 s stall limit", static_cast<double>(took_ms), 60'000, "ms");
    JAGE_CHECK(error.empty() && !p::exists(p::join(project, "cache/build/census-failed")));
}

// Parallel retarget_requests and census_entries produce byte-identical entries and shader tables to single-worker execution.
JAGE_TEST(shader_census, parallel_retarget_and_census_entries_match_serial_byte_for_byte) {
    if (!sh::compiler_available()) return;
    const std::string saved_cache = sh::cache_directory();
    const jage::test::TempDir base_dir = scratch("parallel-parity");
    const std::string& base = base_dir.path();
    const std::string seed_cache = p::join(base, "cache-seed");
    const std::string serial_cache = p::join(base, "cache-serial");
    const std::string parallel_cache = p::join(base, "cache-parallel");
    JAGE_CHECK(p::create_directories(seed_cache) && p::create_directories(serial_cache) && p::create_directories(parallel_cache));

    const std::string lib = sh::engine_library_path();
    std::vector<sh::CompileRequest> seed;
    auto add = [&](const std::string& file, const std::vector<std::string>& search, const char* entry, sh::Stage stage) {
        sh::CompileRequest r;
        r.source_path = file;
        r.search_paths = search;
        r.entry = entry;
        r.stage = stage;
        r.target = sh::Target::Metal;
        r.profile = "low";
        seed.push_back(std::move(r));
    };
    const std::vector<std::string> rhi_search{p::join(lib, "rhi")};
    const std::vector<std::string> rnd_search{p::join(lib, "rhi"), p::join(lib, "renderer")};
    add(p::join(p::join(lib, "rhi"), "flat.slang"), rhi_search, "vsMain", sh::Stage::Vertex);
    add(p::join(p::join(lib, "rhi"), "flat.slang"), rhi_search, "fsMain", sh::Stage::Fragment);
    add(p::join(p::join(lib, "renderer"), "lit.slang"), rnd_search, "vsMain", sh::Stage::Vertex);
    add(p::join(p::join(lib, "renderer"), "lit.slang"), rnd_search, "fsMain", sh::Stage::Fragment);

    sh::set_cache_directory(seed_cache);
    std::map<std::string, d::CensusRequest> requests;
    for (const sh::CompileRequest& r : seed) {
        const sh::CompileResult res = sh::compile(r);
        JAGE_CHECK(res.ok);
        requests[sh::key_hex(res.key)] = d::CensusRequest{"ok", sh::request_line(r)};
    }
    sh::set_cache_directory(saved_cache);

    const bool had_jobs = jage::jobs::started();
    const unsigned prev_workers = jage::jobs::worker_count();
    auto run_with_workers = [&](unsigned workers, const std::string& cache, std::map<std::string, d::CensusRequest>& retargeted,
                                std::map<std::uint64_t, jage::rhi::RetargetedShader>& listed, std::vector<d::ShaderEntry>& entries) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(workers);
        std::string err;
        std::vector<std::string> warnings;
        const bool ok_ret = d::retarget_requests(requests, base, cache, sh::Target::Spirv, retargeted, listed, err);
        JAGE_CHECK(ok_ret && err.empty());
        const bool ok_ent = d::census_entries(retargeted, base, cache, false, entries, warnings, err);
        JAGE_CHECK(ok_ent && err.empty() && warnings.empty());
        jage::jobs::stop();
    };

    std::map<std::string, d::CensusRequest> serial_ret, par_ret;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> serial_listed, par_listed;
    std::vector<d::ShaderEntry> serial_entries, par_entries;
    run_with_workers(1, serial_cache, serial_ret, serial_listed, serial_entries);
    run_with_workers(4, parallel_cache, par_ret, par_listed, par_entries);
    if (had_jobs) jage::jobs::start(prev_workers);

    JAGE_CHECK(serial_ret.size() == requests.size() && par_ret.size() == serial_ret.size());
    for (const auto& [k, v] : serial_ret) {
        const auto it = par_ret.find(k);
        JAGE_CHECK(it != par_ret.end() && it->second.status == v.status && it->second.line == v.line);
    }
    JAGE_CHECK(serial_listed.size() == par_listed.size());
    for (const auto& [k, s] : serial_listed) {
        const auto it = par_listed.find(k);
        JAGE_CHECK(it != par_listed.end() && it->second.key == s.key && it->second.bindings.size() == s.bindings.size() &&
                   it->second.threadgroup[0] == s.threadgroup[0] && it->second.threadgroup[1] == s.threadgroup[1] && it->second.threadgroup[2] == s.threadgroup[2]);
    }
    JAGE_CHECK(serial_entries.size() == requests.size() && par_entries.size() == serial_entries.size());
    for (std::size_t i = 0; i < serial_entries.size(); ++i) {
        JAGE_CHECK(serial_entries[i].path == par_entries[i].path && !serial_entries[i].bytes.empty() && serial_entries[i].bytes == par_entries[i].bytes);
    }
    JAGE_CHECK(p::remove_directory(base));
}

// A build ships no shader whose uniformity check is still to come, not even on a thread that hands stages out before it.
JAGE_TEST(shader_census, a_build_checks_every_shader_it_ships_before_it_goes_on) {
    if (!sh::compiler_available()) return;
    const std::string saved_cache = sh::cache_directory();
    const jage::test::TempDir base_dir = scratch("checked-first");
    const std::string& base = base_dir.path();
    const std::string cache = p::join(base, "cache");
    std::map<std::string, d::CensusRequest> requests;
    sh::set_cache_directory(p::join(base, "census"));
    for (const char* entry : {"vsMain", "fsMain"}) {
        sh::CompileRequest r;
        r.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "flat.slang");
        r.search_paths = {p::join(sh::engine_library_path(), "rhi")};
        r.entry = entry;
        r.stage = entry[0] == 'v' ? sh::Stage::Vertex : sh::Stage::Fragment;
        r.target = sh::Target::Metal;
        r.profile = "desktop";
        const sh::CompileResult asked = sh::compile(r);
        JAGE_CHECK(asked.ok);
        requests[sh::key_hex(asked.key)] = d::CensusRequest{"ok", sh::request_line(r)};
    }
    sh::set_cache_directory(p::join(base, "build"));  // empty: the build compiles what the census asked for
    std::map<std::string, d::CensusRequest> retargeted;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> listed;
    std::vector<d::ShaderEntry> entries;
    std::vector<std::string> warnings;
    std::string err;
    {
        const sh::ChecksFollow as_in_play;
        JAGE_CHECK(d::retarget_requests(requests, base, cache, sh::Target::Hlsl, retargeted, listed, err) && sh::later_checks() == 0);
        JAGE_CHECK(d::census_entries(retargeted, base, cache, false, entries, warnings, err) && sh::later_checks() == 0);
    }
    sh::set_cache_directory(saved_cache);
    if (!err.empty()) std::printf("    %s\n", err.c_str());
    std::printf("    %zu entries shipped, %zu checks wait\n", entries.size(), sh::later_checks());
    JAGE_CHECK(retargeted.size() == 2 && entries.size() == 2);
}

// Acceptance: ask_external_image_stages compiles both external_image.slang and external_image_ycbcr.slang on every ShaderCode and Mac->SPIR-V retargeting keeps external_image.slang intact.
JAGE_TEST(shader_census, external_image_stages_compile_both_slang_files_and_retarget_to_spirv) {
    if (!sh::compiler_available()) return;
    const jage::test::TempDir base_dir = scratch("external-ycbcr-retarget");
    const std::string& base = base_dir.path();
    const std::string cache = p::join(base, "cache");
    const std::string req_log = p::join(base, "requests.tsv");
    JAGE_CHECK(p::create_directories(cache));
    const std::string before = sh::cache_directory();
    sh::set_cache_directory(cache);
    sh::set_request_log(req_log);
    std::string error;
    const bool ok = jage::rhi::ask_external_image_stages(jage::rhi::ShaderCode::Metal, error);
    sh::set_request_log("");
    sh::set_cache_directory(before);
    JAGE_CHECK(ok);
    std::string log_text;
    JAGE_CHECK(p::read_text(req_log, log_text));
    JAGE_CHECK(log_text.find("rhi/external_image.slang\tfsBackgroundEncoded\t") != std::string::npos);
    JAGE_CHECK(log_text.find("rhi/external_image_ycbcr.slang\tfsBackgroundYCbCrEncoded\t") != std::string::npos);
    // retarget every recorded Metal request to SPIR-V (Mac-hosted Android build path)
    std::map<std::string, d::CensusRequest> recorded;
    std::size_t pos = 0;
    while (pos < log_text.size()) {
        const std::size_t nl = log_text.find('\n', pos);
        const std::string line = log_text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? log_text.size() : nl + 1;
        const std::size_t t1 = line.find('\t');
        const std::size_t t2 = t1 != std::string::npos ? line.find('\t', t1 + 1) : std::string::npos;
        if (t1 == std::string::npos || t2 == std::string::npos) continue;
        recorded[line.substr(0, t1)] = d::CensusRequest{line.substr(t1 + 1, t2 - t1 - 1), line.substr(t2 + 1)};
    }
    JAGE_CHECK(recorded.size() == 7);
    std::map<std::string, d::CensusRequest> spirv_out;
    std::map<std::uint64_t, jage::rhi::RetargetedShader> listed;
    JAGE_CHECK(d::retarget_requests(recorded, base, cache, sh::Target::Spirv, spirv_out, listed, error));
    bool has_android_bg = false, has_ycbcr_bg = false;
    for (const auto& [k, cr] : spirv_out) {
        if (cr.line.find("rhi/external_image.slang\tfsBackgroundEncoded\t") != std::string::npos) has_android_bg = true;
        if (cr.line.find("rhi/external_image_ycbcr.slang\tfsBackgroundYCbCrEncoded\t") != std::string::npos) has_ycbcr_bg = true;
    }
    JAGE_CHECK(spirv_out.size() == 7 && has_android_bg && has_ycbcr_bg);
}

// Acceptance: the GL pass packs each form player.android_graphics_classes lists from one census: every form's list holds every pipeline
// of the census under its own keys, the pack holds both forms' entries and one key-inputs record over them, and a form added needs no census of its own.
JAGE_TEST(shader_census, the_gl_pass_packs_each_listed_form_from_one_census) {
    namespace r = jage::rhi;
    const auto forms_of = [](std::string_view settings) {
        r::GraphicsPacks packs;
        std::string error;
        JAGE_CHECK(r::read_graphics_packs(parse(settings), packs, error));
        return d::gles_census_forms(packs);
    };
    const std::vector<d::CensusForm> both = forms_of("{}");
    JAGE_CHECK(both.size() == 2 && both[0].target == sh::Target::GlslEs && both[0].list_path == "cache/pipelines-gles.list");
    JAGE_CHECK(both[1].target == sh::Target::GlslEsIndexed && both[1].list_path == "cache/pipelines-gles-indexed.list");
    const std::vector<d::CensusForm> ladder = forms_of(R"({"player": {"android_graphics_classes": ["gles"]}})");
    const std::vector<d::CensusForm> indexed = forms_of(R"({"player": {"android_graphics_classes": ["gles-indexed"]}})");
    JAGE_CHECK(ladder.size() == 1 && ladder[0].target == sh::Target::GlslEs && indexed.size() == 1 && indexed[0].target == sh::Target::GlslEsIndexed);
    JAGE_CHECK(forms_of(R"({"player": {"android_graphics_classes": ["vulkan-bounded"]}})").empty());
    if (!sh::compiler_available()) return;
    const jage::test::TempDir base_dir = scratch("gl-forms");
    const std::string& base = base_dir.path();
    const std::string cache = p::join(base, "cache");
    JAGE_CHECK(p::create_directories(cache));
    const std::string before = sh::cache_directory();
    // the census's requests as this machine's player made them, and its pipeline list under their keys
    sh::CompileRequest vs;
    vs.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "flat.slang");
    vs.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    vs.entry = "vsMain";
    vs.stage = sh::Stage::Vertex;
    vs.target = sh::Target::Metal;
    sh::CompileRequest fs = vs;
    fs.entry = "fsMain";
    fs.stage = sh::Stage::Fragment;
    sh::set_cache_directory(cache);
    const sh::CompileResult vs_census = sh::compile(vs), fs_census = sh::compile(fs);
    std::map<sh::Target, std::vector<std::uint64_t>> form_keys;
    for (const sh::Target t : {sh::Target::GlslEs, sh::Target::GlslEsIndexed}) {
        sh::CompileRequest v = vs, f = fs;
        v.target = f.target = t;
        const sh::CompileResult vr = sh::compile(v), fr = sh::compile(f);
        JAGE_CHECK(vr.ok && fr.ok);
        form_keys[t] = {vr.key, fr.key};
    }
    sh::set_cache_directory(before);
    JAGE_CHECK(vs_census.ok && fs_census.ok);
    const std::map<std::string, d::CensusRequest> requests{{sh::key_hex(vs_census.key), d::CensusRequest{"ok", sh::request_line(vs)}},
                                                            {sh::key_hex(fs_census.key), d::CensusRequest{"ok", sh::request_line(fs)}}};
    r::DeviceDesc desc;
    desc.backend = r::Backend::Null;
    desc.prefer_native = false;
    std::unique_ptr<r::Device> dev = r::create_device(desc);
    JAGE_CHECK(dev != nullptr);
    r::record_pipelines(true);
    const std::uint8_t code[4] = {1, 2, 3, 4};
    r::ShaderDesc vd;
    vd.code = code;
    vd.code_hash = vs_census.key;
    vd.name = "census-vs";
    r::ShaderDesc fd = vd;
    fd.stage = r::ShaderStage::Fragment;
    fd.code_hash = fs_census.key;
    fd.name = "census-fs";
    std::unique_ptr<r::ShaderObject> vso = dev->create_shader(vd), fso = dev->create_shader(fd);
    JAGE_CHECK(vso != nullptr && fso != nullptr);
    for (const r::Format f : {r::Format::RGBA8Unorm, r::Format::RGBA16Float}) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vso.get();
        pd.fragment = fso.get();
        pd.color_formats[0] = f;
        pd.name = "census";
        const r::PipelineHandle h = dev->create_graphics_pipeline(pd);
        JAGE_CHECK(h.valid());
        dev->destroy(h);
    }
    r::record_pipelines(false);
    const std::vector<std::uint8_t> census_list = r::recorded_pipelines();
    JAGE_CHECK(r::pipeline_list_size(census_list) == 2);
    const auto has_entry = [](const std::vector<d::ShaderEntry>& entries, std::uint64_t key) {
        return std::any_of(entries.begin(), entries.end(), [&](const d::ShaderEntry& e) { return e.path == "cache/shaders/" + sh::key_hex(key) + ".bin" && !e.bytes.empty(); });
    };
    std::vector<d::FormOutput> made;
    std::vector<d::ShaderEntry> entries;
    std::vector<std::string> warnings;
    std::vector<std::uint8_t> key_inputs;
    std::string error;
    // both forms: each list keeps every pipeline of the census under its own form's keys; the entries and the key-inputs record hold both forms
    JAGE_CHECK(d::form_entries(requests, census_list, both, r::TargetLimits::Gles30, base, cache, false, made, entries, warnings, error, nullptr, &key_inputs));
    JAGE_CHECK(made.size() == 2 && entries.size() == 4 && warnings.empty());
    const std::string key_text(key_inputs.begin(), key_inputs.end());
    for (std::size_t i = 0; i < both.size(); ++i) {
        const std::vector<std::uint64_t>& keys = form_keys[both[i].target];
        JAGE_CHECK(made[i].entries == 2 && r::pipeline_list_size(made[i].pipelines) == r::pipeline_list_size(census_list));
        for (const r::ListedPipeline& lp : r::describe_pipeline_list(made[i].pipelines))
            JAGE_CHECK(lp.first_key == keys[0] && lp.second_key == keys[1] && has_entry(entries, lp.first_key) && has_entry(entries, lp.second_key));
        for (const std::uint64_t k : keys) JAGE_CHECK(key_text.find("\"" + sh::key_hex(k) + "\"") != std::string::npos);
    }
    JAGE_CHECK(made[0].pipelines != made[1].pipelines);
    // one form: its entries and its list alone, from the same census requests and list
    JAGE_CHECK(d::form_entries(requests, census_list, ladder, r::TargetLimits::Gles30, base, cache, false, made, entries, warnings, error));
    JAGE_CHECK(made.size() == 1 && made[0].entries == 2 && entries.size() == 2 && has_entry(entries, form_keys[sh::Target::GlslEs][0]) && !has_entry(entries, form_keys[sh::Target::GlslEsIndexed][0]));
    JAGE_CHECK(d::form_entries(requests, census_list, indexed, r::TargetLimits::Gles30, base, cache, false, made, entries, warnings, error));
    JAGE_CHECK(made.size() == 1 && entries.size() == 2 && has_entry(entries, form_keys[sh::Target::GlslEsIndexed][1]) && !has_entry(entries, form_keys[sh::Target::GlslEs][1]));
    JAGE_CHECK(sh::cache_directory() == before);
}

// A later census pass compiles nothing an earlier pass's census compiled: the census's requests come from the census's folder, only the forms go to the pass's own.
JAGE_TEST(shader_census, a_pass_takes_the_census_requests_from_the_shared_census_folder) {
    if (!sh::compiler_available()) return;
    const jage::test::TempDir base_dir = scratch("gl-census-folder");
    const std::string& base = base_dir.path();
    const std::string census_cache = p::join(base, "shaders-android"), pass_cache = p::join(base, "shaders-android-gles");
    JAGE_CHECK(p::create_directories(census_cache) && p::create_directories(pass_cache));
    const std::string before = sh::cache_directory();
    sh::CompileRequest vs;
    vs.source_path = p::join(p::join(sh::engine_library_path(), "rhi"), "flat.slang");
    vs.search_paths.push_back(p::join(sh::engine_library_path(), "rhi"));
    vs.entry = "vsMain";
    vs.stage = sh::Stage::Vertex;
    vs.target = sh::Target::Spirv;
    sh::CompileRequest fs = vs;
    fs.entry = "fsMain";
    fs.stage = sh::Stage::Fragment;
    sh::set_cache_directory(census_cache);
    const sh::CompileResult vs_census = sh::compile(vs), fs_census = sh::compile(fs);
    sh::set_cache_directory(before);
    JAGE_CHECK(vs_census.ok && fs_census.ok);
    const auto bins = [](const std::string& folder) {
        std::set<std::string> names;
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(folder, files));
        for (const p::FileInfo& f : files)
            if (f.name.size() == 20 && f.name.ends_with(".bin")) names.insert(f.name.substr(0, 16));
        return names;
    };
    const std::set<std::string> census_keys{sh::key_hex(vs_census.key), sh::key_hex(fs_census.key)};
    JAGE_CHECK(bins(census_cache) == census_keys && bins(pass_cache).empty());
    const std::map<std::string, d::CensusRequest> requests{{sh::key_hex(vs_census.key), d::CensusRequest{"ok", sh::request_line(vs)}},
                                                            {sh::key_hex(fs_census.key), d::CensusRequest{"ok", sh::request_line(fs)}}};
    const std::vector<d::CensusForm> forms{d::CensusForm{sh::Target::GlslEs, "cache/pipelines-gles.list"}};
    std::vector<d::FormOutput> made;
    std::vector<d::ShaderEntry> entries;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(d::form_entries(requests, {}, forms, jage::rhi::TargetLimits::Gles30, base, pass_cache, false, made, entries, warnings, error, nullptr, nullptr, census_cache));
    JAGE_CHECK(entries.size() == 2 && error.empty());
    std::set<std::string> form_keys;
    for (const d::ShaderEntry& e : entries) form_keys.insert(e.path.substr(std::string_view("cache/shaders/").size(), 16));
    // the census's folder gains no form, the pass's folder holds the forms alone
    JAGE_CHECK(bins(census_cache) == census_keys && bins(pass_cache) == form_keys);
    JAGE_CHECK(sh::cache_directory() == before);
}
