#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "package_fixture.hpp"
#include "package_steps.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/release_key.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace {
namespace p = jage::platform;
namespace b = jage::build;
namespace a = jage::assets;
namespace j = jage::core::json;
using package_fixture::write;

bool parse(std::string_view text, j::Value& out) {
    j::ParseError error;
    return j::parse(text, out, error);
}
}

JAGE_TEST(package_steps, only_distinct_files_inside_the_layout_are_written) {
    a::GamePackage package;
    package.name = "kit";
    jage::scene::Project project;
    b::BuildOptions options;
    options.platform = "linux";
    for (const char* path : {"support/../player.json", "Player.json", "manifest.json", "MANIFEST.SIG", ".jage-build",
                             ".jage-build.lock", "../MacOS/x", "a//b", "player.json/file", "support/ok"}) {
        JAGE_CHECK(parse(R"([{"kind":"write","name":"data","class":"data","text":"ok"}])", package.build_steps));
        package.build_steps.as_array().front().set("to", j::Value(path));
        std::vector<b::LayoutFile> files{{"player.json", "meta", {}, {}, false}};
        std::vector<b::PackageBuildStep> report;
        std::string error;
        const bool ok = b::run_package_steps({&package, 1}, project, options, "Game", "game", files, report, error);
        JAGE_CHECK(ok == (std::string_view(path) == "support/ok"));
        JAGE_CHECK(ok || (!error.empty() && files.size() == 1));
    }
}

JAGE_TEST(package_steps, skipped_steps_name_their_unmatched_condition) {
    a::GamePackage package;
    package.name = "kit";
    JAGE_CHECK(parse(R"([{"kind":"write","name":"wrong","platforms":["linxu"]},{"kind":"write","name":"absent","setting":"missing"},{"kind":"write","name":"text","setting":"title"}])", package.build_steps));
    jage::scene::Project project;
    project.settings().set("title", j::Value("Example"));
    b::BuildOptions options;
    options.platform = "linux";
    std::vector<b::LayoutFile> files;
    std::vector<b::PackageBuildStep> report;
    std::vector<std::string> notes;
    std::string error;
    JAGE_CHECK(b::run_package_steps({&package, 1}, project, options, "Game", "game", files, report, error, {}, nullptr, &notes));
    JAGE_CHECK(report.empty() && files.empty() && notes.size() == 3);
    if (notes.size() != 3) return;
    JAGE_CHECK(notes[0].contains("kit/wrong") && notes[0].contains("linux"));
    JAGE_CHECK(notes[1].contains("kit/absent") && notes[1].contains("missing setting"));
    JAGE_CHECK(notes[2].contains("kit/text") && notes[2].contains("boolean"));
}

