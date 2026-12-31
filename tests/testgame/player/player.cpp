// The shipped form of the test games: the C++ module and the NativeAOT C# game linked into one executable (manual chapter 22).
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "jage/platform/entry.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/process.hpp"
#include "jage/scripting/host.hpp"
#if JAGE_PLAYER_WEB_CSHARP
#include "jage/scripting/web_csharp.hpp"
#endif

extern "C" std::int32_t jage_module_entry_jage_testgame(const JageApi* api, JageSim* sim, std::uint32_t flags);
extern "C" void jage_module_exit_jage_testgame();
#if JAGE_PLAYER_CSHARP
extern "C" std::int32_t jage_game_entry(const JageApi* api, JageSim* sim, std::uint32_t flags);
extern "C" void jage_game_exit();
#endif

namespace {

void sink(const jage::core::Diagnostic& d, void*) {
    if (d.severity >= jage::core::Severity::Warning)
        std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
}

}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    jage::platform::quiet_system_error_boxes(jage::platform::CrashReports::Off);
    jage::core::set_diagnostic_sink(&sink, nullptr);
    std::string_view game = "cpp";
    jage::scripting::RunOptions o;
    unsigned workers = 0;
    bool json = false;
    std::string_view assemblies;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        const char* next = i + 1 < argc ? argv[i + 1] : "0";
        if (a == "--game") { game = next; ++i; }
        else if (a == "--steps") { o.steps = std::strtoull(next, nullptr, 10); ++i; }
        else if (a == "--hz") { o.hz = static_cast<std::uint32_t>(std::strtoul(next, nullptr, 10)); ++i; }
        else if (a == "--warmup") { o.warmup = std::strtoull(next, nullptr, 10); ++i; }
        else if (a == "--workers") { workers = static_cast<unsigned>(std::strtoul(next, nullptr, 10)); ++i; }
        else if (a == "--restart-workers") { o.restart_workers_after_warmup = static_cast<unsigned>(std::strtoul(next, nullptr, 10)); ++i; }
        else if (a == "--assemblies") { assemblies = next; ++i; }
        else if (a == "--json") json = true;
        else if (a == "--realtime") o.realtime = true;
        else { std::fprintf(stderr, "usage: jage_testgame_player [--game cpp|cs] [--steps N] [--hz N] [--warmup N] [--workers N] [--restart-workers N] [--realtime] [--json] [--assemblies <dir>]\n"); return 2; }
    }
    if (game == "cpp") {
        o.static_name = "jage_testgame";
        o.static_entry = &jage_module_entry_jage_testgame;
        o.static_exit = &jage_module_exit_jage_testgame;
    } else if (game == "cs") {
#if JAGE_PLAYER_WEB_CSHARP
        // the web module's runtime reads the framework and the game's IL from a folder (manual 22, "C# in the browser")
        std::string error;
        if (!jage::scripting::web::start_csharp(assemblies, "TestGame", error)) {
            std::fprintf(stderr, "the C# runtime did not start: %s\n", error.c_str());
            return 1;
        }
        std::fprintf(stderr, "csharp start %.1f ms\n", jage::scripting::web::start_milliseconds());
        o.static_name = "TestGame";
        o.static_entry = &jage_game_entry;
        o.static_exit = &jage_game_exit;
#elif JAGE_PLAYER_CSHARP
        // GC environment-only knobs reach NativeAOT through the environment, set before the job pool starts
        (void)jage::scripting::apply_gc_environment(*jage::scripting::find_gc_profile(JAGE_PLAYER_GC_PROFILE));
        o.static_name = "TestGame";
        o.static_entry = &jage_game_entry;
        o.static_exit = &jage_game_exit;
#else
        std::fprintf(stderr, "this player was built without the NativeAOT C# game (JAGE_CSHARP_AOT=OFF)\n");
        return 2;
#endif
    } else {
        std::fprintf(stderr, "--game cpp or cs\n");
        return 2;
    }
    jage::jobs::start(workers);
    const jage::scripting::RunResult r = jage::scripting::run_game(o);
    jage::jobs::stop();
    if (!r.ok) {
        std::fprintf(stderr, "run failed: %s\n", r.error.c_str());
        return 1;
    }
    if (json) std::fputs(jage::scripting::run_json(r).c_str(), stdout);
    else std::printf("hash %016llx entities %llu steps %llu\n", static_cast<unsigned long long>(r.hash), static_cast<unsigned long long>(r.entities), static_cast<unsigned long long>(r.steps));
    std::fflush(stdout);  // the C runtime's flush when a Windows process ends is lost now and then
    return 0;
}
