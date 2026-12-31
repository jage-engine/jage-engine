// Links jage::packages alone, as a launcher does, and calls every engine operation once in an empty home: a reference into the builder fails the link.
#include <cstdio>
#include <string>
#include <vector>

#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace b = jage::build;
namespace p = jage::platform;

int main() {
    const p::ScopedTempDir scratch("packages-link", false);
    const std::string& home = scratch.path();
    std::vector<b::InstalledEngine> engines;
    std::vector<std::string> problems;
    std::string error;
    int failures = 0;
    const auto expect = [&](bool ok, const char* what) {
        std::printf("%s: %s\n", what, ok ? "as expected" : "unexpected");
        failures += ok ? 0 : 1;
    };
    expect(b::list_engines(home, engines, problems, error) && engines.empty(), "list_engines");
    b::EngineInstallOptions io;
    io.home = home;
    io.from = p::join(home, "none.jageexport");
    b::InstalledEngine x;
    expect(!b::install_engine(io, x, error), "install_engine");
    expect(!b::use_engine(home, "a1b2c3d4e5f6", x, error), "use_engine");
    bool was_current = false;
    expect(!b::remove_engine(home, "a1b2c3d4e5f6", was_current, error), "remove_engine");
    b::EngineUpdateOptions uo;
    uo.home = home;
    b::EngineUpdateResult ur;
    expect(!b::update_engine(uo, ur, error), "update_engine");
    b::EnginePackOptions po;
    po.root = p::join(home, "no-engine");
    po.out = p::join(home, "out.jageexport");
    b::ExportPackResult pr;
    expect(!b::pack_engine(po, pr, error), "pack_engine");
    b::FeedSource source;
    source.location = p::join(home, "no-feed");
    struct Steps final : b::ProgressSink {
        int reports = 0;
        bool report(std::string_view, std::uint64_t, std::uint64_t) override { ++reports; return true; }
    } steps;
    expect(!b::install_engine_from_feed(home, source, b::EngineInstallOptions{}, x, error, &steps) && steps.reports == 1, "install_engine_from_feed");
    x.manifest.engine_commit = "a1b2c3d4e5f6";
    const jage::core::json::Value object = b::engine_json(x);
    const jage::core::json::Value* commit = object.find("commit");
    expect(commit != nullptr && commit->as_string() == "a1b2c3d4e5f6", "engine_json");
    (void)p::remove_directory(home);
    return failures == 0 ? 0 : 1;
}