JAGE_TEST(package_steps, closure_order_and_pinned_run_outputs) {
#if !defined(_WIN32)
    jage::test::TempDir temp("package-steps", false);
    package_fixture::EnvVar home("JAGE_EXPORT_HOME", temp.path());
    const std::string project_path = p::join(temp.path(), "project"), package_path = p::join(temp.path(), "package");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project_path, "Game", error));
    std::string project_text;
    JAGE_CHECK(p::read_text(p::join(project_path, "project.json"), project_text));
    j::Value project_doc;
    JAGE_CHECK(parse(project_text, project_doc));
    project_doc.set("stores", j::Value(j::Object{{"epic", j::Value(j::Object{{"deployment", j::Value("epic-deployment")}, {"anticheat", j::Value(true)}})}}));
    JAGE_CHECK(write(p::join(project_path, "project.json"), j::write(project_doc)));
    jage::scene::Project project;
    JAGE_CHECK(project.open(project_path, error));
    project.settings().set("eos", j::Value(j::Object{{"anticheat", j::Value(true)}}));
    JAGE_CHECK(write(p::join(package_path, "source.txt"), "source"));
    package_fixture::EnvVar marker("JAGE_PACK_KEY_X", "fixture");
    const std::string script = "#!/bin/sh\nset -eu\nif [ -n \"${JAGE_PACK_KEY_X:-}\" ]; then echo JAGE_PACK_KEY_X; exit 8; fi\nif [ \"$1\" = failure ]; then echo \"$TOOL_TOKEN\"; exit 9; fi\nprintf done > result.txt\n";
    const std::string script_path = p::join(temp.path(), "tools/packages/kit/sdk/jage");
    JAGE_CHECK(write(script_path, script) && p::set_executable(script_path));
    const std::string record = R"({"format":"jage-tool-part","version":1,"archive_sha256":")" + std::string(64, '0') + R"(","id":"sdk","part_version":"1.0","host":")" + b::tool_host() + R"("})";
    JAGE_CHECK(write(p::join(temp.path(), "tools/packages/kit/sdk/.jage-part.json"), record));
    a::GamePackage package;
    package.name = "kit";
    package.version = "1.0.0";
    package.folder = package_path;
    const std::string pins = R"({"parts":[{"id":"sdk","version":"1.0","folder":"packages/kit/sdk","archives":[{"host":")" + b::tool_host() + R"(","file":"sdk.zip","size":1,"sha256":")" +
        std::string(64, '0') + R"(","format":"zip"}],"files":{"jage":")" + jage::core::sha256(script).hex() + R"("}}]})";
    JAGE_CHECK(parse(pins, package.tool_parts));
    const std::string steps = R"([{"name":"copy","kind":"copy","platforms":["macos"],"storefront":"epic","from":"source.txt","to":"support/source.txt","class":"data"},{"name":"settings","kind":"write","setting":"store.anticheat","to":"support/settings.json","class":"data","json":{"product":"${product}","storefront":"${storefront}","deployment":"${store.deployment}","enabled":"${store.anticheat}"}},{"name":"run","kind":"run","tool":"tool:sdk/jage","args":["${scratch}/result.txt"],"seconds":3,"outputs":[{"from":"result.txt","to":"support/result.txt","class":"data","executable":true}]},{"name":"skip","kind":"write","storefront":"steam","to":"skip.txt","class":"data","text":"not selected"}])";
    JAGE_CHECK(parse(steps, package.build_steps));
    b::BuildOptions options;
    options.platform = "macos";
    options.storefront = "epic";
    std::vector<b::LayoutFile> files;
    std::vector<b::PackageBuildStep> report;
    std::vector<std::string> commands;
    options.show_package_command = [&](std::string_view command) { commands.emplace_back(command); };
    const auto execute = [&] {
        files.clear();
        report.clear();
        error.clear();
        return b::run_package_steps({&package, 1}, project, options, "Game", "game", files, report, error);
    };
    JAGE_CHECK(!execute() && error.contains("--allow-package-steps kit"));
    int prompts = 0;
    options.confirm_package = [&](std::string_view id) { ++prompts; return id.starts_with("kit 1.0.0 "); };
    JAGE_CHECK(execute() && prompts == 1);
    JAGE_CHECK(execute() && prompts == 1);
    package.build_steps.as_array()[2].set("seconds", j::Value(4));
    JAGE_CHECK(execute() && prompts == 2);
    JAGE_CHECK(write(p::join(package_path, "source.txt"), "changed"));
    JAGE_CHECK(execute() && prompts == 3);
    JAGE_CHECK(commands.size() == 5 && commands.back().contains("jage") && commands.back().contains("result.txt"));
    const std::string approval = "package-steps-" + jage::core::sha256(package.name).hex() + ".approval";
    JAGE_CHECK(!p::exists(p::join(project_path, "cache/" + approval)));
    const std::string moved = p::join(temp.path(), "other");
    JAGE_CHECK(jage::scene::Project::create(moved, "Game", error));
    JAGE_CHECK(write(p::join(moved, "project.json"), j::write(project_doc)));
    jage::scene::Project other;
    JAGE_CHECK(other.open(moved, error));
    std::string previous;
    if (p::read_text(p::join(project_path, "cache/" + approval), previous))
        JAGE_CHECK(write(p::join(moved, "cache/" + approval), previous));
    else JAGE_CHECK(write(p::join(moved, "cache/" + approval), "untrusted"));
    files.clear();
    report.clear();
    JAGE_CHECK(b::run_package_steps({&package, 1}, other, options, "Game", "game", files, report, error));
    JAGE_CHECK(prompts == 4);
    JAGE_CHECK(write(p::join(package_path, ".input"), "first"));
    auto& step = package.build_steps.as_array()[2];
    step.set("inputs", j::Value(j::Array{j::Value(j::Object{{"from", j::Value(".input")}, {"to", j::Value("in")}})}));
    JAGE_CHECK(execute() && prompts == 5);
    JAGE_CHECK(write(p::join(package_path, ".input"), "second"));
    JAGE_CHECK(execute() && prompts == 6);
    step.find("args")->as_array().emplace_back("${setting.title}");
    project.settings().set("title", j::Value("one"));
    JAGE_CHECK(execute() && prompts == 7);
    project.settings().set("title", j::Value("two"));
    JAGE_CHECK(execute() && prompts == 8);
    options.confirm_package = {};
    package.version = "1.1.0";
    options.allow_package_steps = {"other"};
    JAGE_CHECK(!execute() && error.contains("--allow-package-steps kit"));
    options.allow_package_steps = {"kit"};
    JAGE_CHECK(execute());
    options.allow_package_steps.clear();
    JAGE_CHECK(!execute() && error.contains("--allow-package-steps kit"));
    options.allow_package_steps = {"kit"};
    error.clear();
    files.clear();
    report.clear();
    JAGE_CHECK(b::run_package_steps(std::span<const a::GamePackage>(&package, 1), project, options, "Game", "game", files, report, error));
    JAGE_CHECK(report.size() == 3 && files.size() == 3);
    JAGE_CHECK(files[0].source.ends_with("/source.txt"));
    j::Value written;
    JAGE_CHECK(parse(std::string(files[1].bytes.begin(), files[1].bytes.end()), written));
    JAGE_CHECK(files[2].executable && written.find("enabled")->as_string() == "true");
    JAGE_CHECK(written.find("storefront")->as_string() == "epic");
    JAGE_CHECK(written.find("deployment")->as_string() == "epic-deployment");
    JAGE_CHECK(std::string(files[2].bytes.begin(), files[2].bytes.end()) == "done");
    {
        const jage::core::McpCallScope caller;
        files.clear();
        report.clear();
        JAGE_CHECK(!b::run_package_steps({&package, 1}, project, options, "Game", "game", files, report, error));
        JAGE_CHECK(error.find("MCP") != std::string::npos && files.empty());
    }
    package_fixture::EnvVar token("JAGE_TEST_SECRET_SOURCE", "synthetic-value");
    auto& run = package.build_steps.as_array()[2];
    run.set("environment", j::Value(j::Object{{"TOOL_TOKEN", j::Value("env:JAGE_PACK_KEY_RESERVED_UNIT_TEST")}}));
    error.clear();
    JAGE_CHECK(!b::run_package_steps({&package, 1}, project, options, "Game", "game", files, report, error));
    JAGE_CHECK(error.contains("engine secret"));
    files.clear();
    report.clear();
    error.clear();
    const auto fixture = p::join(temp.path(), "reserved.txt");
    JAGE_CHECK(write(fixture, "fixture"));
    options.key_sources = {"env:TEST_BUILD_INPUT", "file:" + fixture};
    run.set("args", j::Value(j::Array{j::Value(fixture)}));
    JAGE_CHECK(!execute() && error.contains("build keys"));
    run.set("args", j::Value(j::Array{j::Value("failure")}));
    for (const auto& ref : options.key_sources) {
        run.set("environment", j::Value(j::Object{{"TOOL_TOKEN", j::Value(ref)}}));
        JAGE_CHECK(!execute() && error.contains("engine secret"));
    }
    run.set("environment", j::Value(j::Object{{"TOOL_TOKEN", j::Value("env:JAGE_TEST_SECRET_SOURCE")}}));
    files.clear();
    report.clear();
    error.clear();
    JAGE_CHECK(!b::run_package_steps({&package, 1}, project, options, "Game", "game", files, report, error));
    JAGE_CHECK(commands.back().contains("env:JAGE_TEST_SECRET_SOURCE") && !commands.back().contains("synthetic-value"));
    JAGE_CHECK(error.find("exited 9") != std::string::npos && error.find("synthetic-value") == std::string::npos);
    error.clear();
    auto& pin = package.tool_parts.find("parts")->as_array().front();
    auto& archive = pin.find("archives")->as_array().front();
    archive.set("home_subpath", j::Value("../neighbour"));
    JAGE_CHECK(write(p::join(temp.path(), "tools/packages/kit/neighbour/jage"), script));
    std::string denied;
    JAGE_CHECK(!b::package_tool_file(package, "tool:sdk/jage", p::join(temp.path(), "tools"), denied, error));
    JAGE_CHECK(error.find("subpath") != std::string::npos);
    JAGE_CHECK(parse(pins, package.tool_parts));
    error.clear();
    JAGE_CHECK(write(script_path, script + "changed"));
    std::string source;
    JAGE_CHECK(!b::package_tool_file(package, "tool:sdk/jage", p::join(temp.path(), "tools"), source, error) && error.find("pinned SHA-256") != std::string::npos);
