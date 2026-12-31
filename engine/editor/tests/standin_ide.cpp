// Stand-in code editor: writes its arguments to <program>.args, then holds until <program>.gate exists (60 s at most) and notes which.
#include <string>

#include "jage/platform/entry.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace p = jage::platform;

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    std::string exe = p::executable_path();
    if (exe.ends_with(".exe")) exe.resize(exe.size() - 4);
    std::string args;
    for (int i = 1; i < argc; ++i) args += std::string(argv[i]) + "\n";
    if (!p::write_text(exe + ".args", args)) return 2;
    bool gate = false;
    for (int i = 0; i < 600 && !gate; ++i) { gate = p::exists(exe + ".gate"); if (!gate) p::sleep_ns(100'000'000); }
    return p::write_text(exe + ".args", args + (gate ? "released\n" : "unreleased\n")) ? 0 : 2;
}
