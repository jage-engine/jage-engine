// The exporter interface of `jage build` (manual 28, "Exporters"): an invented platform registered from outside the engine builds through it.
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "elf_needs.hpp"
#include "exporters/windows_runtime.hpp"
#include "exporting_pe.hpp"
#include "program_identity.hpp"
#include "listed_build.hpp"
#include "runtime_files.hpp"
#include "jage/assets/app_icon.hpp"
#include "jage/assets/image.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/core/command.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace p = jage::platform;
using jage::build::testing::listed_build;
namespace j = jage::core::json;

namespace {

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

// A platform no engine source names: its layout below image/data, its package one file that lists the layout, an option of its own.
class Testbox final : public b::Exporter {
public:
    std::string_view name() const override { return "testbox"; }
    std::string_view display_name() const override { return "Testbox"; }
    std::string_view family() const override { return "console"; }
    bool server() const override { return false; }
    std::span<const b::ExporterOption> options() const override { return kOptions; }

protected:
    std::unique_ptr<b::ExportJob> make_job() const override { return std::make_unique<Job>(); }

private:
    static constexpr b::ExporterOption kOptions[] = {{"label", "text"}};
    class Job final : public b::ExportJob {
    public:
        bool open(const j::Value&, const b::AppSettings&, std::string&) override {
            if (in_.profile_settings != nullptr && in_.profile_settings->type() == j::Type::Object)
                if (const j::Value* splash = in_.profile_settings->find("splash"); splash != nullptr && splash->type() == j::Type::Object)
                    if (const j::Value* style = splash->find("style"); style != nullptr && style->type() == j::Type::String)
                        profile_splash_style_ = style->as_string();
            return true;
        }
        bool check_options(std::string& error) override {
            for (const auto& [k, v] : in_.options->exporter_options) if (k == "label") label_ = v;
            if (label_.empty()) { error = "a testbox build needs --label"; return false; }
            return true;
        }
        std::string layout_folder() const override { return "image/data"; }
        bool earlier_in_layout() const override { return true; }
        bool runtime_file(std::string_view rel, b::LayoutFile& f) const override {
            if (rel == "jage-player") { f.path = "boot/player.bin"; f.executable = true; return true; }
            return b::ExportJob::runtime_file(rel, f);
        }
        void owned(std::set<std::string>& listed) const override { listed.insert("testbox.img"); }
        bool package(b::BuildResult& result, std::string& stage, std::string& error) override {
            j::Value manifest;
            std::string text;
            j::ParseError perr;
            if (!p::read_text(p::join(result.layout, "manifest.json"), text) || !j::parse(text, manifest, perr)) { error = "no manifest"; return false; }
            std::string image = label_ + (profile_splash_style_.empty() ? "" : " profile=" + profile_splash_style_) + "\n";
            for (const j::Value& f : manifest.find("files")->as_array()) image += f.find("path")->as_string() + "\n";
            result.app = p::join(in_.out, "testbox.img");
            if (!p::write_text(result.app, image)) { error = "cannot write " + result.app; return false; }
            result.report.emplace_back("image", j::Value(result.app));
            result.report_lines.push_back("  image " + result.app);
            stage = "image";
            return true;
        }

    private:
        std::string label_, profile_splash_style_;
    };
};

std::string make_project(const std::string& root) {
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Exported", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/data")) && p::write_text(p::join(root, "assets/data/table.txt"), "row\n"));
    return root;
}

}  // namespace

// A build names the targets that draw a lamp with a cookie or an IES profile plain (manual 15, "Light cookies")
JAGE_TEST(exporter, a_platform_names_where_its_games_draw_shaped_lamps_plain) {
    const auto targets = [](const char* platform, std::string_view settings) {
        j::Value v;
        j::ParseError error;
        JAGE_CHECK(j::parse(settings, v, error));
        const b::Exporter* e = b::find_exporter(platform);
        JAGE_CHECK(e != nullptr);
        return e != nullptr ? b::plain_lamp_targets(*e, v) : std::string();
    };
    JAGE_CHECK(targets("web", "{}") == "WebGPU, WebGL");
    JAGE_CHECK(targets("android", R"({"player": {"android_graphics_classes": ["vulkan-heap", "gles"]}})") == "OpenGL ES");
    JAGE_CHECK(targets("android", R"({"player": {"android_graphics_classes": ["vulkan-heap"]}})").empty());
    JAGE_CHECK(targets("macos", "{}").empty());
}

JAGE_TEST(exporter, web_checks_the_page_runtime_and_counts_the_linked_game_only) {
    const auto* web = b::find_exporter("web");
    JAGE_CHECK(web != nullptr);
    if (!web) return;
    JAGE_CHECK(!web->server() && web->family() == "web");
    JAGE_CHECK(web->csharp_refused("macos") == "C# games cannot be exported to the web");
    const auto census = web->census("linux");
    JAGE_CHECK(census.retarget && census.target == "wgsl" && census.gles_fallback);
    const jage::test::TempDir dir("web-runtime");
    b::BuildOptions options;
    b::ExportInput input;
    j::Value runtime(j::Object{{"family", j::Value("web")}, {"graphics", j::Value("webgpu")}, {"shaders", j::Value("precompiled")}});
    input.options = &options;
    input.runtime = dir.path();
    input.runtime_json = &runtime;
    auto job = web->start(input);
    std::string error;
    JAGE_CHECK(!job->check_runtime(error) && has(error, "web_game"));
    runtime.set("web_game", j::Value(""));
    for (const char* path : {"index.html", "jage-embed.mjs", "jage-player.js", "jage-player.wasm", "hosting.txt"}) {
        JAGE_CHECK(!job->check_runtime(error) && has(error, path));
        JAGE_CHECK(p::write_text(p::join(input.runtime, path), "test"));
    }
    std::size_t count = 2;
    JAGE_CHECK(job->check_runtime(error) && job->check_modules({}, count, error) && count == 0);
    runtime.set("web_game", j::Value("Game"));
    JAGE_CHECK(job->check_runtime(error) && job->check_modules({}, count, error) && count == 1);
    JAGE_CHECK(!job->check_module("Game.so", error) && has(error, "--census-module"));
    options.coreclr = true;
    JAGE_CHECK(!job->check_options(error) && has(error, "--coreclr"));
}

