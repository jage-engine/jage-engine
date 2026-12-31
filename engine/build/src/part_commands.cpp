// jage engine part: list, install and remove the parts of an installed engine (manual 01, "Engine parts"); the MCP tool cli.engine is its twin.
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "jage/build/engine_parts.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/progress.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

struct PartArgs {
    std::vector<std::string> names;
    std::string commit, from, token_file, pin, access_file;
    bool json = false;
};

int usage() {
    std::fputs(core::usage_text(*core::find_command("engine")).c_str(), stdout);
    return 2;
}

bool read_args(std::span<const std::string_view> args, bool feed, PartArgs& out) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--commit" && v) out.commit = std::string(args[++i]);
        else if (feed && a == "--from" && v) out.from = std::string(args[++i]);
        else if (feed && a == "--token-file" && v) out.token_file = std::string(args[++i]);
        else if (feed && a == "--pin" && v) out.pin = std::string(args[++i]);
        else if (feed && a == "--access-file" && v) out.access_file = std::string(args[++i]);
        else if (a == "--json") out.json = true;
        else if (feed && a == "--progress") continue;
        else if (!a.starts_with("--")) out.names.emplace_back(a);
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return false; }
    }
    if (!out.access_file.empty() && !(out.from + out.token_file + out.pin).empty()) { std::printf("--access-file names the feed, the token and the pin itself\n"); return false; }
    if (out.from.empty() && !(out.token_file + out.pin).empty()) { std::printf("--token-file and --pin go with --from <url> of a feed service\n"); return false; }
    return true;
}

std::string line(const EnginePart& p) {
    return p.name + ": " + std::string(engine_part_purpose(p.name)) + ", " + (p.installed ? "installed" + (p.bytes != 0 ? ", " + download_size(p.bytes) : std::string()) : "not installed, " + download_size(p.download) + " to download");
}

int list(const PartArgs& a) {
    std::string error;
    InstalledEngine x;
    if (!find_engine({}, a.commit, x, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (a.json) {
        std::printf("%s", core::json::write(engine_json(x)).c_str());
        return 0;
    }
    const std::vector<EnginePart> parts = engine_parts(x);
    std::printf("the engine of commit %s in %s\n", x.manifest.engine_commit.c_str(), x.folder.c_str());
    for (const EnginePart& p : parts) std::printf("  %s\n", line(p).c_str());
    if (parts.empty()) std::printf("  one package, no parts to fetch\n");
    return 0;
}

int install(const PartArgs& a, std::span<const std::string_view> args) {
    core::Progress progress(core::Progress::progress_requested(args));
    ProgressRecords sink(progress);
    EnginePartOptions o;
    o.commit = a.commit;
    o.progress = progress.on() ? &sink : nullptr;
    std::string error;
    const auto refuse = [&](const std::string& why) {
        if (progress.on()) return progress.refuse("engine part install failed: " + why);
        std::printf("engine part install failed: %s\n", why.c_str());
        return 1;
    };
    if (!a.access_file.empty()) {
        // the engine keeps it for the parts it fetches later
        FeedSource source;
        if (!feed_source_from_access(a.access_file, {}, source, error)) return refuse(error);
        o.sources.push_back(std::move(source));
        o.remember = true;
    } else if ((platform::exists(a.from) && !platform::is_directory(a.from)) || export_archive_name(a.from)) o.archive = a.from;
    else if (!a.from.empty()) {
        FeedSource source;
        if (!resolve_feed({}, a.from, a.token_file, a.pin, source, error)) return refuse(error);
        o.sources.push_back(std::move(source));
    }
    Array rows;
    EnginePartResult r;
    for (const std::string& name : a.names) {
        o.part = name;
        if (!install_engine_part(o, r, error)) return refuse(error);
        rows.emplace_back(Object{{"name", Value(r.part.name)}, {"from", Value(r.from)}});
        if (!a.json && !progress.on()) std::printf("%s%s\n", line(r.part).c_str(), r.from.empty() ? ", it was there" : (", from " + r.from).c_str());
    }
    if (a.json || progress.on()) {
        Value v = engine_json(r.engine);
        v.as_object().emplace_back("fetched", Value(std::move(rows)));
        if (progress.on()) return progress.succeed(v);
        std::printf("%s", core::json::write(v).c_str());
    }
    return 0;
}

int remove(const PartArgs& a) {
    EnginePartResult r;
    std::string error;
    for (const std::string& name : a.names) {
        if (!remove_engine_part({}, a.commit, name, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!a.json) std::printf("removed the part %s, %s\n", name.c_str(), download_size(r.part.bytes).c_str());
    }
    if (a.json) std::printf("%s", core::json::write(engine_json(r.engine)).c_str());
    return 0;
}

}  // namespace

int cmd_engine_part(std::span<const std::string_view> args) {
    if (args.empty()) return usage();
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    PartArgs a;
    if (sub != "list" && sub != "install" && sub != "remove") return usage();
    if (!read_args(rest, sub == "install", a)) return 2;
    if ((sub == "list") != a.names.empty()) return usage();
    return sub == "list" ? list(a) : sub == "install" ? install(a, rest) : remove(a);
}

}  // namespace jage::build
