#include "bench.hpp"
#include "catalog.hpp"
#include "jage/sequencer/render.hpp"
#include "jage/sequencer/document.hpp"
#include "jage/sequencer/evaluator.hpp"

#include <map>
#include <memory>
#include <span>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"

namespace jage::sequencer {
namespace {

using Text = std::string_view;
RenderStills renderer = nullptr;
detail::BenchCommand benchmark = nullptr;

int fail(Text message, int code = 3) {
    core::emit(core::Severity::Error, "sequencer", message);
    return code;
}

struct Files {
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::vector<std::string> paths;
    std::map<std::uint64_t, std::string> sources;
    std::string error;
    bool project = false;

    bool collect(const std::string& path) {
        std::string full;
        if (!root->inside(path, full, error)) return false;
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory_beneath(full, root->resolved(), entries)) {
            error = "cannot list " + full;
            return false;
        }
        for (const auto& entry : entries) {
            if (entry.link) continue;
            const auto part = platform::join(path, entry.name);
            if (entry.directory) {
                if (!collect(part)) return false;
            } else if (part.ends_with(".sequence.json")) paths.push_back(part);
        }
        return true;
    }

    bool open(const std::string& path, bool directory) {
        std::string folder = directory ? path : std::string(platform::parent_path(path));
        if (!directory) {
            std::string part(platform::file_name(path));
            for (std::string probe = folder; !probe.empty();) {
                if (platform::file_name(probe) == "assets") {
                    const std::string owner(platform::parent_path(probe));
                    if (platform::exists(platform::join(owner, "project.json")) || platform::exists(platform::join(owner, "assets.manifest.json"))) {
                        folder = owner;
                        part = path.substr(folder.size() + (folder.ends_with('/') ? 0 : 1));
                        project = true;
                        break;
                    }
                }
                const std::string parent(platform::parent_path(probe));
                if (parent == probe) break;
                probe = parent;
            }
            paths.push_back(part);
        } else project = true;
        root = std::make_shared<platform::ResolvedRoot>(folder);
        if (!project) return true;
        if (directory && !collect("assets")) return false;
        std::string manifest_file;
        if (!assets::manifest_file(*root, manifest_file, error)) return false;
        assets::Manifest manifest;
        if (!manifest.load(manifest_file)) {
            error = "cannot read " + manifest_file;
            return false;
        }
        error = assets::duplicate_manifest_id(manifest.entries());
        if (!error.empty()) return false;
        for (const auto& entry : manifest.entries()) {
            if (entry.missing) continue;
            sources.emplace(entry.id.value, entry.path);
            for (const auto& sub : entry.subassets) sources.emplace(sub.id.value, entry.path);
            for (const auto& alias : entry.aliases) sources.emplace(alias.id.value, entry.path);
        }
        return true;
    }

    std::string resolve(std::uint64_t id) const {
        const auto it = sources.find(id);
        std::string full, why;
        if (it == sources.end() || !assets::project_file(*root, it->second, full, why) || !platform::is_regular_file(full)) return {};
        return full;
    }
};

void info(const Document& doc, bool json) {
    if (json) {
        core::json::Array issues;
        for (const auto& issue : doc.issues) issues.emplace_back(issue);
        core::json::Object result{{"version", kDocumentVersion}, {"duration_ns", doc.duration_ns()},
                                  {"frame_rate", *doc.root.find("frame_rate")}, {"tracks", static_cast<std::int64_t>(doc.tracks.size())},
                                  {"issues", std::move(issues)}};
        core::command_result(core::json::write_line(std::move(result)));
    } else {
        core::command_result("sequence version " + std::to_string(kDocumentVersion) + ", " + std::to_string(doc.duration_ns()) +
                             " ns, " + std::to_string(doc.root.find("frame_rate")->as_int()) + " fps, " +
                             std::to_string(doc.tracks.size()) + " tracks, " + std::to_string(doc.issues.size()) + " issues\n");
        for (const auto& issue : doc.issues) core::emit(core::Severity::Warning, "sequencer", issue);
    }
}

}  // namespace

