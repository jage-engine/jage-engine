// Stand-in Blender of the editor tests: waits a second, then writes its arguments, one per line, to JAGE_STANDIN_BLENDER_CALLS.
#include <string>

#include "jage/platform/entry.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    jage::platform::sleep_ns(1'000'000'000);
    std::string calls, text;
    if (!jage::platform::get_env("JAGE_STANDIN_BLENDER_CALLS", calls) || calls.empty()) return 2;
    for (int i = 1; i < argc; ++i) text += std::string(argv[i]) + "\n";
    return jage::platform::write_text(calls, text) ? 0 : 1;
}