JAGE_TEST(exporter, an_exporter_registered_from_outside_builds_its_layout_and_package_through_the_interface) {
    static const Testbox testbox;
    JAGE_CHECK(b::register_exporter(testbox));
    JAGE_CHECK(!b::register_exporter(testbox));
    // the registry: the in-tree platforms first in their order, then the registered one; the help and the error name it with its option
    std::vector<std::string> names;
    for (const b::Exporter* e : b::exporters()) names.emplace_back(e->name());
    JAGE_CHECK((names == std::vector<std::string>{"macos", "windows", "linux", "android", "ios", "web", "testbox"}));
    JAGE_CHECK(b::exporter_names() == "macos, windows, linux, android, ios, web or testbox");
    JAGE_CHECK(has(b::exporter_usage(), "testbox (Testbox) [--label <text>]") && has(b::exporter_usage(), "android (Android) [--sdk <dir>]"));
    const jage::core::Command* cmd = jage::core::find_command("build");
    JAGE_CHECK(cmd != nullptr && has(jage::core::usage_text(*cmd), "testbox (Testbox) [--label <text>]"));

    const jage::test::TempDir dir_tmp_1("exporter-testbox", false);
    const std::string& dir = dir_tmp_1.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = p::join(dir, "runtime"), out = p::join(dir, "out");
    JAGE_CHECK(p::create_directories(runtime));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"testbox\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "jage-player"), "stand-in player"));
    // a platform that is not this host's takes its notices from the runtime's catalogue
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime-notices.json"), R"({"version": 1, "platform": "testbox", "entries": [{"name": "Testbox SDK", "feature": "", "text": "testbox licence\n"}]})"));
    b::BuildOptions o;
    o.project = project;
    o.platform = "testbox";
    o.out = out;
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    // its own option is its job's to check, another platform's option is refused naming the platform it belongs to
    JAGE_CHECK(!listed_build(o, r, error) && error == "a testbox build needs --label");
    o.exporter_options = {{"label", "first"}, {"sdk", "/nowhere"}};
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "build an Android client: add --platform android"));
    o.exporter_options = {{"label", "first"}};
    o.server = true;
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "a server build is for macos, windows or linux; a Testbox build is a client"));
    o.server = false;
    const bool built = listed_build(o, r, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built);
    // the layout where the exporter put it, the player under its own path, the package from the written layout, the report and the stage
    JAGE_CHECK(r.layout == p::join(out, "image/data") && p::exists(p::join(out, "image/data/manifest.json")) && p::exists(p::join(out, "image/data/boot/player.bin")));
    JAGE_CHECK(r.executable == p::join(r.layout, "boot/player.bin") && !r.player_draws && r.shaders == 0);
    std::string image;
    JAGE_CHECK(p::read_text(p::join(out, "testbox.img"), image) && image.starts_with("first\n") && has(image, "boot/player.bin\n") && has(image, "player.json\n"));
    std::string notices;
    JAGE_CHECK(p::read_text(p::join(r.layout, "THIRD_PARTY_NOTICES.txt"), notices) && has(notices, "testbox licence"));
    const auto reported = [&](const char* key) { return std::count_if(r.report.begin(), r.report.end(), [&](const auto& row) { return row.first == key; }) == 1; };
    JAGE_CHECK(r.report.size() == 3 && reported("image") && reported("blocks") && reported("start_reads"));
    JAGE_CHECK(r.report_lines.size() == 2 + r.blocks.by_set.size());
    if (r.report_lines.size() == 2 + r.blocks.by_set.size()) {
        JAGE_CHECK(r.report_lines.front() == "  " + r.blocks.text());
        std::size_t line = 1;
        for (const auto& [name, set] : r.blocks.by_set) {
            JAGE_CHECK(r.report_lines[line].starts_with("  " + name + " " + std::to_string(set.count) + " head blocks, " + std::to_string(set.bytes) + " bytes, "));
            ++line;
        }
        JAGE_CHECK(r.report_lines.back() == "  image " + p::join(out, "testbox.img"));
    }
    JAGE_CHECK(std::any_of(r.stages.begin(), r.stages.end(), [](const b::BuildStage& s) { return s.name == "image"; }));
    b::VerifyReport v;
    JAGE_CHECK(b::verify_build(r.layout, b::trusted_manifest_key(), v, error) && v.mismatches.empty());
    // an incremental build into the same folder keeps the layout and the package, a second option value changes only the package
    o.exporter_options = {{"label", "second"}};
    JAGE_CHECK(listed_build(o, r, error) && r.files_written == 0 && p::read_text(p::join(out, "testbox.img"), image) && image.starts_with("second\n"));
    // --profile passes the matching profile settings into ExportInput::profile_settings before ExportJob::open
    {
        jage::scene::Project pr;
        JAGE_CHECK(pr.open(project, error));
        j::Value prof_settings;
        j::ParseError perr;
        JAGE_CHECK(j::parse(R"({"splash": {"style": "DarkOnLight"}})", prof_settings, perr));
        pr.profiles().push_back(jage::scene::Profile{"mobile", std::move(prof_settings)});
        JAGE_CHECK(pr.save(error));
        o.profile = "mobile";
        JAGE_CHECK(listed_build(o, r, error) && p::read_text(p::join(out, "testbox.img"), image) && image.starts_with("second profile=DarkOnLight\n"));
        o.profile = "desktop";
    }
    JAGE_CHECK(p::write_text(p::join(runtime, "libxess.dll"), "optional runtime"));
    auto ships_xess = [&](const char* json, bool expected) {
        jage::scene::Project pr;
        JAGE_CHECK(pr.open(project, error));
        j::Value settings;
        j::ParseError perr;
        JAGE_CHECK(j::parse(json, settings, perr));
        pr.settings() = std::move(settings);
        JAGE_CHECK(pr.save(error));
        JAGE_CHECK(listed_build(o, r, error) && p::read_text(p::join(out, "testbox.img"), image));
        JAGE_CHECK(has(image, "libxess.dll\n") == expected && p::exists(p::join(r.layout, "libxess.dll")) == expected);
    };
    ships_xess("{}", false);
    ships_xess(R"({"quality":{"tiers":{"high":{"upscaler":"xess"}}}})", true);
    ships_xess(R"({"renderer":{"upscaler":"fsr"}})", false);
    ships_xess(R"({"renderer":{"upscaler":"xess"}})", true);
    b::unregister_exporter("testbox");
    JAGE_CHECK(b::find_exporter("testbox") == nullptr);
    JAGE_CHECK(!listed_build(o, r, error) && error == "--platform is macos, windows, linux, android, ios or web");
    (void)p::remove_directory(dir);
}