#endif
}

namespace {
// The package "kit" with one pinned program below the export home `home`: a script on POSIX, a copy of cmd.exe on Windows.
struct ToolPackage {
    a::GamePackage package;
    std::string tool;
    ToolPackage(const std::string& home, const std::string& folder, [[maybe_unused]] std::string_view script) {
        std::string bytes;
#if defined(_WIN32)
        const std::string file = "kit.exe";
        std::string root;
        JAGE_CHECK(p::get_env("SystemRoot", root) && p::read_text(p::join(root, "System32/cmd.exe"), bytes));
#else
        const std::string file = "kit";
        bytes = script;
#endif
        const std::string part = p::join(home, "tools/packages/kit/sdk"), zeros(64, '0');
        JAGE_CHECK(write(p::join(part, file), bytes) && p::set_executable(p::join(part, file)));
        JAGE_CHECK(write(p::join(part, ".jage-part.json"), R"({"format":"jage-tool-part","version":1,"archive_sha256":")" + zeros + R"(","id":"sdk","part_version":"1.0","host":")" + b::tool_host() + R"("})"));
        JAGE_CHECK(parse(R"({"parts":[{"id":"sdk","version":"1.0","folder":"packages/kit/sdk","archives":[{"host":")" + b::tool_host() + R"(","file":"sdk.zip","size":1,"sha256":")" + zeros +
                             R"(","format":"zip"}],"files":{")" + file + R"(":")" + jage::core::sha256(bytes).hex() + R"("}}]})", package.tool_parts));
        package.name = "kit";
        package.version = "1.0.0";
        package.folder = folder;
        tool = "tool:sdk/" + file;
    }
};

