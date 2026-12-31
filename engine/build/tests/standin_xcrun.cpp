// Stand-in Xcode of the iOS tests at <DEVELOPER_DIR>/usr/bin/xcrun, which macOS's xcrun, xcodebuild and xcode-select shims run: devicectl, xcodebuild's answers from
// the folder JAGE_STANDIN_XCRUN_FIXTURES, the Metal toolchain's name; each call appended as "<pid> <arguments>" to JAGE_STANDIN_XCRUN_CALLS (manual 28, "Tests").
#include <cstdio>
#include <string>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace p = jage::platform;

namespace {

std::string env(const char* name) {
    std::string v;
    return p::get_env(name, v) ? v : std::string();
}

bool starts(const std::vector<std::string>& args, std::initializer_list<const char*> words) {
    if (args.size() < words.size()) return false;
    std::size_t i = 0;
    for (const char* w : words) if (args[i++] != w) return false;
    return true;
}

std::string value_of(const std::vector<std::string>& args, std::string_view option) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == option && i + 1 < args.size()) return args[i + 1];
        if (args[i].starts_with(std::string(option) + "=")) return args[i].substr(option.size() + 1);
    }
    return {};
}

void wait_long() {
    for (int i = 0; i < 1200; ++i) p::sleep_ns(100'000'000);
}

}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    const std::vector<std::string> args(argv + 1, argv + argc);
    std::string line = std::to_string(p::current_process_id());
    for (const std::string& a : args) line += " " + a;
    if (const std::string calls = env("JAGE_STANDIN_XCRUN_CALLS"); !calls.empty()) {
        p::AppendFile log;
        if (log.open(calls)) (void)log.write(line + "\n");
    }
    const std::string scenario = env("JAGE_STANDIN_XCRUN_SCENARIO"), fixtures = env("JAGE_STANDIN_XCRUN_FIXTURES");
    const auto answer = [&](const char* file) {
        std::string text;
        if (!p::read_text(p::join(fixtures, file), text)) {
            std::fprintf(stderr, "standin xcrun: no %s in JAGE_STANDIN_XCRUN_FIXTURES\n", file);
            return 1;
        }
        std::fwrite(text.data(), 1, text.size(), stdout);
        return 0;
    };
    if (args.size() == 2 && args[0] == "xcodebuild" && args[1] == "-version") return answer("xcodebuild-version.txt");
    if (args.size() == 2 && args[0] == "xcodebuild" && args[1] == "-checkFirstLaunchStatus") return 0;
    if (args.size() == 3 && args[0] == "xcodebuild" && args[1] == "-showsdks" && args[2] == "-json") return answer("showsdks.json");
    // the Metal compiler's name is this program, which answers its --version
    if (args.size() == 2 && args[0] == "-f" && args[1] == "metal") {
        std::printf("%s\n", p::executable_path().c_str());
        return 0;
    }
    if (args.size() == 1 && args[0] == "--version") {
        std::printf("Apple metal version 32023.850 (stand-in)\n");
        return 0;
    }
    if (starts(args, {"devicectl", "list", "devices"})) {
        std::string text;
        if (!p::read_text(p::join(fixtures, env("JAGE_STANDIN_XCRUN_DEVICES")), text)) {
            std::fprintf(stderr, "standin xcrun: no device list JAGE_STANDIN_XCRUN_DEVICES in JAGE_STANDIN_XCRUN_FIXTURES\n");
            return 1;
        }
        const std::string out = value_of(args, "--json-output");
        if (out == "-") std::fwrite(text.data(), 1, text.size(), stdout);
        else if (out.empty() || !p::write_text(out, text)) return 1;
        return 0;
    }
    if (starts(args, {"devicectl", "device", "install", "app"})) {
        std::printf("App installed:\n  bundleID: stand-in\n");
        return 0;
    }
    if (starts(args, {"devicectl", "device", "process", "launch"})) {
        std::printf("Launched application with stand-in bundle identifier.\nline of the app on the stand-in device\n");
        std::fflush(stdout);
        if (scenario == "launch-hangs") {
            wait_long();
            return 0;
        }
        std::printf("platform: jage_ios_main returned 0 (launch %s)\n", env("DEVICECTL_CHILD_JAGE_LAUNCH_NONCE").c_str());
        return 0;
    }
    std::fprintf(stderr, "standin xcrun: no answer to %s\n", line.c_str());
    return 9;
}
