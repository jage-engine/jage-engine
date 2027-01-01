#include <algorithm>
#include <csignal>
#include <cstdio>
#include <set>
#include <string>
#include <string_view>

#include "jage/platform/application.hpp"
#include "jage/platform/entry.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"

// set by test_devices.cpp; null in an executable without the device tests (jage_build_stub_tests)
extern int (*deploy_child)(const char* adb, const char* apk);
int (*deploy_child)(const char* adb, const char* apk) = nullptr;
// set by test_file_step_read.cpp
extern int (*step_child)(const char*, const char*);
int (*step_child)(const char*, const char*) = nullptr;
// set by test_shader_census.cpp
extern int (*census_build)(const char* folder, bool check);
int (*census_build)(const char* folder, bool check) = nullptr;
// set by test_engine_parts.cpp
extern int (*ways_back)();
int (*ways_back)() = nullptr;

namespace {
// A census or check child in place of a player, chosen by JAGE_BUILD_TEST_CHILD: silent writes no step, stuck one, stepping a step
// every 300 ms for 6.3 s and then the census's files, told those files and its result at once; the first two and told then wait 120 s. "silent:<folder>" names its pid in <folder>/census.pid first.
int stand_in(std::string_view mode, int argc, char** argv) {
    namespace p = jage::platform;
    p::quiet_system_error_boxes(p::CrashReports::Off);
    if (mode.starts_with("check-files:")) {
        const std::string folder(mode.substr(12));
        std::string cache, home;
        if (!p::get_env("JAGE_SHADER_CACHE", cache) || !p::get_env("HOME", home)) return 4;
        const std::string own(p::parent_path(cache)), root(p::parent_path(own));
        const std::string index(p::file_name(own));
        if (!p::write_text(p::join(home, "pages"), std::string(4096, 'x'))) return 4;
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(root, entries)) return 4;
        if (!p::write_text(p::join(folder, "sample-" + index), std::to_string(entries.size()) + "\n" + root)) return 4;
        if (p::exists(p::join(folder, "hold"))) {
            if (!p::write_text(p::join(folder, "player"), std::to_string(p::current_process_id()) + "\n")) return 4;
            mode = "silent";
        } else {
            if (index == "0" || index == "29") return p::write_text(p::join(cache, "missing.txt"), "stage-" + index + "\n") ? 3 : 4;
            return 0;
        }
    }
    if (mode == "sites") {
        std::string cache;
        if (!p::get_env("JAGE_SHADER_CACHE", cache)) return 4;
        const std::string line = "jage-shader-request:1\t/pack/generated.slang\tfsMain\tfragment\tspirv\t\t0\t1\t\t\t";
        return p::write_text(p::join(cache, "missing.txt"), line + "first\t\n" + line + "second\t\n" + line + "second\t30081\n") ? 0 : 4;
    }
    // a player that finds the pipelines 5 and, in a check, 6 proven: a census run makes 6 beside what it finds, a check run ends with exit 9 when it lacks one
    if (mode == "proven") {
        std::string file, cache, home, list;
        jage::shaders::MadePipelines held{"stand-in", {}};
        if (p::get_env("JAGE_PROVEN_PIPELINES", file) && !file.empty() && !jage::shaders::read_made_pipelines(file, held)) return 4;
        for (int i = 1; i + 1 < argc; ++i) {
            const std::string_view a = argv[i];
            if (a == "--pipeline-list") list = argv[i + 1];
            if ((a == "--shader-requests" || a == "--pipeline-list" || a == "--glyph-list") && !p::write_text(argv[i + 1], "")) return 4;
        }
        if (!list.empty()) {
            // a list_only run's driver took nothing
            if (std::none_of(argv + 1, argv + argc, [](const char* a) { return std::string_view(a) == "--list-only"; })) held.hashes.insert(6);
            return jage::shaders::write_made_pipelines(list + ".made", held) ? 0 : 4;
        }
        // this user's pipeline cache, never one below the check's own home
        if (!p::get_env("JAGE_PIPELINE_CACHE", cache) || cache.empty() || !p::get_env("HOME", home) || cache.starts_with(home)) return 10;
        return held.hashes.contains(5) && held.hashes.contains(6) ? 0 : 9;
    }
    // a player whose materials ask for five pipelines, at tier "low" for one: over a ceiling below that it names them, lists none and ends with exit 1; a run that compiles leaves a mark in its cache
    if (mode == "over") {
        std::string list, tier, cache;
        std::uint64_t ceiling = 0;
        for (int i = 1; i + 1 < argc; ++i) {
            const std::string_view a = argv[i];
            if (a == "--pipeline-list") list = argv[i + 1];
            if (a == "--tier") tier = argv[i + 1];
            if (a == "--pipeline-ceiling") ceiling = std::strtoull(argv[i + 1], nullptr, 10);
            if ((a == "--shader-requests" || a == "--glyph-list") && !p::write_text(argv[i + 1], "")) return 4;
        }
        const bool names_only = std::any_of(argv + 1, argv + argc, [](const char* a) { return std::string_view(a) == "--forms-only"; });
        std::string forms = "Foliage\topaque\t\tvariant 7\n";
        for (int i = 0; tier != "low" && i < 3; ++i) forms += "Lit\topaque\tunder decals\tvariant " + std::to_string(i) + "\n";
        if (tier != "low") forms += "Lit\tshadow\t\tcull back\n";
        if (!p::write_text(list + ".forms", forms)) return 4;
        if (ceiling != 0 && tier != "low" && ceiling < 5) return 1;
        if (names_only) return 0;
        if (!p::get_env("JAGE_SHADER_CACHE", cache) || !p::write_text(p::join(cache, "compiled-" + tier), "")) return 4;
        return p::write_text(list, "") ? 0 : 4;
    }
    // one census run by its tier: "a" plays alone, with "meet" the runs "b" and "c" wait for each other, "refused" ends with exit 7, "killed" by SIGKILL
    if (mode == "runs" || mode == "meet" || mode == "tiers") {
        bool confined = false;
        if (std::string refusal; !p::adopt_confinement(confined, refusal)) return 9;
        std::string cache, tier, log, left_out, list;
        for (int i = 1; i + 1 < argc; ++i) {
            const std::string_view a = argv[i];
            if (a == "--tier") tier = argv[i + 1];
            if (a == "--shader-requests") log = argv[i + 1];
            if (a == "--left-out" && !p::read_text(argv[i + 1], left_out)) return 4;
            if (a == "--pipeline-list") list = argv[i + 1];
            if ((a == "--pipeline-list" || a == "--glyph-list") && !p::write_text(argv[i + 1], "")) return 4;
        }
        // with "tiers" two compute pipelines a run, the second of "a" the first of "b"
        if (mode == "tiers") {
            std::string bytes(jage::rhi::pipeline_list_format());
            for (int k = 0; k < 2; ++k) bytes += std::string("\x09\0\0\0C", 5) + static_cast<char>((tier == "a" ? 1 : 2) + k) + std::string(7, '\0');
            if (!p::write_text(list, bytes)) return 4;
        }
        // as a player does: the game's role folder, and the preferences it finds there
        p::set_application_name("jage-census-test");
        if (!p::claim_role_folder() || p::role_folder() != "client" || p::exists(p::join(p::persistent_data_path(), "preferences.json"))) return 8;
        if (!p::write_text(p::join(p::persistent_data_path(), "preferences.json"), tier) || !p::write_text(p::join(p::temporary_cache_path(), "seen"), tier)) return 4;
        if (!p::get_env("JAGE_SHADER_CACHE", cache) || !p::write_text(p::join(cache, tier), "")) return 4;
        if (tier == "a") {
            p::sleep_ns(300'000'000);
            if (p::exists(p::join(cache, "b"))) return 5;
        }
        const std::string other = tier == "b" ? "c" : "b";
        for (int i = 0; mode == "meet" && (tier == "b" || tier == "c") && !p::exists(p::join(cache, other)); ++i) {
            if (i == 600) return 6;
            p::sleep_ns(50'000'000);
        }
        if (tier == "refused") return 7;
#if !defined(_WIN32)
        if (tier == "killed") (void)::raise(SIGKILL);
#endif
        if (!left_out.empty()) return p::write_text(log, "left-out\tok\t" + left_out) ? 0 : 4;
        return p::write_text(log, "shared\tok\t" + tier + "\n" + tier + "\tok\t" + tier + "\n") ? 0 : 4;
    }
    // one check run by its tier, its misses the tier's and a shared one: "a" plays alone, with "check-meet" "b" and "c" wait for each other,
    // with "check-serial" no run sees another one begun and not ended
    if (mode == "check-meet" || mode == "check-serial") {
        std::string cache, tier;
        for (int i = 1; i + 1 < argc; ++i) if (std::string_view(argv[i]) == "--tier") tier = argv[i + 1];
        if (tier.size() != 1 || !p::get_env("JAGE_SHADER_CACHE", cache)) return 4;
        const std::string all(p::parent_path(p::parent_path(cache)));
        // A meeting marker must outlive the first player to finish.
        const auto has = [&](char run, const char* file) { return p::exists(p::join(all, std::string(1, run) + "-" + file)); };
        if (!p::write_text(p::join(all, tier + "-began"), "")) return 4;
        if (mode == "check-serial" || tier == "a") {
            p::sleep_ns(300'000'000);
            for (char run = 'a'; run <= 'd'; ++run) if (run != tier[0] && has(run, "began") && !has(run, "ended")) return 5;
        } else if (tier == "b" || tier == "c") {
            for (int i = 0; !has(tier == "b" ? 'c' : 'b', "began"); ++i) {
                if (i == 600) return 6;
                p::sleep_ns(50'000'000);
            }
        }
        const std::string head = "jage-shader-request:1\t/pack/generated.slang\tfs", tail = "\tfragment\tspirv\t\t0\t1\t\t\t\t\n";
        return p::write_text(p::join(cache, "missing.txt"), head + tier + tail + head + "Shared" + tail) && p::write_text(p::join(all, tier + "-ended"), "") ? 0 : 4;
    }
    if (mode == "stuck") p::progress_step("compile Stand-in.slang fsStuck");
    if (mode.starts_with("silent:")) {
        if (!p::write_text(p::join(mode.substr(7), "census.pid"), std::to_string(p::current_process_id()) + "\n")) return 4;
        mode = "silent";
    }
    if (mode == "silent" || mode == "stuck") {
        for (int i = 0; i < 1200; ++i) p::sleep_ns(100'000'000);
        return 0;
    }
    for (int i = 0; mode != "told" && i < 21; ++i) {
        p::progress_step("frame " + std::to_string(i + 1));
        p::sleep_ns(300'000'000);
    }
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string_view a = argv[i];
        if ((a == "--shader-requests" || a == "--pipeline-list" || a == "--glyph-list") && !p::write_text(argv[i + 1], "")) return 4;
    }
    if (mode == "told") {
        p::progress_done(0);
        for (int i = 0; i < 1200; ++i) p::sleep_ns(100'000'000);
    }
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (std::string mode; jage::platform::get_env("JAGE_BUILD_TEST_CHILD", mode) && !mode.empty()) return stand_in(mode, argc, argv);
    // deploy-child <adb> <apk> --progress: Build & Run's adb calls as an operation's child (test_devices.cpp sets the hook)
    if (argc > 3 && std::string_view(argv[1]) == "deploy-child" && deploy_child != nullptr) return deploy_child(argv[2], argv[3]);
    // doctor-tool answer|hang: a host tool of jage doctor's checks: one line on each stream, then the end or a wait of 120 s
    if (argc > 2 && std::string_view(argv[1]) == "doctor-tool") {
        std::fputs("said on stdout\n", stdout);
        std::fputs("said on stderr\n", stderr);
        std::fflush(stdout);
        std::fflush(stderr);
        if (std::string_view(argv[2]) == "hang")
            for (int i = 0; i < 1200; ++i) jage::platform::sleep_ns(100'000'000);
        return 3;
    }
    // census-build <folder>: a build in its shader census, whose player does not answer (test_shader_census.cpp sets the hook)
    if (argc > 2 && census_build != nullptr) {
        if (std::string_view(argv[1]) == "census-build") return census_build(argv[2], false);
        if (std::string_view(argv[1]) == "check-build") return census_build(argv[2], true);
    }
    // ways-back: this program as the jage of an engine with damaged files (test_engine_parts.cpp sets the hook)
    if (argc > 1 && std::string_view(argv[1]) == "ways-back" && ways_back != nullptr) return ways_back();
    // codesign-sign <package|bundle> <in> <out> <keystore> <store password variable> <key password file> <java> <apksigner jar>: signs and prints the result
    if (argc > 9 && std::string_view(argv[1]) == "codesign-sign") {
        namespace c = jage::build::codesign;
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { std::fprintf(stderr, "diagnostic: %.*s\n", static_cast<int>(d.message.size()), d.message.data()); }, nullptr);
        c::Request q;
        q.kind = std::string_view(argv[2]) == "bundle" ? c::Kind::AndroidBundle : c::Kind::AndroidPackage;
        q.path = argv[3];
        q.out = argv[4];
        q.identity = std::string("keystore:") + argv[5];
        q.android.store_password.env = argv[6];
        q.android.key_password.file = argv[7];
        q.android.min_sdk = 30;
        q.android.java = argv[8];
        q.android.apksigner_jar = argv[9];
        c::Report r;
        std::string error;
        const bool ok = c::sign(q, r, error);
        std::printf("%s %s\nmode %.*s signer %s schemes %u skipped %s\n", ok ? "signed" : "refused", error.c_str(), static_cast<int>(c::mode_name(r.mode).size()), c::mode_name(r.mode).data(),
                    r.signer.c_str(), static_cast<unsigned>(r.schemes), r.skipped.c_str());
        for (const std::string& step : r.steps) std::printf("step %s\n", step.c_str());
        return ok ? 0 : 1;
    }
    // native-lock-compile <lock file> <folder>: takes the lock, says "holding" and runs native-lock-compiler under it, as a build runs the compiler
    if (argc > 3 && std::string_view(argv[1]) == "native-lock-compile") {
        jage::platform::FileLock lock;
        std::string error;
        if (!jage::build::lock_native_work(lock, argv[2], 0, error)) {
            std::printf("cannot hold: %s\n", error.c_str());
            return jage::test::finish_child(1);
        }
        std::printf("holding\n");
        std::fflush(stdout);
        const std::string_view args[] = {"native-lock-compiler", argv[3]};
        jage::platform::ProcessResult result;
        return jage::build::run_process_under_lock(lock, jage::platform::executable_path(), args, result, {}) ? 0 : 1;
    }
    // native-lock-compiler <folder>: writes its pid into <folder>/compiling and ends once <folder>/finish exists
    if (argc > 2 && std::string_view(argv[1]) == "native-lock-compiler") {
        const std::string folder = argv[2];
        if (!jage::platform::write_text(jage::platform::join(folder, "compiling"), std::to_string(jage::platform::current_process_id()) + "\n")) return 1;
        for (std::int64_t waited = 0; waited < 120000 && !jage::platform::exists(jage::platform::join(folder, "finish")); waited += 20) jage::platform::sleep_ns(20'000'000);
        return 0;
    }
    // publish <project> ...: the NativeAOT toolchain's dotnet as compile_native_game starts it: reports the variables it was given in <DOTNET_ROOT>/seen.txt,
    // writes <DOTNET_ROOT>/compiling and ends once <DOTNET_ROOT>/finish exists, or at once: with a library for <DOTNET_ROOT>/publish-ok, failed with the text of <DOTNET_ROOT>/publish-says
    if (argc > 2 && std::string_view(argv[1]) == "publish") {
        std::string folder;
        if (!jage::platform::get_env("DOTNET_ROOT", folder)) return 3;
        std::string seen;
        for (const char* name : {"DOTNET_CLI_HOME", "NUGET_PACKAGES", "ZERO_AR_DATE", "MSBUILDDISABLENODEREUSE"}) {
            std::string value;
            if (jage::platform::get_env(name, value)) seen += std::string(name) + "=" + value + "\n";
        }
        if (!jage::platform::write_text(jage::platform::join(folder, "seen.txt"), seen) || !jage::platform::write_text(jage::platform::join(folder, "compiling"), "1")) return 4;
        // with <DOTNET_ROOT>/publish-ok: a compile that succeeds, the library and its symbols in -o under every exporter's names
        if (jage::platform::exists(jage::platform::join(folder, "publish-ok"))) {
            for (int i = 2; i + 1 < argc; ++i)
                if (std::string_view(argv[i]) == "-o") {
                    if (!jage::platform::create_directories(argv[i + 1])) return 5;
                    for (const char* name : {"JageGame.dylib", "JageGame.dylib.dSYM", "JageGame.dll", "JageGame.pdb", "JageGame.so", "JageGame.so.dbg"})
                        if (!jage::platform::write_text(jage::platform::join(argv[i + 1], name), name)) return 5;
                    return 0;
                }
            return 5;
        }
        if (std::string says; jage::platform::read_text(jage::platform::join(folder, "publish-says"), says)) {
            std::printf("%s\n", says.c_str());
            return 1;
        }
        for (std::int64_t waited = 0; waited < 120000 && !jage::platform::exists(jage::platform::join(folder, "finish")); waited += 20) jage::platform::sleep_ns(20'000'000);
        return 1;
    }
    if (argc == 4 && std::string_view(argv[1]) == "file-step" && step_child != nullptr) return step_child(argv[2], argv[3]);
    // native-lock-holder <lock file>: takes the lock of a native compile, says "holding" and keeps it until a line arrives on the input
    if (argc > 2 && std::string_view(argv[1]) == "native-lock-holder") {
        jage::platform::FileLock lock;
        std::string error;
        if (!jage::build::lock_native_work(lock, argv[2], 0, error)) {
            std::printf("cannot hold: %s\n", error.c_str());
            return jage::test::finish_child(1);
        }
        std::printf("holding\n");
        std::fflush(stdout);
        char line[16];
        (void)std::fgets(line, sizeof line, stdin);
        return 0;
    }
#if defined(JAGE_STANDIN_ADB)
    jage::test::device_tools(JAGE_STANDIN_ADB, JAGE_STANDIN_XCRUN);
#endif
    return jage::test::run(argc, argv);
}
