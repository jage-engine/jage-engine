// A stand-in for an installed engine's jage in the engine update tests: answers as its share/jage/standin.cfg says and logs each call with its environment.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "jage/build/engine_parts.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/entry.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace b = jage::build;
namespace p = jage::platform;

namespace {
std::string joined(const std::vector<std::string>& list, const char* separator) {
    std::string s;
    for (const std::string& x : list) s += (s.empty() ? "" : separator) + x;
    return s;
}

// the key=value lines of a stand-in's configuration file
std::map<std::string, std::string> read_cfg(const std::string& file) {
    std::map<std::string, std::string> cfg;
    std::string text;
    if (!p::read_text(file, text)) return cfg;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = std::min(text.find('\n', start), text.size());
        const std::string line = text.substr(start, end - start);
        if (const std::size_t eq = line.find('='); eq != std::string::npos) cfg[line.substr(0, eq)] = line.substr(eq + 1);
        start = end + 1;
    }
    return cfg;
}

// program= and record= of bin/standin-forward.cfg: notes AUTH-PRESENT when <bin>/../../../auth exists, then becomes the program
int forward(std::map<std::string, std::string>& cfg, char** argv) {
    if (!cfg["record"].empty() && p::exists(p::join(p::executable_directory(), "../../../auth"))) {
        p::AppendFile record;
        if (record.open(cfg["record"])) (void)record.write("AUTH-PRESENT\n");
    }
#if defined(_WIN32)
    (void)argv;
#else
    argv[0] = cfg["program"].data();
    ::execv(cfg["program"].c_str(), argv);
#endif
    std::fprintf(stderr, "standin: cannot start %s\n", cfg["program"].c_str());
    return 127;
}
}  // namespace

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (std::map<std::string, std::string> f = read_cfg(p::join(p::executable_directory(), "standin-forward.cfg")); !f.empty()) return forward(f, argv);
    bool confined = false;
    if (std::string why; !p::adopt_confinement(confined, why)) { std::fprintf(stderr, "standin: %s\n", why.c_str()); return 126; }
    const std::string root = jage::build::engine_root_directory();
    std::map<std::string, std::string> cfg = read_cfg(p::join(root, "share/jage/standin.cfg"));
    const std::vector<std::string> args(argv + 1, argv + argc);
    std::string home, batch;
    (void)p::get_env("JAGE_EXPORT_HOME", home);
    (void)p::get_env("JAGE_BATCH", batch);
    if (!cfg["log"].empty()) {
        std::string line;
        for (const std::string& a : args) line += (line.empty() ? "" : " ") + a;
        p::AppendFile log;
        if (log.open(cfg["log"])) (void)log.write(line + " | home=" + home + " batch=" + batch + "\n");
    }
    const auto arg = [&](std::size_t i) { return i < args.size() ? args[i] : std::string(); };
    if (arg(0) == "root") { std::printf("%s\n", root.c_str()); return 0; }
    // each argument as it arrived (UTF-8 on every system), a line on stderr and the exit code the second names: what a launcher passes on
    if (arg(0) == "args") {
        const std::vector<std::string> all = p::process_arguments();
        for (std::size_t i = 1; i < all.size(); ++i) std::printf("[%s]", all[i].c_str());
        std::printf("\n");
        std::fprintf(stderr, "[stderr %s]\n", arg(1).c_str());
        return std::atoi(arg(1).c_str());
    }
    // the program name it was given: a launcher on macOS and Linux keeps its caller's
    if (arg(0) == "argv0") { std::printf("%s\n", argc > 0 ? argv[0] : ""); return 0; }
    // its process id, then it waits for a line on stdin: whether a launcher is this process or its parent
    if (arg(0) == "pid-wait") {
        std::printf("%u\n", static_cast<unsigned>(p::current_process_id()));
        std::fflush(stdout);
        char line[16];
        (void)std::fgets(line, sizeof line, stdin);
        return 0;
    }
    // the file JAGE_TOOL_PINS names as this program's place lets it read the variable
    if (arg(0) == "tool-pins") { std::printf("%s\n", b::test_tool_pins().c_str()); return 0; }
    // what the commands verify, part list, part install and part remove say of the engine this program lies in: own-parts [<commit> [<archive>]], with an archive no remove
    if (arg(0) == "own-parts") {
        b::InstalledEngine x;
        b::EnginePartResult r;
        std::vector<std::string> mismatches;
        std::string error;
        bool packaged = false;
        const bool verifies = b::verify_running_engine(x, mismatches, packaged, error);
        std::printf("verifies=%d packaged=%d mismatches=%zu error=%s\n", verifies ? 1 : 0, packaged ? 1 : 0, mismatches.size(), error.c_str());
        error.clear();
        const bool found = b::find_engine({}, {}, x, error);
        std::printf("found=%d commit=%s", found ? 1 : 0, x.manifest.engine_commit.c_str());
        for (const b::EnginePart& e : b::engine_parts(x)) std::printf(" %s=%d", e.name.c_str(), e.installed ? 1 : 0);
        b::EnginePartOptions o;
        o.part = "dotnet";
        o.commit = arg(1);
        o.archive = arg(2);
        error.clear();
        const bool installed = b::install_engine_part(o, r, error);
        std::printf("\ninstall=%d %s\n", installed ? 1 : 0, error.c_str());
        if (!o.archive.empty()) return 0;
        error.clear();
        const bool removed = b::remove_engine_part({}, {}, "dotnet", r, error);
        std::printf("remove=%d %s\n", removed ? 1 : 0, error.c_str());
        return 0;
    }
    // each part asked for in turn through the hook a command uses, the diagnostic lines and the answers in their order
    if (arg(0) == "need") {
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { std::printf("%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data()); }, nullptr);
        jage::core::set_engine_part_provider({&b::running_engine_lacks, &b::fetch_part_for_command});
        for (std::size_t i = 1; i < args.size(); ++i) {
            std::string error;
            const bool came = jage::core::fetch_engine_part(args[i], error);
            std::printf("fetched=%d error=%s\n", came ? 1 : 0, error.c_str());
        }
        return 0;
    }
    // the root and the executable's folder, then again after a line on stdin: what a running engine sees after a switch
    if (arg(0) == "root-twice") {
        std::printf("%s|%s\n", root.c_str(), p::executable_directory().c_str());
        std::fflush(stdout);
        char line[16];
        (void)std::fgets(line, sizeof line, stdin);
        std::printf("%s|%s\n", b::engine_root_directory().c_str(), p::executable_directory().c_str());
        return 0;
    }
    // the update run by this engine itself: update <home> <access file> <keep>
    if (arg(0) == "update") {
        b::EngineUpdateOptions o;
        o.home = arg(1);
        o.keep = static_cast<std::uint32_t>(std::max(1, std::atoi(arg(3).c_str())));
        b::FeedSource source;
        b::EngineUpdateResult r;
        std::string error;
        bool ok = b::feed_source_from_access(arg(2), {}, source, error);
        if (ok) {
            o.sources.push_back(source);
            ok = b::update_engine(o, r, error);
        }
        std::printf("updated=%d removed=%s warnings=%s error=%s\n", r.updated ? 1 : 0, joined(r.removed, ",").c_str(), joined(r.warnings, "|").c_str(), error.c_str());
        return ok ? 0 : 1;
    }
    if (cfg["mode"] == "dead") { std::printf("stand-in that does not start\n"); return 3; }
    if (arg(0) == "version") { std::printf("JAGE Engine 0.0.0-dev+%s (editor profile)\n", cfg["commit"].c_str()); return 0; }
    if (arg(0) == "contract") {
        if (cfg["mode"] == "old") { std::printf("usage: jage <command>\n"); return 2; }
        const std::string& commit = cfg["answer_commit"].empty() ? cfg["commit"] : cfg["answer_commit"];
        // progress=1: export install takes --progress (contract 1.4)
        std::string features = cfg["needs"].empty() ? "" : "\"module.needs\"";
        if (cfg["progress"] == "1") features += std::string(features.empty() ? "" : ", ") + "\"export.install.progress\"";
        std::printf("{\"contract\": {\"major\": %s, \"minor\": 0}, \"engine\": {\"version\": \"0.0.0-dev\", \"commit\": \"%s\"}, \"features\": [%s]}\n",
                    cfg["major"].empty() ? "1" : cfg["major"].c_str(), commit.c_str(), features.c_str());
        return 0;
    }
    // needs=<platform>:<id>:<version>:<folder>,... as jage engine module needs --json prints them
    if (arg(0) == "engine" && arg(1) == "module" && arg(2) == "needs" && !cfg["needs"].empty()) {
        std::string rows;
        std::size_t start = 0;
        const std::string& list = cfg["needs"];
        while (start < list.size()) {
            const std::size_t end = std::min(list.find(',', start), list.size());
            std::vector<std::string> f;
            std::size_t at = start;
            for (int i = 0; i < 3; ++i) {
                const std::size_t colon = list.find(':', at);
                f.push_back(list.substr(at, colon - at));
                at = colon + 1;
            }
            f.push_back(list.substr(at, end - at));
            rows += std::string(rows.empty() ? "" : ", ") + "{\"platform\": \"" + f[0] + "\", \"id\": \"" + f[1] + "\", \"version\": \"" + f[2] + "\", \"folder\": \"" + f[3] + "\"}";
            start = end + 1;
        }
        std::printf("{\"commit\": \"%s\", \"parts\": [%s]}\n", cfg["commit"].c_str(), rows.c_str());
        return 0;
    }
    if (arg(0) == "export" && arg(1) == "available") {
        std::string rows;
        std::size_t start = 0;
        const std::string& list = cfg["available"];
        while (start < list.size()) {
            const std::size_t end = std::min(list.find(',', start), list.size());
            rows += std::string(rows.empty() ? "" : ", ") + "{\"platform\": \"" + list.substr(start, end - start) + "\", \"state\": \"available\"}";
            start = end + 1;
        }
        std::printf("{\"engine\": \"0.0.0-dev+%s\", \"platforms\": [%s], \"problems\": []}\n", cfg["commit"].c_str(), rows.c_str());
        return 0;
    }
    if (arg(0) == "export" && arg(1) == "install" && !arg(2).empty() && args.back() == "--progress") {
        // its step records, then the answer as the last record; held=<file>: the download step waits until that file exists
        std::printf("{\"progress\":{\"step\":\"download %s\",\"done\":1,\"total\":3}}\n", arg(2).c_str());
        std::fflush(stdout);
        if (!cfg["held"].empty())
            for (int i = 0; i < 300 && !p::exists(cfg["held"]); ++i) p::sleep_ns(100'000'000);
        if (arg(2) == cfg["fail"]) { std::printf("{\"ok\":false,\"error\":\"export install failed: %s\",\"seconds\":0}\n", cfg["why"].c_str()); return 1; }
        const std::string folder = p::join(p::join(home, cfg["commit"]), arg(2));
        if (!p::create_directories(folder) || !p::write_text(p::join(folder, "runtime.json"), "{}\n")) return 1;
        std::printf("{\"progress\":{\"step\":\"unpack %s\",\"done\":3,\"total\":3}}\n", arg(2).c_str());
        std::string escaped;
        for (const char c : folder) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        std::printf("{\"ok\":true,\"result\":{\"platform\":\"%s\",\"folder\":\"%s\"},\"seconds\":0}\n", arg(2).c_str(), escaped.c_str());
        return 0;
    }
    if (arg(0) == "export" && arg(1) == "install" && !arg(2).empty()) {
        if (arg(2) == cfg["fail"]) { std::printf("export install failed: %s\n", cfg["why"].c_str()); return 1; }
        const std::string folder = p::join(p::join(home, cfg["commit"]), arg(2));
        if (!p::create_directories(folder) || !p::write_text(p::join(folder, "runtime.json"), "{}\n")) { std::printf("export install failed: cannot write %s\n", folder.c_str()); return 1; }
        std::string escaped;
        for (const char c : folder) escaped += c == '\\' ? std::string("\\\\") : std::string(1, c);
        std::printf("{\"platform\": \"%s\", \"commit\": \"%s\", \"bytes\": 3, \"folder\": \"%s\"}\n", arg(2).c_str(), cfg["commit"].c_str(), escaped.c_str());
        return 0;
    }
    std::printf("usage: jage <command>\n");
    return 2;
}
