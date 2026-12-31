// Stand-in code editor: writes <program>.args, one a line, <program>.argv, a zero behind each, and <program>.folder, then holds until
// <program>.gate exists (60 s at most) and notes which. With <program>.fail it ends at once with 7, with <program>.terminal it is a terminal.
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace p = jage::platform;

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    std::string exe = p::executable_path();
    if (exe.ends_with(".exe")) exe.resize(exe.size() - 4);
    std::string args, list;
    for (int i = 1; i < argc; ++i) {
        args += std::string(argv[i]) + "\n";
        list += argv[i];
        list += '\0';
    }
    if (!p::write_text(exe + ".folder", p::current_directory()) || !p::write_text(exe + ".argv", list) || !p::write_text(exe + ".args", args)) return 2;
    if (p::exists(exe + ".fail")) return 7;
    if (p::exists(exe + ".terminal")) {
        int at = 1;  // the command stands behind its own options
        while (at < argc && argv[at][0] == '-') ++at;
        if (at >= argc) return 2;
        const std::vector<std::string_view> rest(argv + at + 1, argv + argc);
        int code = 2;
        return p::run_in_place(p::ProgramClass::Engine, argv[at], rest, code) ? code : 2;
    }
    bool gate = false;
    for (int i = 0; i < 600 && !gate; ++i) { gate = p::exists(exe + ".gate"); if (!gate) p::sleep_ns(100'000'000); }
    return p::write_text(exe + ".args", args + (gate ? "released\n" : "unreleased\n")) ? 0 : 2;
}