struct StepRun {
    std::vector<b::LayoutFile> files;
    std::vector<b::PackageBuildStep> report;
    std::string error;
    bool done = false;
    StepRun(const a::GamePackage& package, const jage::scene::Project& project, const b::BuildOptions& options) {
        done = b::run_package_steps({&package, 1}, project, options, "Game", "game", files, report, error);
    }
};
}

JAGE_TEST(package_steps, an_exporter_password_and_its_keystore_never_reach_a_step) {
    jage::test::TempDir temp("package-steps-keystore", false);
    package_fixture::EnvVar home("JAGE_EXPORT_HOME", temp.path()), password("JAGE_TEST_RELEASE_PASS", "synthetic-value");
    ToolPackage kit(temp.path(), p::join(temp.path(), "package"), "#!/bin/sh\nset -eu\nprintf \"$K\" > result.txt\n");
    const std::string keystore = p::join(kit.package.folder, "release.jks"), pass = p::join(kit.package.folder, "pass.txt");
    JAGE_CHECK(write(keystore, "keystore") && write(pass, "synthetic-value"));
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(p::join(temp.path(), "project"), "Game", error) && project.open(p::join(temp.path(), "project"), error));
    b::BuildOptions options;
    options.platform = "android";
    options.allow_package_steps = {"kit"};
    options.exporter_options = {{"keystore", keystore}, {"key-alias", "upload"}, {"keystore-pass-env", "JAGE_TEST_RELEASE_PASS"}, {"keystore-pass-file", pass}, {"launch", "on"}};
    const auto refused = [&](const std::string& step) {
        JAGE_CHECK(parse("[" + step + "]", kit.package.build_steps));
        StepRun run(kit.package, project, options);
        if (run.done) std::printf("    not refused: %s\n", step.c_str());
        return !run.done && run.files.empty() && !run.error.contains("synthetic-value");
    };
    const auto tool = [&](const std::string& extra) {
        return R"({"name":"run","kind":"run","tool":")" + kit.tool + R"(","seconds":20,"outputs":[{"from":"result.txt","to":"r.txt","class":"data"}],)" + extra + "}";
    };
    JAGE_CHECK(refused(tool(R"("args":[],"environment":{"K":"env:JAGE_TEST_RELEASE_PASS"})")));
    JAGE_CHECK(refused(tool(R"("args":[],"environment":{"K":"file:)" + pass + R"("})")));
    JAGE_CHECK(refused(tool(R"("args":["--store=)" + keystore + R"("])")));
    JAGE_CHECK(refused(tool(R"("args":[],"inputs":[{"from":"release.jks","to":"in"}])")));
    JAGE_CHECK(refused(R"({"name":"copy","kind":"copy","from":"pass.txt","to":"pass.txt","class":"data"})"));
    // the same steps of a build that was given no keystore are only what the package declares
    options.exporter_options.clear();
    JAGE_CHECK(parse(R"([{"name":"copy","kind":"copy","from":"pass.txt","to":"pass.txt","class":"data"}])", kit.package.build_steps));
    JAGE_CHECK(StepRun(kit.package, project, options).done);
}