JAGE_TEST(exporter, a_runtime_whose_shader_library_differs_from_the_hosts_is_refused) {
    static const Testbox testbox;
    JAGE_CHECK(b::register_exporter(testbox));
    const jage::test::TempDir dir_tmp("exporter-stale-library", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = p::join(dir, "runtime");
    JAGE_CHECK(p::create_directories(p::join(runtime, "shaders/rhi")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"testbox\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "jage-player"), "stand-in player"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime-notices.json"), R"({"version": 1, "platform": "testbox", "entries": [{"name": "Testbox SDK", "feature": "", "text": "testbox licence\n"}]})"));
    // this engine's library and the runtime's copy of one of its files from an older build of the engine
    const std::string library = p::join(dir, "library");
    JAGE_CHECK(p::create_directories(p::join(library, "rhi")) && p::write_text(p::join(library, "rhi/bindless.slang"), "// bindless.slang\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "shaders/rhi/bindless.slang"), "// an older bindless.slang\n"));
    std::string saved;
    const bool had = p::get_env("JAGE_SHADER_LIBRARY", saved);
    JAGE_CHECK(p::set_env("JAGE_SHADER_LIBRARY", library));
    b::BuildOptions o;
    o.project = project;
    o.platform = "testbox";
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    o.exporter_options = {{"label", "first"}};
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "carries shaders/rhi/bindless.slang unlike this engine's shader library") && has(error, "rebuild that preset's jage_player_runtime"));
    JAGE_CHECK(p::write_text(p::join(runtime, "shaders/rhi/bindless.slang"), "// bindless.slang\n"));
    // the runtime's copy of a shader dependency from an older build is refused the same way
    const std::string core = "fidelityfx/api/internal/gpu/ffx_core.h", dependencies = p::join(dir, "dependencies");
    JAGE_CHECK(p::create_directories(p::join(dependencies, "fidelityfx/api/internal/gpu")) && p::create_directories(p::join(runtime, "shader-dependencies/fidelityfx/api/internal/gpu")));
    JAGE_CHECK(p::write_text(p::join(dependencies, core), "// ffx_core.h\n") && p::write_text(p::join(runtime, "shader-dependencies/" + core), "// an older ffx_core.h\n"));
    std::string saved_dependencies;
    const bool had_dependencies = p::get_env("JAGE_SHADER_DEPENDENCIES", saved_dependencies);
    JAGE_CHECK(p::set_env("JAGE_SHADER_DEPENDENCIES", dependencies));
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "carries shader-dependencies/" + core + " unlike this engine's shader dependencies") && has(error, "rebuild that preset's jage_player_runtime"));
    JAGE_CHECK(p::write_text(p::join(runtime, "shader-dependencies/" + core), "// ffx_core.h\n"));
    const bool built = listed_build(o, r, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built);
    JAGE_CHECK(had_dependencies ? p::set_env("JAGE_SHADER_DEPENDENCIES", saved_dependencies) : p::unset_env("JAGE_SHADER_DEPENDENCIES"));
    JAGE_CHECK(had ? p::set_env("JAGE_SHADER_LIBRARY", saved) : p::unset_env("JAGE_SHADER_LIBRARY"));
    b::unregister_exporter("testbox");
}

JAGE_TEST(exporter, a_runtime_built_from_another_engine_commit_or_version_is_refused) {
    static const Testbox testbox;
    JAGE_CHECK(b::register_exporter(testbox));
    const jage::test::TempDir dir_tmp("exporter-stale-runtime", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = p::join(dir, "runtime"), out = p::join(dir, "out");
    JAGE_CHECK(p::create_directories(runtime));
    JAGE_CHECK(p::write_text(p::join(runtime, "jage-player"), "stand-in player"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime-notices.json"), R"({"version": 1, "platform": "testbox", "entries": [{"name": "Testbox SDK", "feature": "", "text": "testbox licence\n"}]})"));
    const std::string host = b::engine_version_name() + "+" + b::engine_commit_name();
    const auto stamp = [&](const std::string& version, const std::string& commit) {
        JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"testbox\", \"version\": \"" + version + "\", \"commit\": \"" + commit +
                                                                       "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    };
    b::BuildOptions o;
    o.project = project;
    o.platform = "testbox";
    o.out = out;
    o.runtime = runtime;
    o.exporter_options = {{"label", "first"}};
    b::BuildResult r;
    std::string error;
    stamp(b::engine_version_name(), "4aa36f818d9e");
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "was built from engine " + b::engine_version_name() + "+4aa36f818d9e") && has(error, "this jage is " + host) &&
               has(error, "jage export install testbox") && !p::exists(out));
    stamp("0.0.1-other", b::engine_commit_name());
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "was built from engine 0.0.1-other+" + b::engine_commit_name()) && !p::exists(out));
    stamp(b::engine_version_name(), b::engine_commit_name());
    const bool built = listed_build(o, r, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built);
    b::unregister_exporter("testbox");
}

// a person with an unpacked engine has no build tree: no step names one
JAGE_TEST(runtimes, a_player_that_does_not_fit_names_a_step_its_engine_can_take) {
    const jage::test::TempDir root_tmp("runtimes-remedy", false);
    const std::string& root = root_tmp.path();
    const std::string dirs[] = {p::join(root, "player/runtime"), p::join(root, "player/runtimes/beta"), p::join(root, "elsewhere")};
    for (const std::string& dir : dirs) {
        const std::string text = b::detail::runtime_rebuild_hint(dir, root, "beta");
        for (const char* word : {"cmake", "JAGE_", "jage_", "build tree", "commit"}) JAGE_CHECK(!has(text, word));
        JAGE_CHECK(has(text, dir == dirs[2] ? "jage export install beta" : "install JAGE again into a new folder"));
    }
    JAGE_CHECK(b::detail::runtime_remedy(root, "beta", "a tree's step") == "install the platform again with jage export install beta");
    JAGE_CHECK(p::create_directories(root) && p::write_text(p::join(root, "CMakeCache.txt"), ""));
    for (const std::string& dir : dirs) JAGE_CHECK(has(b::detail::runtime_rebuild_hint(dir, root, "beta"), "--target jage_player_runtime"));
    JAGE_CHECK(b::detail::runtime_remedy(root, "beta", "a tree's step") == "a tree's step");
}

