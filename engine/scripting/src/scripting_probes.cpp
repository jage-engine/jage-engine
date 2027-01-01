// Test-scene probes of the language surfaces (manual chapter 22).
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/process.hpp"
#include "jage/scripting/abi_layout.hpp"
#include "jage/scripting/host.hpp"

namespace jage::scripting {
namespace {

bool report(bool ok, const std::string& what) {
    if (!ok) core::emit(core::Severity::Error, "scripting", what);
    return ok;
}

bool probe_abi() { return report(api().layout == kAbiLayout && api().size == sizeof(JageApi), "the ABI table and its layout hash disagree"); }

// The C++ test game survives a hot reload mid-run with the world hash of an uninterrupted run.
bool probe_cpp_reload() {
    RunOptions o;
    o.module = find_script_file(platform::shared_library_name("jage_testgame"));
    const std::string rebuilt = find_script_file(platform::shared_library_name("jage_testgame_v2"));
    if (o.module.empty() || rebuilt.empty()) return core::probe_lacks("the C++ test game", "build the targets jage_testgame and jage_testgame_v2");
    o.steps = 120;
    const RunResult plain = run_game(o);
    o.reload_at = 61;
    const RunResult reloaded = run_game(o);
    if (!report(plain.ok && reloaded.ok && plain.entities > 0 && plain.hash == reloaded.hash, "the C++ test game diverged across a hot reload: " + plain.error + reloaded.error))
        return false;
    // a rebuilt module whose TgHealth gained a field: the data migrates, the entities stay
    platform::ScopedTempDir copy_dir("probe-cpp-reload");
    const std::string copy = copy_dir.child(platform::file_name(o.module));
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(o.module, bytes) || !platform::write_file(copy, bytes)) return report(false, "cannot copy the C++ test game");
    o.module = copy;
    o.reload_from = rebuilt;
    const RunResult migrated = run_game(o);
    return report(migrated.ok && migrated.entities == plain.entities && migrated.hash != plain.hash, "the layout-changing reload failed: " + migrated.error);
}

// The C# test game reaches the C++ test game's world hash, and survives a reload with its collectible context collected.
bool probe_csharp() {
    if (!clr_available()) return true;  // a build without JAGE_CSHARP has no C# surface to probe
    RunOptions o;
    o.steps = 120;
    o.module = find_script_file(platform::shared_library_name("jage_testgame"));
    const std::string assembly = find_script_file("TestGame.dll");
    if (o.module.empty() || assembly.empty()) return core::probe_lacks("the C# and the C++ test game", "build the targets jage_csharp and jage_testgame");
    const RunResult cpp = run_game(o);
    o.module.clear();
    o.assembly = assembly;
    const RunResult cs = run_game(o);
    o.reload_at = 61;
    const RunResult reloaded = run_game(o);
    return report(cpp.ok && cs.ok && reloaded.ok && cs.hash == cpp.hash && reloaded.hash == cs.hash && reloaded.reload_collected && cs.steady_managed_bytes == 0,
                  "the C# test game diverged from the C++ one, allocated in steady state or its context survived the reload: " + cpp.error + cs.error + reloaded.error);
}

}  // namespace
}  // namespace jage::scripting

JAGE_TEST_SCENE_PROBE("abi", "scripting", &jage::scripting::probe_abi);
JAGE_TEST_SCENE_PROBE("cpp-module-reload", "scripting", &jage::scripting::probe_cpp_reload);
JAGE_TEST_SCENE_PROBE("csharp-parity-reload", "scripting", &jage::scripting::probe_csharp);