JAGE_TEST(package_steps, a_release_key_folder_behind_a_link_gives_no_step_its_keys) {
    jage::test::TempDir temp("package-steps-keys", false);
    package_fixture::EnvVar home("JAGE_EXPORT_HOME", p::join(temp.path(), "home"));
    const std::string real = p::join(temp.path(), "real"), link = p::join(temp.path(), "link");
    JAGE_CHECK(p::create_directories(real) && p::create_directory_link(real, link));
    std::string real_keys;
    {
        package_fixture::EnvVar data("JAGE_USER_DATA_DIR", real);
        real_keys = b::release_key_folder();
    }
    JAGE_CHECK(write(p::join(real_keys, "game.key"), "synthetic-value"));
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(p::join(temp.path(), "project"), "Game", error) && project.open(p::join(temp.path(), "project"), error));
    a::GamePackage package;
    package.name = "kit";
    package.version = "1.0.0";
    package.folder = std::string(p::parent_path(real_keys));
    JAGE_CHECK(parse(R"([{"name":"copy","kind":"copy","from":")" + std::string(p::file_name(real_keys)) + R"(/game.key","to":"game.key","class":"data"}])", package.build_steps));
    for (const std::string& data_folder : {real, link}) {
        package_fixture::EnvVar data("JAGE_USER_DATA_DIR", data_folder);
        const StepRun run(package, project, {});
        JAGE_CHECK(!run.done && run.files.empty() && run.error.contains("build key"));
    }
}

JAGE_TEST(package_steps, a_run_step_gets_the_system_variables_and_nothing_else_of_the_process) {
    jage::test::TempDir temp("package-steps-environment", false);
    package_fixture::EnvVar home("JAGE_EXPORT_HOME", temp.path()), other("JAGE_TEST_INHERITED", "synthetic-value");
    ToolPackage kit(temp.path(), p::join(temp.path(), "package"), "#!/bin/sh\nset -eu\nenv > result.txt\n");
    JAGE_CHECK(p::create_directories(kit.package.folder));
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(p::join(temp.path(), "project"), "Game", error) && project.open(p::join(temp.path(), "project"), error));
    b::BuildOptions options;
    options.allow_package_steps = {"kit"};
    const auto step = [&](std::string_view environment) {
        return R"([{"name":"run","kind":"run","tool":")" + kit.tool + R"(","args":["/d","/c","set > result.txt"],"seconds":20,"environment":{)" + std::string(environment) +
               R"(},"outputs":[{"from":"result.txt","to":"result.txt","class":"data"}]}])";
    };
    JAGE_CHECK(parse(step(""), kit.package.build_steps));
    const StepRun run(kit.package, project, options);
    if (!run.done) std::printf("    %s\n", run.error.c_str());
    JAGE_CHECK(run.done && run.files.size() == 1);
    if (run.files.size() != 1) return;
    const std::string seen = "\n" + std::string(run.files[0].bytes.begin(), run.files[0].bytes.end());
#if defined(_WIN32)
    const char* const needed[] = {"SystemRoot", "USERPROFILE"};
    const std::string temporary = "\nTEMP=";
#else
    const char* const needed[] = {"PATH", "HOME"};
    const std::string temporary = "\nTMPDIR=";
#endif
    for (const char* name : needed) {
        std::string value;
        JAGE_CHECK(p::get_env(name, value) && seen.contains("\n" + std::string(name) + "=" + value));
    }
    const std::size_t at = seen.find(temporary);
    JAGE_CHECK(at != std::string::npos && seen.substr(at, seen.find('\n', at + 1) - at).contains("package-step-"));
    JAGE_CHECK(!seen.contains("synthetic-value"));
    // PATH as a secret source would hide it from every later child of this process
    for (const std::string_view environment : {R"("PATH":"env:JAGE_TEST_INHERITED")", R"("K":"env:PATH")"}) {
        JAGE_CHECK(parse(step(environment), kit.package.build_steps));
        JAGE_CHECK(StepRun(kit.package, project, options).error.contains("system's variables"));
    }
    JAGE_CHECK(!p::is_secret_variable("PATH"));
}