JAGE_TEST(runtimes, the_runtime_of_a_platform_is_found_among_several_by_its_runtime_json) {
    const jage::test::TempDir root_tmp_2("runtimes-engine", false);
    const std::string& root = root_tmp_2.path();
    const auto runtime = [&](const std::string& rel, const std::string& platform) {
        JAGE_CHECK(p::create_directories(p::join(root, rel)) && p::write_text(p::join(p::join(root, rel), "runtime.json"), "{\"platform\": \"" + platform + "\"}\n"));
    };
    runtime("player/runtime", "alpha");
    runtime("player/runtimes/beta", "beta");
    // the folder's name is free
    runtime("player/runtimes/delta-package-2", "delta");
    std::string found, error;
    JAGE_CHECK(b::find_runtime(root, "alpha", found, error) && found == p::join(root, "player/runtime"));
    JAGE_CHECK(b::find_runtime(root, "beta", found, error) && found == p::join(root, "player/runtimes/beta"));
    JAGE_CHECK(b::find_runtime(root, "delta", found, error) && found == p::join(root, "player/runtimes/delta-package-2"));
    // none for the platform: the error lists what is there, and a build tree also how to make one
    JAGE_CHECK(!b::find_runtime(root, "gamma", found, error) && has(error, "no player runtime for gamma") && !has(error, "JAGE_PLAYER_RUNTIMES"));
    JAGE_CHECK(p::write_text(p::join(root, "CMakeCache.txt"), ""));
    JAGE_CHECK(!b::find_runtime(root, "gamma", found, error));
    JAGE_CHECK(has(error, "no player runtime for gamma") && has(error, "found alpha (player/runtime), beta (player/runtimes/beta), delta (player/runtimes/delta-package-2)") && has(error, "JAGE_PLAYER_RUNTIMES") && has(error, "--runtime"));
    // two for one platform: refused naming both, --runtime decides
    runtime("player/runtimes/beta-old", "beta");
    JAGE_CHECK(!b::find_runtime(root, "beta", found, error) && has(error, "several player runtimes for beta") && has(error, "player/runtimes/beta player/runtimes/beta-old"));
    // one platform's variants side by side, each found by runtime.json's variant; a variant none has is refused naming the others
    const auto variant = [&](const std::string& rel, const std::string& kind) {
        JAGE_CHECK(p::create_directories(p::join(root, rel)) && p::write_text(p::join(p::join(root, rel), "runtime.json"), "{\"platform\": \"ios\", \"variant\": \"" + kind + "\"}\n"));
    };
    variant("player/runtimes/ios-iphoneos", "iphoneos");
    variant("player/runtimes/ios-iphonesimulator", "iphonesimulator");
    JAGE_CHECK(b::find_runtime(root, "ios", "iphoneos", found, error) && found == p::join(root, "player/runtimes/ios-iphoneos"));
    JAGE_CHECK(b::find_runtime(root, "ios", "iphonesimulator", found, error) && found == p::join(root, "player/runtimes/ios-iphonesimulator"));
    JAGE_CHECK(!b::find_runtime(root, "ios", "maccatalyst", found, error) && has(error, "no player runtime for ios maccatalyst") && has(error, "ios iphoneos (player/runtimes/ios-iphoneos)"));
    JAGE_CHECK(!b::find_runtime(root, "ios", found, error) && has(error, "no player runtime for ios in"));
    const auto android_rt = [&](const std::string& rel, const std::string& abi) {
        JAGE_CHECK(p::create_directories(p::join(root, rel)) && p::write_text(p::join(p::join(root, rel), "runtime.json"), "{\"platform\": \"android\", \"abi\": \"" + abi + "\"}\n"));
    };
    android_rt("player/runtimes/android-arm64-v8a", "arm64-v8a");
    android_rt("player/runtimes/android-armeabi-v7a", "armeabi-v7a");
    JAGE_CHECK(b::find_runtime(root, "android", {}, "arm64-v8a", found, error) && found == p::join(root, "player/runtimes/android-arm64-v8a"));
    JAGE_CHECK(b::find_runtime(root, "android", {}, "armeabi-v7a", found, error) && found == p::join(root, "player/runtimes/android-armeabi-v7a"));
    JAGE_CHECK(!b::find_runtime(root, "android", {}, "x86_64", found, error) && has(error, "no player runtime for android x86_64"));
    (void)p::remove_directory(root);
    JAGE_CHECK(!b::find_runtime(root, "alpha", found, error) && has(error, "(none at all)"));
}

JAGE_TEST(hosts, every_target_says_on_which_hosts_its_shaders_and_its_csharp_compile_and_names_the_host_that_can) {
    const auto exporter = [](std::string_view name) { return b::find_exporter(name); };
    for (const char* host : {"macos", "windows", "linux"}) {
        // on its own system every target plays its census and links its C#
        JAGE_CHECK(!exporter(host)->census(host).retarget && exporter(host)->census(host).refused.empty() && exporter(host)->csharp_refused(host).empty());
        // Android: SPIR-V within vulkan-core and the NDK's link on every host
        JAGE_CHECK(exporter("android")->census(host).retarget && exporter("android")->census(host).target == "spirv" && exporter("android")->csharp_refused(host).empty());
    }
    // Linux's SPIR-V compiles anywhere, and its C# links on Linux and macOS against the C library its runtime carries
    const b::CensusTraits linux_on_mac = exporter("linux")->census("macos");
    JAGE_CHECK(linux_on_mac.retarget && linux_on_mac.target == "spirv" && linux_on_mac.limits.empty() && linux_on_mac.refused.empty());
    JAGE_CHECK(exporter("linux")->csharp_refused("macos").empty() && has(exporter("linux")->csharp_refused("windows"), "build it on Linux"));
    // Windows' DXIL compiles anywhere with DXC, its C# links with Microsoft's linker only; macOS needs Apple's metal toolchain and linker: each names the host that can
    for (const char* host : {"macos", "linux"}) {
        const b::CensusTraits windows = exporter("windows")->census(host);
        JAGE_CHECK(windows.retarget && windows.target == "dxil" && windows.limits.empty() && windows.refused.empty());
        JAGE_CHECK(has(exporter("windows")->csharp_refused(host), "build it on Windows"));
    }
    // where a desktop client's C# does not compile, the refusal names the test build that ships it as IL; a phone's client has no such way
    for (const char* target : {"macos", "windows", "linux"})
        for (const char* host : {"macos", "windows", "linux"}) {
            const std::string why = b::native_client_refused(*exporter(target), host);
            JAGE_CHECK(b::ships_il_client(*exporter(target)) && (std::string_view(target) == host || (std::string_view(target) == "linux" && std::string_view(host) == "macos") ? why.empty() : has(why, "build it on") && has(why, "--development --coreclr")));
        }
    JAGE_CHECK(!b::ships_il_client(*exporter("ios")) && !b::ships_il_client(*exporter("android")) && !has(b::native_client_refused(*exporter("ios"), "linux"), "--coreclr"));
    // iOS: on a Mac the census plays on its Metal device and compiles for the iOS SDKs, and its C# compiles with NativeAOT; elsewhere both are refused naming Xcode
    const b::CensusTraits ios_on_mac = exporter("ios")->census("macos");
    JAGE_CHECK(ios_on_mac.retarget && ios_on_mac.target == "metal" && ios_on_mac.limits.empty() && ios_on_mac.refused.empty());
    JAGE_CHECK(exporter("ios")->csharp_refused("macos").empty() && exporter("ios")->csharp_from_engine());
    for (const char* host : {"windows", "linux"}) {
        JAGE_CHECK(!exporter("ios")->census(host).retarget && has(exporter("ios")->census(host).refused, "build it on a Mac with Xcode"));
        JAGE_CHECK(has(exporter("ios")->csharp_refused(host), "build it on a Mac with Xcode"));
        JAGE_CHECK(has(exporter("macos")->census(host).refused, "metal toolchain") && has(exporter("macos")->census(host).refused, "build it on a Mac"));
        JAGE_CHECK(has(exporter("macos")->csharp_refused(host), "build it on a Mac"));
    }
}

