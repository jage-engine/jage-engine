// Stand-in for `jage build --platform ios --install --launch` of Build & Run: the arguments appended to JAGE_STANDIN_IOS_BUILD_ARGS, the build replaced by a bundle
// folder of its own, then the iOS exporter's own --install and --launch with the progress records of jage build (manual 28, "Devices and Build & Run").
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/exporter.hpp"
#include "jage/core/json.hpp"
#include "jage/core/progress.hpp"
#include "jage/platform/file.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    const std::vector<std::string_view> args(argv + 1, argv + argc);
    std::string line;
    for (const std::string_view a : args) line += (line.empty() ? "" : " ") + std::string(a);
    if (std::string file; p::get_env("JAGE_STANDIN_IOS_BUILD_ARGS", file)) {
        p::AppendFile log;
        if (log.open(file)) (void)log.write(line + "\n");
    }
    jage::core::Progress progress(jage::core::Progress::progress_requested(args));
    const b::Exporter* ios = b::find_exporter("ios");
    if (args.size() < 2 || args[0] != "build" || ios == nullptr) return progress.refuse("the stand-in takes build <project> --platform ios with this program's iOS exporter", 2);
    b::BuildOptions o;
    o.project = std::string(args[1]);
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--platform" && i + 1 < args.size()) o.platform = std::string(args[++i]);
        else if (a == "--out" && i + 1 < args.size()) o.out = std::string(args[++i]);
        else if (a.starts_with("--"))
            for (const b::ExporterOption& eo : ios->options())
                if (a.substr(2) == eo.name) o.exporter_options.emplace_back(std::string(eo.name), eo.value.empty() ? std::string("on") : i + 1 < args.size() ? std::string(args[++i]) : std::string());
    }
    if (o.platform != "ios" || o.out.empty()) return progress.refuse("the stand-in builds --platform ios into --out only");
    // the exporter's own checks before a build, the device's among them
    static const j::Value runtime(j::Object{{"platform", j::Value("ios")}});
    std::string error;
    const std::unique_ptr<b::ExportJob> job = ios->start(b::ExportInput{&o, o.project, o.out, {}, &runtime});
    if (!job->check_options(error)) return progress.refuse("build failed: " + error, 1, b::first_device_json(job->chosen_device()));
    // the bundle a device build makes, unsigned: the deploy checks no profile
    b::BuildResult r;
    r.app = p::join(o.out, "Stand-in.app");
    r.device = job->chosen_device();
    r.report.emplace_back("ios_bundle_id", j::Value("de.silentfuture.standin"));
    if (!p::create_directories(r.app) || !p::write_text(p::join(r.app, "Info.plist"), "stand-in")) return progress.refuse("cannot write " + r.app);
    (void)progress.step("build done", 1, 0);
    o.launch_echo = [&progress](std::string_view text, bool app) { (void)progress.output(text, app ? "device" : "build"); };
    j::Object report;
    int code = 0;
    if (!ios->launch(o, r, true, report, code, error)) return progress.refuse("launch failed: " + error);
    return progress.succeed(j::Value(j::Object{{"platform", j::Value("ios")}, {"out", j::Value(o.out)}, {"launch", j::Value(std::move(report))}}), code);
}