void detail::set_bench(BenchCommand command) noexcept { benchmark = command; }
void set_still_renderer(RenderStills render) noexcept { renderer = render; }

int document_command(std::span<const Text> args) {
    if (args.empty()) {
        core::command_result(core::usage_text(*core::find_command("sequence")));
        return 2;
    }
    if (args[0] == "bench") return benchmark ? benchmark(args.subspan(1)) : fail("Sequence bench requires a presentation profile");
    if (args[0] == "render") return renderer ? renderer(args.subspan(1)) : fail("Sequence stills require the editor profile");
    if (args[0] == "tracks" || args[0] == "actions") return catalog_command(args);
    constexpr auto usage = "expected info <file> [--json], validate <project|file> or migrate <project|file> [--dry-run]";
    if (args.size() < 2 || args.size() > 3 || args[1].empty() || args[1].starts_with("--")) return fail(usage, 2);
    const bool show = args[0] == "info", migrate = args[0] == "migrate";
    if (!show && !migrate && args[0] != "validate") return fail(usage, 2);
    const bool json = args.size() == 3 && show && args[2] == "--json";
    const bool dry = args.size() == 3 && migrate && args[2] == "--dry-run";
    if (args.size() == 3 && !json && !dry) return fail(usage, 2);
    const auto path = platform::absolute_path(args[1]);
    const bool directory = platform::is_directory(path);
    if ((show && directory) || (!directory && !path.ends_with(".sequence.json"))) return fail(usage, 2);
    if (std::string error; migrate && !dry && directory && !platform::check_project_engine_pin(path, "sequence migrate", error)) return fail(error);
    Files files;
    if (!files.open(path, directory)) return fail(files.error);
    ResolveAsset resolve;
    if (files.project) resolve = [&](std::uint64_t id) { return files.resolve(id); };
    editor::FilePlan plan("Migrate sequences");
    std::size_t changed = 0;
    bool valid = true;
    for (const auto& relative : files.paths) {
        std::string full, bytes, error;
        Document doc;
        if (!files.root->inside(relative, full, error) || !platform::is_regular_file(full) || !read_source(full, bytes, error) ||
            !load_document(bytes, full, doc, error, resolve)) {
            core::emit(core::Severity::Error, "sequencer", error.empty() ? relative + ": cannot read sequence" : error);
            valid = false;
            continue;
        }
        if (show) { info(doc, json); return 0; }
        auto issues = doc.issues;
        for (auto& issue : action_issues(doc)) issues.push_back(relative + ": " + std::move(issue));
        for (const auto& issue : issues) core::emit(core::Severity::Error, "sequencer", issue);
        valid = valid && issues.empty();
        if (migrate && valid) {
            auto saved = write_document(doc);
            if (saved != bytes) {
                ++changed;
                if (dry) core::command_result(relative + "\n");
                else plan.write(relative, std::move(saved), core::content_hash(bytes));
            }
        }
    }
    if (!valid) return 3;
    if (changed && !dry) {
        editor::FileTransactionHost host;
        host.root = files.root;
        if (!host.root->inside(platform::join("cache", editor::KeptStore::kFolder), host.kept, files.error)) return fail(files.error);
        editor::FileResult result;
        if (!editor::FileTransaction::apply(host, plan, result)) return fail(result.text());
    }
    core::command_result(std::to_string(files.paths.size()) + " sequences checked, " + std::to_string(changed) + (dry ? " would change\n" : " changed\n"));
    return 0;
}

JAGE_COMMAND("sequence", "sequencer", "Inspect, validate, migrate, measure or render sequence documents",
             "info <file> [--json] | validate <project|file> | migrate <project|file> [--dry-run] | tracks | actions [--project <dir>] | bench [--profile deck] | "
             "render <project> --sequence <asset> [--scene <name>] [--director <entity>] --at <s,s,...> [--size WxH] [--profile <name>] --out <dir>", &document_command, Runs,
             {.values = "profile scene director at size", .paths = "project sequence out", .flags = "json dry-run"});

}  // namespace jage::sequencer
