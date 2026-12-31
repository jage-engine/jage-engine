#include <algorithm>
#include <cstdio>
#include <string>

#include "jage/platform/process.hpp"
#include "jage/player/player.hpp"
#include "jage/test/test.hpp"

#if defined(JAGE_SECOND_START_ASSEMBLY)
// Bug: only a process's first start bound the render objects to its loader thread; Android keeps the process of a closed game.
JAGE_TEST(second_start, a_game_makes_a_material_in_setup_at_every_start_of_a_process) {
    JAGE_CHECK(jage::platform::set_env("JAGE_TESTGAME_HOOK", "material-in-setup"));  // before the runtime starts: .NET reads the environment once
    for (int start = 1; start <= 2; ++start) {
        jage::player::Options options;
        options.project = JAGE_SECOND_START_PROJECT;
        options.assemblies = {JAGE_SECOND_START_ASSEMBLY};
        options.headless = true;
        options.window = false;
        options.fixed_hz = 60;
        options.frames = 3;
        jage::player::Report report;
        const int code = jage::player::run(options, &report);
        const bool made = std::any_of(report.issues.begin(), report.issues.end(),
                                      [](const std::string& issue) { return issue.find("testgame: Setup made a material") != std::string::npos; });
        if (code != 0 || !made) {
            std::printf("    start %d: exit code %d, %s\n", start, code, report.failure.c_str());
            for (const std::string& issue : report.issues) std::printf("      %s\n", issue.c_str());
        }
        JAGE_CHECK(made);
        JAGE_CHECK(code == 0 && report.failure.empty());
        JAGE_CHECK(report.frames == 3 && report.units.size() == 1);
    }
    (void)jage::platform::unset_env("JAGE_TESTGAME_HOOK");
}
#endif