// A release client of another system is refused before anything is written, whatever names its C#.
JAGE_TEST(hosts, a_release_client_with_csharp_for_another_system_is_refused_before_the_build_writes) {
    const jage::test::TempDir dir_tmp("hosts-release", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = p::join(dir, "runtime");
    const std::string target = std::string_view(b::host_platform()) == "windows" ? "macos" : "windows";
    JAGE_CHECK(p::create_directories(runtime) && p::create_directories(p::join(project, "source")));
    JAGE_CHECK(p::write_text(p::join(project, "source/Game.cs"), "class Game {}\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + target + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, target == "windows" ? "jage-player.exe" : "jage-player"), "player\n"));
    b::BuildOptions o;
    o.project = project;
    o.platform = target;
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "client's C# does not compile on " + std::string(b::host_platform())) && has(error, "--development --coreclr") && !p::exists(o.out));
}

// Off Linux a release client's C# links against the runtime's C library with the engine's linker; what is missing is said before the build writes.
JAGE_TEST(hosts, a_linux_client_links_with_the_engines_linker_where_the_host_has_none) {
    const jage::test::TempDir dir_tmp("hosts-lld", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = p::join(dir, "runtime"), linker = p::join(dir, "lld");
    const b::Exporter* linux = b::find_exporter("linux");
    const bool own = std::string_view(b::host_platform()) == "linux";
    std::string before, error;
    const bool set = p::get_env("JAGE_LLD_DIR", before);
    JAGE_CHECK(p::create_directories(linker) && p::create_directories(p::join(runtime, "sysroot")) && p::set_env("JAGE_LLD_DIR", linker));
    JAGE_CHECK(own ? linux->csharp_lacks(runtime).empty() : has(linux->csharp_lacks(runtime), "carries no C library"));
    JAGE_CHECK(p::write_text(p::join(runtime, "sysroot/version.txt"), "glibc 2.31\n"));
    JAGE_CHECK(own ? linux->csharp_lacks(runtime).empty() : has(linux->csharp_lacks(runtime), "no linker for Linux"));
    JAGE_CHECK(p::write_text(p::join(linker, "lld"), "stand-in") && linux->csharp_lacks(runtime).empty());
    b::NativeGame game;
    game.runtime = runtime;
    b::NativeTarget target;
    JAGE_CHECK(linux->native_target(game, jage::core::json::Value(jage::core::json::Object{}), target, error) && has(target.key, "sysroot glibc 2.31"));
    // the machine's own compiler on Linux, the engine's linker with NativeAOT's link step replaced elsewhere
    JAGE_CHECK(own == target.targets.empty() && own == target.tools.empty() && own != has(target.key, "lld ") && (own || has(target.targets, "<Target Name=\"LinkNative\"")));
    JAGE_CHECK(set ? p::set_env("JAGE_LLD_DIR", before) : p::unset_env("JAGE_LLD_DIR"));
}

// A Linux client's system needs come from its ELF files: this test's own image names the C library and the newest version it asks for; a cut or foreign file is none.
JAGE_TEST(hosts, an_elf_image_tells_the_c_library_it_needs) {
    b::detail::ElfNeeds needs;
    const std::vector<std::uint8_t> text = {'n', 'o', ' ', 'e', 'l', 'f'};
    JAGE_CHECK(!b::detail::read_elf_needs(text, needs) && b::detail::glibc_text(b::detail::kSteamRuntimeGlibc) == "2.31");
#if defined(__linux__) && !defined(__ANDROID__)
    std::vector<std::uint8_t> self;
    JAGE_CHECK(p::read_file(p::executable_path(), self) && b::detail::read_elf_needs(self, needs));
    std::printf("    glibc %s, %zu libraries\n", b::detail::glibc_text(needs.glibc).c_str(), needs.libraries.size());
    JAGE_CHECK(needs.glibc >= 2017 && needs.glibc < 2100 && std::find(needs.libraries.begin(), needs.libraries.end(), "libc.so.6") != needs.libraries.end());
    for (std::size_t size = 64; size < self.size(); size = size * 2 + 7) (void)b::detail::read_elf_needs(std::span<const std::uint8_t>(self.data(), size), needs);
#endif
}

// The developer's choice for Windows 10, by the project's setting or by the option for one build, and an engine update that keeps what the build chose.
JAGE_TEST(hosts, a_windows_game_carries_the_direct3d_runtime_only_where_it_also_runs_on_windows_10) {
    const jage::test::TempDir dir_tmp("hosts-windows-10", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project"));
    const auto make_runtime = [&](const std::string& root, const exporting_pe::Bytes& player) {
        JAGE_CHECK(p::create_directories(p::join(root, "D3D12")) && p::write_text(p::join(root, b::detail::kDirect3DRuntime), "stand-in runtime of " + root));
        JAGE_CHECK(p::write_text(p::join(root, "runtime.json"), "{\"platform\": \"windows\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
        JAGE_CHECK(p::write_text(p::join(root, "runtime-notices.json"), R"({"version": 1, "platform": "windows", "entries": [{"name": "Fixture", "feature": "", "text": "fixture licence\n"}, {"name": "DirectX 12", "feature": "", "file": "D3D12/D3D12Core.dll", "text": "the licence of D3D12Core.dll\n"}]})"));
        JAGE_CHECK(p::write_file(p::join(root, "jage-player.exe"), player));
        return root;
    };
    const exporting_pe::Bytes player = exporting_pe::program({{"D3D12SDKPath", 0}, {"D3D12SDKVersion", 1}, {"NvOptimusEnablement", 2}});
    const std::string runtime = make_runtime(p::join(dir, "runtime"), player);
    exporting_pe::Bytes next = player;
    next.back() = 1;
    const std::string newer = make_runtime(p::join(dir, "newer"), next);
    const std::string program = b::app_program_file("Exported", "windows");
    const auto carries = [&](const std::string& out, bool expected) {
        exporting_pe::Bytes built;
        std::string notices, manifest;
        JAGE_CHECK(p::read_file(p::join(out, program), built) && p::read_text(p::join(out, "THIRD_PARTY_NOTICES.txt"), notices) && p::read_text(p::join(out, "manifest.json"), manifest));
        const auto names = exporting_pe::exported(built);
        return p::exists(p::join(out, b::detail::kDirect3DRuntime)) == expected && p::exists(p::join(out, "D3D12")) == expected && has(manifest, "D3D12Core.dll") == expected && has(notices, "D3D12Core.dll") == expected &&
               names.contains("D3D12SDKPath") == expected && names.contains("D3D12SDKVersion") == expected && names.contains("NvOptimusEnablement");
    };
    b::BuildOptions o;
    o.project = project;
    o.platform = "windows";
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    std::string error;
    const auto builds = [&](bool setting, const char* option, bool expected) {
        jage::scene::Project pr;
        JAGE_CHECK(pr.open(project, error) && b::set_app_setting(pr.settings(), "windows_10", setting ? j::Value(true) : j::Value(), error) && pr.save(error));
        o.exporter_options.clear();
        if (option != nullptr) o.exporter_options.emplace_back("windows-10", option);
        b::BuildResult r;
        const bool built = listed_build(o, r, error);
        if (!built) std::printf("    %s\n", error.c_str());
        const auto said = std::ranges::count_if(r.notes, [](const std::string& n) { return has(n, "D3D12Core.dll by Microsoft") && has(n, "Give a Windows game to others"); });
        JAGE_CHECK(built && carries(o.out, expected) && said == (expected ? 1 : 0) && std::ranges::none_of(r.warnings, [](const std::string& w) { return has(w, "D3D12"); }));
    };
    builds(false, nullptr, false);
    builds(true, nullptr, true);
    builds(true, "off", false);
    builds(false, "on", true);
    // an update of the engine leaves the choice of the build as it is
    b::RuntimeUpdateReport report;
    const std::string updated = p::join(dir, "updated");
    JAGE_CHECK(b::update_build_runtime(o.out, newer, updated, b::SigningKey::development(), report, error) && carries(updated, true));
    builds(false, nullptr, false);
    const std::string updated_without = p::join(dir, "updated-without");
    JAGE_CHECK(b::update_build_runtime(o.out, newer, updated_without, b::SigningKey::development(), report, error) && carries(updated_without, false));
    // neither a third answer nor a server, which draws nothing
    b::BuildResult r;
    o.exporter_options = {{"windows-10", "maybe"}};
    JAGE_CHECK(!listed_build(o, r, error) && error == "--windows-10 takes on or off");
    o.exporter_options = {{"windows-10", "on"}};
    o.server = true;
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "a server build draws nothing"));
    // a player whose table does not read ends the build
    exporting_pe::Bytes broken = player;
    exporting_pe::put<std::uint32_t>(broken, exporting_pe::kRaw + 32, 0x7FFFFFF0u);
    o.exporter_options.clear();
    o.server = false;
    o.runtime = make_runtime(p::join(dir, "broken"), broken);
    JAGE_CHECK(!listed_build(o, r, error) && has(error, "jage-player.exe: its table of exported names does not read"));
}

// A Windows game has the game's name, its icon and its version, written on every host; a folder built before keeps no second program.
JAGE_TEST(hosts, a_windows_game_has_the_games_name_its_icon_and_its_version) {
    const jage::test::TempDir dir_tmp("hosts-windows-identity", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project"));
    const auto make_runtime = [&](const std::string& root, std::string_view engine) {
        JAGE_CHECK(p::create_directories(root) && p::write_text(p::join(root, "runtime.json"), "{\"platform\": \"windows\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
        JAGE_CHECK(p::write_text(p::join(root, "runtime-notices.json"), R"({"version": 1, "platform": "windows", "entries": [{"name": "Fixture", "feature": "", "text": "fixture licence\n"}]})"));
        JAGE_CHECK(p::write_file(p::join(root, "jage-player.exe"), exporting_pe::engine_program(engine)));
        return root;
    };
    b::BuildOptions o;
    o.project = project;
    o.platform = "windows";
    o.out = p::join(dir, "out");
    o.runtime = make_runtime(p::join(dir, "runtime"), "0.2.1+abc");
    b::BuildResult r;
    std::string error;
    const auto built = [&](std::string_view file) {
        exporting_pe::Bytes program;
        std::string manifest;
        const bool ok = listed_build(o, r, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok && r.executable == p::join(o.out, file) && p::read_file(r.executable, program) && p::read_text(p::join(o.out, "manifest.json"), manifest) && has(manifest, "\"" + std::string(file) + "\"") && exporting_pe::fault(program).empty());
        return program;
    };
    // nothing set: the project's name, version 1.0 and the engine's icon
    exporting_pe::Shown shown = exporting_pe::shown(built("Exported.exe"));
    JAGE_CHECK(shown.texts["ProductName"] == "Exported" && shown.texts["CompanyName"].empty() && shown.texts["ProductVersion"] == "1.0" && !shown.texts.contains("LegalCopyright") && shown.texts["Comments"] == "JAGE Engine 0.2.1+abc");
    JAGE_CHECK(shown.icons.size() == std::size(b::detail::kProgramIconSizes));
    for (const p::AppIconImage& image : p::app_icon_images()) if (image.size <= 256) JAGE_CHECK(std::ranges::equal(shown.icons[image.size], image.png));
    // the folder of an engine that named every program jage-player.exe: the next build leaves no second program
    std::string manifest;
    JAGE_CHECK(p::read_text(p::join(o.out, "manifest.json"), manifest));
    manifest.replace(manifest.find("Exported.exe"), 12, "jage-player.exe");
    const std::string signature = b::SigningKey::development().sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(manifest.data()), manifest.size())) + "\n";
    JAGE_CHECK(p::rename(p::join(o.out, "Exported.exe"), p::join(o.out, "jage-player.exe")) && p::write_text(p::join(o.out, "manifest.json"), manifest) && p::write_text(p::join(o.out, "manifest.sig"), signature));
    // everything set: the project's icon in every size, and the name without what Windows refuses in a file
    jage::assets::Image icon;
    icon.width = icon.height = 1024;
    icon.pixels.resize(1024 * 1024 * 4, 200);
    jage::scene::Project pr;
    JAGE_CHECK(p::write_file(p::join(project, "icon.png"), jage::assets::encode_png(icon)) && pr.open(project, error));
    const std::pair<const char*, const char*> fields[] = {{"product_name", "F\xC3\xA4hre: Nord/S\xC3\xBC" "d?"}, {"company_name", "Mole & Co"}, {"version", "2.5.1"}, {"copyright", "\xC2\xA9 2027 Mole & Co"}, {"icon", "icon.png"}};
    for (const auto& [field, value] : fields) JAGE_CHECK(b::set_app_setting(pr.settings(), field, j::Value(value), error));
    JAGE_CHECK(pr.save(error));
    const std::string file = "F\xC3\xA4hre NordS\xC3\xBC" "d";
    const exporting_pe::Bytes program = built(file + ".exe");
    JAGE_CHECK(!p::exists(p::join(o.out, "jage-player.exe")) && !p::exists(p::join(o.out, "Exported.exe")) && r.removed.empty());
    shown = exporting_pe::shown(program);
    JAGE_CHECK(shown.texts["ProductName"] == "F\xC3\xA4hre: Nord/S\xC3\xBC" "d?" && shown.texts["FileDescription"] == shown.texts["ProductName"] && shown.texts["CompanyName"] == "Mole & Co" && shown.texts["ProductVersion"] == "2.5.1" &&
               shown.texts["LegalCopyright"] == "\xC2\xA9 2027 Mole & Co" && shown.texts["OriginalFilename"] == file + ".exe" && shown.numbers[0] == 2 && shown.numbers[1] == 5 && shown.numbers[2] == 1);
    b::AppSettings app;
    std::vector<jage::assets::IconPng> icons;
    JAGE_CHECK(b::read_app_settings(pr.settings(), "x", app, error) && b::app_icon_pngs(project, app, b::detail::kProgramIconSizes, icons, error) && shown.icons.size() == icons.size());
    for (const jage::assets::IconPng& i : icons) JAGE_CHECK(shown.icons[i.size] == i.png);
    // the same bytes in another folder; the screensaver's program shows the same
    const std::string out = std::exchange(o.out, p::join(dir, "again"));
    JAGE_CHECK(built(file + ".exe") == program);
    o.out = p::join(dir, "saver");
    o.exporter_options = {{"screensaver", "on"}};
    exporting_pe::Shown saver = exporting_pe::shown(built(file + ".scr"));
    JAGE_CHECK(saver.icons == shown.icons && saver.texts["ProductName"] == shown.texts["ProductName"] && saver.texts["OriginalFilename"] == file + ".scr");
    // an engine update gives the program a new engine and leaves it the game's name, icon and texts
    b::RuntimeUpdateReport report;
    exporting_pe::Bytes updated;
    JAGE_CHECK(b::update_build_runtime(out, make_runtime(p::join(dir, "newer"), "0.2.2+def"), p::join(dir, "updated"), b::SigningKey::development(), report, error) && p::read_file(p::join(dir, "updated/" + file + ".exe"), updated));
    exporting_pe::Shown after = exporting_pe::shown(updated);
    JAGE_CHECK(after.texts["Comments"] == "JAGE Engine 0.2.2+def" && after.icons == shown.icons && !p::exists(p::join(dir, "updated/jage-player.exe")));
    after.texts["Comments"] = shown.texts["Comments"];
    JAGE_CHECK(after.texts == shown.texts && exporting_pe::fault(updated).empty());
    // and the identity of its runtime is the one a new build with that engine has
    const auto runtime_of = [&](const std::string& folder) {
        std::string text;
        j::Value m;
        j::ParseError parse_error;
        JAGE_CHECK(p::read_text(p::join(folder, "manifest.json"), text) && j::parse(text, m, parse_error));
        return m.find("identity")->find("runtime")->as_string();
    };
    o.exporter_options.clear();
    const std::string runtime = std::exchange(o.runtime, p::join(dir, "newer"));
    o.out = p::join(dir, "fresh");
    JAGE_CHECK(built(file + ".exe") == updated && runtime_of(o.out) == runtime_of(p::join(dir, "updated")) && runtime_of(o.out) != runtime_of(out));
    o.runtime = runtime;
    // a player that is signed already stays as it is
    exporting_pe::Bytes sealed = exporting_pe::engine_program("0.2.1+abc");
    exporting_pe::put<std::uint32_t>(sealed, exporting_pe::kDirectory + 36, 8);
    JAGE_CHECK(p::write_file(p::join(o.runtime, "jage-player.exe"), sealed) && !listed_build(o, r, error) && has(error, "jage-player.exe: it is signed already"));
}

// A Linux game has the game's name, an entry for the applications menu that starts it from wherever the folder lies, and its icon in the sizes of a theme.
JAGE_TEST(hosts, a_linux_game_has_the_games_name_its_desktop_entry_and_its_icons) {
    const jage::test::TempDir dir_tmp("hosts-linux-identity", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = p::join(dir, "runtime");
    JAGE_CHECK(p::create_directories(runtime) && p::write_text(p::join(runtime, "jage-player"), "#!/bin/sh\nset -eu\nprintf '%s' \"$0\" > \"$(dirname \"$0\")/started\"\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"linux\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime-notices.json"), R"({"version": 1, "platform": "linux", "entries": [{"name": "Fixture", "feature": "", "text": "fixture licence\n"}]})"));
    jage::scene::Project pr;
    std::string error, entry;
    const auto named = [&](const char* name) { JAGE_CHECK(pr.open(project, error) && b::set_app_setting(pr.settings(), "product_name", j::Value(name), error) && b::set_app_setting(pr.settings(), "bundle_identifier", j::Value("com.example.tide"), error) && pr.save(error)); };
    named("Tide's $5 `Run` 100%");
    b::BuildOptions o;
    o.project = project;
    o.platform = "linux";
    o.out = p::join(dir, "the out");
    o.runtime = runtime;
    b::BuildResult r;
    const bool built = listed_build(o, r, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built && r.executable == p::join(o.out, "Tide's $5 `Run` 100%") && !p::exists(p::join(o.out, "jage-player")));
    JAGE_CHECK(p::read_text(p::join(o.out, "com.example.tide.desktop"), entry) && entry.starts_with("[Desktop Entry]\nType=Application\nVersion=1.5\nName=Tide's $5 `Run` 100%\nExec=sh -c ") &&
               entry.ends_with(" %k\nIcon=com.example.tide\nTerminal=false\nCategories=Game;\nStartupWMClass=Tide's $5 `Run` 100%\n"));
    for (const p::AppIconImage& image : p::app_icon_images()) {
        const std::string size = std::to_string(image.size);
        std::vector<std::uint8_t> png;
        JAGE_CHECK(p::read_file(p::join(o.out, "icons/hicolor/" + size + "x" + size + "/apps/com.example.tide.png"), png) == (image.size <= 512) && (image.size > 512 || std::ranges::equal(png, image.png)));
    }
#if !defined(_WIN32)
    // as a launcher reads it: the value's escapes, the field code for a link to the entry elsewhere, the doubled percent sign; its quotes are the shell's
    const std::string link = p::join(dir, "menu.desktop");
    const auto starts = [&](const std::string& program) {
        std::string line = entry.substr(entry.find("Exec=") + 5), command, started;
        line.resize(line.find('\n'));
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (line[i] == '\\' || (line[i] == '%' && line[i + 1] == '%')) ++i;
            else if (line[i] == '%') { command += "'" + link + "'"; ++i; continue; }
            command += line[i];
        }
        p::ProcessResult ran;
        const std::string_view args[] = {"-c", command};
        const bool ok = p::run_process(p::ProgramClass::ProjectCode, "/bin/sh", args, ran) && ran.exit_code == 0 && p::read_text(p::join(o.out, "started"), started) && started.ends_with("/the out/" + program);
        if (!ok) std::printf("    %s\n    %s\n", command.c_str(), ran.stderr_text.c_str());
        return ok;
    };
    JAGE_CHECK(p::is_executable(r.executable) && p::create_symlink(p::join(o.out, "com.example.tide.desktop"), link) && starts("Tide's $5 `Run` 100%"));
    // a name outside ASCII stands in Name alone, and the entry starts its program all the same
    const std::string umlaut = "F\xC3\xA4hre's $5 100%";
    named(umlaut.c_str());
    JAGE_CHECK(listed_build(o, r, error) && p::read_text(p::join(o.out, "com.example.tide.desktop"), entry) && has(entry, "\nName=" + umlaut + "\n") && has(entry, "\nStartupWMClass=F%C3%A4hre's $5 100%\n"));
    std::string rest = entry;
    rest.erase(rest.find(umlaut), umlaut.size());
    JAGE_CHECK(std::ranges::all_of(rest, [](char c) { return static_cast<unsigned char>(c) < 0x80; }) && starts(umlaut));
    named("Tide's $5 `Run` 100%");
#endif
    // a server has the name too and neither the entry nor the icons
    o.server = true;
    o.out = p::join(dir, "server");
    JAGE_CHECK(listed_build(o, r, error) && p::file_name(r.executable) == "Tide's $5 `Run` 100%" && !p::exists(p::join(o.out, "com.example.tide.desktop")) && !p::exists(p::join(o.out, "icons")));
    o.server = false;
    // a game named like a folder of every build, and one named like a folder of its own project
    named("Game");
    JAGE_CHECK(listed_build(o, r, error) && p::file_name(r.executable) == "Game.bin");
    JAGE_CHECK(p::create_directories(p::join(project, "river")) && p::write_text(p::join(project, "river/map.txt"), "map\n"));
    named("River");
    JAGE_CHECK(pr.open(project, error));
    pr.settings().set("build", j::Value(j::Object{{"loose", j::Value(j::Array{j::Value("river")})}}));
    JAGE_CHECK(pr.save(error) && !listed_build(o, r, error) && has(error, "the game's program is River, and the build holds river/map.txt under the same name"));
    // a file with the very name of the program, and one a file system may take for it
    named("Tide");
    for (const char* loose : {"Tide", "TIDE"}) {
        JAGE_CHECK(p::write_text(p::join(project, loose), "notes\n") && pr.open(project, error));
        pr.settings().set("build", j::Value(j::Object{{"loose", j::Value(j::Array{j::Value(loose)})}}));
        JAGE_CHECK(pr.save(error) && !listed_build(o, r, error) && has(error, std::string("the game's program is Tide, and the build holds ") + loose + " under the same name"));
        JAGE_CHECK(p::remove_file(p::join(project, loose)));
    }
}

// The C library's link files lie in the engine's runtime for the build's linker: no file of them reaches a built game, on any host.
JAGE_TEST(hosts, the_sysroot_of_a_linux_runtime_stays_out_of_the_game) {
    const jage::test::TempDir dir_tmp("hosts-sysroot", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = p::join(dir, "runtime");
    JAGE_CHECK(p::create_directories(p::join(runtime, "sysroot/lib/x86_64-linux-gnu")) && p::create_directories(p::join(runtime, "sysroot/licenses")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"linux\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(runtime, "jage-player"), "stand-in player"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime-notices.json"), R"({"version": 1, "platform": "linux", "entries": [{"name": "Fixture", "feature": "", "text": "fixture licence\n"}]})"));
    for (const char* f : {"sysroot/version.txt", "sysroot/NOTICE.txt", "sysroot/licenses/LGPL-2.1.txt", "sysroot/lib/x86_64-linux-gnu/libc.so.6"}) JAGE_CHECK(p::write_text(p::join(runtime, f), "glibc 2.31\n"));
    b::BuildOptions o;
    o.project = project;
    o.platform = "linux";
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    const bool built = listed_build(o, r, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built && p::exists(p::join(o.out, b::app_program_file("Exported", "linux"))) && !p::exists(p::join(o.out, "sysroot")));
    for (const b::BuildFile& f : r.files) JAGE_CHECK(!has(f.path, "sysroot") && !has(f.path, "libc.so"));
}
