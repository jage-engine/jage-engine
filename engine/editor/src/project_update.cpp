// Project engine status, staged migration update and patch cost prediction (manual 28).
#include "jage/editor/project_update.hpp"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "held_prefabs.hpp"
#include "project_migrations.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/packs.hpp"
#include "jage/build/patch.hpp"
#include "jage/core/command.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/project_json.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

struct StagingGuard {
    std::string dir;
    ~StagingGuard() {
        if (!dir.empty()) (void)platform::remove_directory(dir);
    }
};

// A dry run leaves the project as it was: the folders a compile makes below cache/ and the project files it writes go back.
struct DryRunGuard {
    explicit DryRunGuard(std::string project) : root(std::move(project)) {
        if (root.empty()) return;
        for (const char* folder : {"cache", "cache/code"})
            if (const std::string dir = platform::join(root, folder); platform::detail::entry_kind(dir) == platform::detail::EntryKind::Missing) made.push_back(dir);
        const std::string props = platform::join(root, "Directory.Build.props");
        kept.push_back({props, std::nullopt, platform::detail::entry_kind(props) != platform::detail::EntryKind::Missing});
        for (const char* folder : {"source", "tests"}) {
            const std::string dir = platform::join(root, folder);
            std::vector<platform::FileInfo> entries;
            const bool whole = platform::list_if_there(dir, entries);
            for (const platform::FileInfo& e : entries)
                if (!e.directory && e.name.ends_with(".csproj")) kept.push_back({platform::join(dir, e.name), std::nullopt, true});
            if (whole) folders.push_back(dir);  // else a project file nobody saw would pass for a new one
        }
        for (Kept& k : kept)
            if (std::string now; platform::read_text(k.file, now)) k.text = std::move(now);
    }
    ~DryRunGuard() {
        if (root.empty()) return;
        for (const std::string& dir : folders) {
            std::vector<platform::FileInfo> entries;
            if (!platform::list_directory(dir, entries)) continue;
            for (const platform::FileInfo& e : entries) {
                const std::string file = platform::join(dir, e.name);
                if (!e.directory && e.name.ends_with(".csproj") && std::ranges::find(kept, file, &Kept::file) == kept.end()) (void)platform::remove_file(file);
            }
        }
        for (const Kept& k : kept) {
            if (k.there && !k.text) continue;  // nobody knows what it held
            std::string now;
            const bool there = platform::read_text(k.file, now);
            if (!k.text) { if (there) (void)platform::remove_file(k.file); }
            else if (!there || now != *k.text) (void)platform::write_text(k.file, *k.text);
        }
        for (const std::string& dir : made) (void)platform::remove_directory(dir);
    }
    DryRunGuard(const DryRunGuard&) = delete;
    DryRunGuard& operator=(const DryRunGuard&) = delete;
    // The first project file that was there and did not read: a run could not put it back.
    [[nodiscard]] std::string unread() const {
        const auto k = std::ranges::find_if(kept, [](const Kept& f) { return f.there && !f.text; });
        return k != kept.end() ? k->file : std::string();
    }

    struct Kept {
        std::string file;
        std::optional<std::string> text;  // as the run found it
        bool there = false;               // when the run began
    };
    std::string root;
    std::vector<std::string> made, folders;
    std::vector<Kept> kept;
};

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string format_mib(std::uint64_t bytes) {
    char buf[64];
    const double mib = static_cast<double>(bytes) / 1048576.0;
    std::snprintf(buf, sizeof buf, "%.2f MiB (%" PRIu64 " B)", mib, bytes);
    return buf;
}

std::string pin_summary(const core::EnginePin& p) {
    if (!p.present) return "no engine named";
    return core::engine_pin_label(p) + (p.revision > 0 ? " (revision " + std::to_string(p.revision) + ")" : std::string());
}

void parse_csharp_findings(std::string_view log, std::string_view fallback_error, std::vector<ProjectCSharpFinding>& out) {
    const auto scan = [&](std::string_view text) {
        std::size_t pos = 0;
        while (pos < text.size()) {
            const std::size_t nl = text.find('\n', pos);
            std::string_view line = nl == std::string_view::npos ? text.substr(pos) : text.substr(pos, nl - pos);
            pos = nl == std::string_view::npos ? text.size() : nl + 1;
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            const std::size_t err_pos = line.find(": error ");
            if (err_pos == std::string_view::npos) continue;
            ProjectCSharpFinding f;
            const std::string_view head = line.substr(0, err_pos);
            f.message = std::string(line.substr(err_pos + 2));
            const std::size_t open = head.rfind('(');
            const std::size_t close = head.rfind(')');
            if (open != std::string_view::npos && close != std::string_view::npos && close > open) {
                f.file = std::string(head.substr(0, open));
                const std::string_view inside = head.substr(open + 1, close - open - 1);
                const std::size_t comma = inside.find(',');
                const std::string num_str(comma == std::string_view::npos ? inside : inside.substr(0, comma));
                char* end = nullptr;
                const long long parsed = std::strtoll(num_str.c_str(), &end, 10);
                if (end != nullptr && *end == '\0' && parsed > 0) f.line = static_cast<std::int64_t>(parsed);
            } else {
                f.file = std::string(head);
            }
            out.push_back(std::move(f));
        }
    };
    scan(log);
    if (out.empty()) scan(fallback_error);
    if (out.empty()) {
        ProjectCSharpFinding f;
        f.message = std::string(fallback_error.empty() ? "C# build failed" : fallback_error);
        out.push_back(std::move(f));
    }
}

bool lookup_old_derivations(const core::EnginePin& old, std::string_view home, std::map<std::string, std::int64_t>& out,
                            std::string& unavailable_note) {
    out.clear();
    unavailable_note.clear();
    if (!old.present || core::engine_pin_names(old, core::version_name(), core::engine_key())) {
        out = build::current_derivation_versions();
        return true;
    }
    std::string eng_folder, full_commit;
    if (platform::find_pinned_engine(home, old, eng_folder, full_commit)) {
        build::EngineIdentityInfo info;
        std::string ignored;
        if (build::read_engine_identity(eng_folder, info, ignored) && !info.derivations.empty()) {
            out = std::move(info.derivations);
            return true;
        }
    }
    std::vector<build::FeedSource> sources;
    std::string ignored;
    if (build::read_feed_sources(home, sources, ignored)) {
        for (const build::FeedSource& src : sources) {
            build::FeedView view;
            if (!build::read_feed_view(home, src, {}, view, ignored, false)) continue;
            for (const build::FeedIndex& cls : view.classes) {
                for (const build::FeedEntry& e : cls.packages) {
                    if (e.kind != build::kKindEngine) continue;
                    if (!core::engine_pin_names(old, e.engine_version, e.engine_commit)) continue;
                    if (!e.derivations.empty()) {
                        out = e.derivations;
                        return true;
                    }
                    if (!src.location.starts_with("http://") && !src.location.starts_with("https://")) {
                        build::InstalledEngine inst;
                        std::vector<std::string> mismatches;
                        if (build::verify_engine_archive(platform::join(src.location, e.file), inst, mismatches, ignored) && !inst.manifest.derivations.empty()) {
                            out = std::move(inst.manifest.derivations);
                            return true;
                        }
                    }
                }
            }
        }
    }
    unavailable_note = "content prediction unavailable: engine " + core::engine_pin_label(old) + " is neither installed nor in a configured feed";
    return false;
}

bool content_ref_affected(const build::ContentRef& ref, std::string_view platform_name, const std::set<std::string>& changed) {
    if (changed.empty()) return false;
    const std::string lp = lower_ascii(ref.path);
    const std::string ext = lower_ascii(platform::extension(lp));
    if (lp.find("impostor") != std::string::npos && changed.contains("impostor")) return true;
    if (ext == ".glb" || ext == ".gltf" || ext == ".obj" || ext == ".fbx" || lp.find("/mesh") != std::string::npos) {
        return changed.contains("mesh") || changed.contains("model_importer");
    }
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".ktx2" || ext == ".dds" || ext == ".tga" || ext == ".webp" ||
        ext == ".exr" || ext == ".hdr" || ext == ".tif" || ext == ".tiff" || ext == ".jagetex" || lp.ends_with("derived.json") ||
        lp.find("texture") != std::string::npos) {
        if (changed.contains("texture") || changed.contains("texture_importer")) return true;
        if (changed.contains("astc") && (platform_name == "android" || platform_name == "ios" || lp.find("astc") != std::string::npos)) return true;
        if (changed.contains("etc2") && (platform_name == "android" || lp.find("etc2") != std::string::npos)) return true;
        return false;
    }
    if (ext == ".wav" || ext == ".ogg" || ext == ".flac" || ext == ".mp3" || ext == ".opus" || lp.find("audio") != std::string::npos) {
        return changed.contains("audio");
    }
    if (lp.ends_with(".clip.json") || ext == ".jageclip" || lp.find("/clip") != std::string::npos) {
        return changed.contains("clip");
    }
    if (ext == ".ttf" || ext == ".otf" || ext == ".ttc" || ext == ".woff" || ext == ".woff2" || lp.find("font") != std::string::npos) {
        return changed.contains("font") || changed.contains("glyph_pages");
    }
    if (lp.starts_with("cache/derived/") || lp.starts_with("derived/")) return true;
    return false;
}

bool is_player_binary_name(std::string_view name) {
    return name == "jage" || name == "jage.exe" || name == "jage-player" || name == "jage-player.exe";
}

// The program of a built game has the game's name: the largest file at the top of the build, or in an application's folder of programs, that the runtime has under no name of its own.
const build::ChunkedFile* game_program(const build::ChunkIndex& built, const build::ChunkIndex& runtime) {
    const build::ChunkedFile* program = nullptr;
    for (const build::ChunkedFile& f : built.files) {
        const std::string_view name = platform::file_name(f.path), folder = platform::parent_path(f.path);
        if (!folder.empty() && !folder.ends_with("/Contents/MacOS") && folder != "Contents/MacOS" && !folder.ends_with(".app")) continue;
        if (std::ranges::any_of(runtime.files, [&](const build::ChunkedFile& r) { return platform::file_name(r.path) == name; })) continue;
        if (program == nullptr || f.size > program->size) program = &f;
    }
    return program;
}

bool predict_platform_patch(const std::string& shipped_file, std::string_view platform_name, std::string_view home,
                            bool have_old_derivs, const std::set<std::string>& changed_kinds, std::string_view content_unavailable_note,
                            ProjectPatchPrediction& out, std::string& error) {
    out = ProjectPatchPrediction{};
    out.platform = std::string(platform_name);
    build::ChunkIndex shipped;
    if (!build::index_build(shipped_file, 0, shipped, error)) {
        error = shipped_file + ": " + error;
        return false;
    }
    build::Store store = build::Store::steam();
    if (const build::Exporter* exp = build::find_exporter(platform_name); exp != nullptr) store = exp->default_store();
    out.budget = store.patch_limit;

    std::string rt_dir, ignored;
    if (!build::find_runtime(build::engine_root_directory(), platform_name, rt_dir, ignored)) {
        build::InstalledExport ie;
        bool found = false;
        if (build::installed_runtime(home, platform_name, ie, found, ignored) && found) rt_dir = ie.runtime;
    }
    if (!rt_dir.empty()) {
        build::ChunkIndex raw_rt;
        std::string rt_err;
        if (build::index_build(rt_dir, shipped.chunk, raw_rt, rt_err)) {
            build::ChunkIndex base_rt;
            base_rt.chunk = shipped.chunk;
            base_rt.platform = std::string(platform_name);
            for (const build::ChunkedFile& f : shipped.files) {
                if (f.cls == "runtime") base_rt.files.push_back(f);
            }
            const build::ChunkedFile* fallback_bin = nullptr;
            for (const build::ChunkedFile& rf : raw_rt.files) {
                if (is_player_binary_name(platform::file_name(rf.path))) {
                    fallback_bin = &rf;
                    break;
                }
            }
            const build::ChunkedFile* program = game_program(base_rt, raw_rt);
            build::ChunkIndex next_rt;
            next_rt.chunk = shipped.chunk;
            next_rt.platform = std::string(platform_name);
            for (const build::ChunkedFile& bf : base_rt.files) {
                const build::ChunkedFile* match = nullptr;
                const std::string_view base_name = platform::file_name(bf.path);
                for (const build::ChunkedFile& rf : raw_rt.files) {
                    if (rf.path == bf.path || platform::file_name(rf.path) == base_name) {
                        match = &rf;
                        break;
                    }
                }
                if (match == nullptr && &bf == program) match = fallback_bin;
                if (match != nullptr) {
                    build::ChunkedFile aligned = *match;
                    aligned.path = bf.path;
                    aligned.cls = "runtime";
                    next_rt.files.push_back(std::move(aligned));
                }
            }
            std::sort(next_rt.files.begin(), next_rt.files.end(), [](const build::ChunkedFile& a, const build::ChunkedFile& b) { return a.path < b.path; });
            build::PatchReport pr;
            std::string est_err;
            if (build::estimate_patch(base_rt, next_rt, {}, store, pr, est_err)) {
                out.runtime_bytes = pr.runtime;
                out.runtime_available = true;
                for (const build::Budget& b : pr.budgets) {
                    if (b.name == "runtime" && b.limit > 0) out.budget = b.limit;
                }
            } else {
                out.notes.push_back("runtime prediction unavailable: " + est_err);
            }
        } else {
            out.notes.push_back("runtime prediction unavailable: " + rt_err);
        }
    } else {
        out.notes.push_back("runtime prediction unavailable: no " + std::string(platform_name) + " runtime installed");
    }

    if (have_old_derivs) {
        std::uint64_t bytes = 0;
        for (const build::ContentRef& ref : shipped.content) {
            if (content_ref_affected(ref, platform_name, changed_kinds)) bytes += ref.size;
        }
        out.content_bytes = bytes;
        out.content_available = true;
    } else if (!content_unavailable_note.empty()) {
        out.notes.push_back(std::string(content_unavailable_note));
    }
    return true;
}

std::string resolve_target_project(Session& s, const CommandArgs& a) {
    const std::string given = a.str("project");
    if (!given.empty()) return platform::absolute_path(given);
    return s.has_project() ? s.project_folder() : std::string();
}

CommandResult editor_project_status(Session& s, const CommandArgs& a) {
    const std::string folder = resolve_target_project(s, a);
    if (folder.empty()) return CommandResult::fail("project.status needs a project (open one or pass project=<dir>)");
    ProjectStatusReport r;
    std::string error;
    if (!project_status(folder, r, error)) return CommandResult::fail(error);
    return CommandResult::success(r.json());
}

constexpr std::string_view kNotBackWhole = "the update did not start, since an earlier change of the project's files is not back whole";

// A refusal, and the steps of an earlier run that were taken back before it.
std::string refusal_text(const ProjectUpdateReport& r, const std::string& error) {
    std::string s = error;
    for (const FileTransaction::Recovered& x : r.recovered) s += "\n" + FileTransaction::text(x);
    return s;
}

struct Update {
    ProjectUpdateReport report;
    std::string error, unsettled;  // unsettled: why the asset manifest does not follow the new files
};

// The open project follows its files: the pin, then the open scenes from what the migrations wrote.
CommandResult updated(Session& s, const CommandArgs& a, const std::shared_ptr<Update>& made) {
    if (!s.project()->pin_engine(made->report.to, made->error)) return CommandResult::fail(made->error);
    s.log(core::Severity::Info, "editor", "the project's engine is JAGE " + core::engine_pin_label(made->report.to));
    if (made->report.migrated.empty()) return CommandResult::success(made->report.json());
    if (!made->unsettled.empty()) return CommandResult::fail(made->unsettled);
    std::vector<std::string> open;
    for (const auto& d : s.documents()) {
        if (d->dirty) made->report.notes.push_back(d->name + ": edited while the update ran, so its open version stays: its save asks which one to keep");
        else open.push_back(d->name);
    }
    return reloaded_first(s, "project.update", a, std::move(open), [made](Session& to, const ReloadsRefused& refused) {
        for (const auto& [name, why] : refused) made->report.notes.push_back(name + ": " + why);
        to.material_migration_offered = false;
        to.touch("assets");
        return CommandResult::success(made->report.json());
    });
}

CommandResult editor_project_update(Session& s, const CommandArgs& a) {
    const std::string folder = resolve_target_project(s, a);
    if (folder.empty()) return CommandResult::fail("project.update needs a project (open one or pass project=<dir>)");
    ProjectUpdateOptions o;
    o.project = folder;
    o.dry_run = a.flag("dry_run");
    const bool open = s.has_project() && platform::normalize(s.project_folder()) == platform::normalize(folder);
    if (open && !s.settle_open_steps(true)) return CommandResult::fail(std::string(kNotBackWhole));
    if (open && !o.dry_run && s.has_unsaved_changes()) return CommandResult::fail("save the project first: the update reads and writes its files");
    o.skip_csharp = open;  // the editor compiles the code of the project it holds itself
    const auto made = std::make_shared<Update>();
    const std::string title = (o.dry_run ? "Check what an update of " : "Update ") + std::string(platform::file_name(folder)) + (o.dry_run ? " would change" : " to this engine");
    if (!open || o.dry_run)
        return answer_beside(s, a, title, [made, o] { return project_update(o, made->report, made->error) ? CommandResult::success(made->report.json()) : CommandResult::fail(refusal_text(made->report, made->error)); });
    const auto look = [made, o, &s] {
        if (!project_update(o, made->report, made->error)) made->error = refusal_text(made->report, made->error);
        else if (!made->report.migrated.empty() && s.assets() != nullptr) (void)settle_files(s, true, made->unsettled);
    };
    return looked_first(s, "project.update", a, title, look, [made, a](Session& to) { return made->error.empty() ? updated(to, a, made) : CommandResult::fail(made->error); });
}

constexpr CommandParam kStatusParams[] = {
    {"project", "string", "project folder; omitted inspects the open project", false},
};
constexpr CommandParam kUpdateParams[] = {
    {"project", "string", "project folder; omitted updates the open project", false},
    {"dry_run", "bool", "stage and report without writing into the project", false},
};

}  // namespace

Value ProjectStatusReport::json() const {
    Object o;
    o.emplace_back("project", Value(project));
    o.emplace_back("state", Value(std::string(core::engine_pin_state_name(check.state))));
    o.emplace_back("allowed", Value(check.allowed()));
    o.emplace_back("pinned", core::engine_pin_json(pinned));
    o.emplace_back("running", core::engine_pin_json(running));
    o.emplace_back("installed", Value(installed));
    if (!installed_folder.empty()) o.emplace_back("installed_folder", Value(installed_folder));
    o.emplace_back("message", Value(check.message));
    return Value(std::move(o));
}

std::string ProjectStatusReport::text() const {
    std::string s = "project: " + project + "\n";
    s += "pinned:  " + pin_summary(pinned) + "\n";
    s += "running: " + pin_summary(running) + "\n";
    s += "state:   " + std::string(core::engine_pin_state_name(check.state)) + "\n";
    if (!check.message.empty()) s += check.message + "\n";
    return s;
}

Value ProjectUpdateReport::json() const {
    Object o;
    o.emplace_back("format", Value("jage-project-update"));
    o.emplace_back("version", Value(std::int64_t{1}));
    o.emplace_back("dry_run", Value(dry_run));
    o.emplace_back("from", core::engine_pin_json(from));
    o.emplace_back("to", core::engine_pin_json(to));
    if (!recovered.empty()) {
        Array back;
        for (const FileTransaction::Recovered& r : recovered) back.emplace_back(r.what);
        o.emplace_back("recovered", Value(std::move(back)));
    }
    Array mig;
    for (const std::string& m : migrated) mig.emplace_back(m);
    o.emplace_back("migrated", Value(std::move(mig)));
    for (const auto& [name, list] : {std::pair("materials", &materials), std::pair("notes", &notes)}) {
        Array rows;
        for (const std::string& x : *list) rows.emplace_back(x);
        o.emplace_back(name, Value(std::move(rows)));
    }
    Array cs;
    for (const ProjectCSharpFinding& f : csharp) {
        Object fo;
        fo.emplace_back("file", Value(f.file));
        fo.emplace_back("line", Value(f.line));
        fo.emplace_back("message", Value(f.message));
        cs.emplace_back(std::move(fo));
    }
    o.emplace_back("csharp", Value(std::move(cs)));
    Object pm;
    for (const ProjectPatchPrediction& p : patch) {
        Object po;
        po.emplace_back("runtime_bytes", p.runtime_available ? Value(p.runtime_bytes) : Value(nullptr));
        po.emplace_back("content_bytes", p.content_available ? Value(p.content_bytes) : Value(nullptr));
        po.emplace_back("budget", Value(p.budget));
        if (!p.notes.empty()) {
            Array said;
            for (const std::string& n : p.notes) said.emplace_back(n);
            po.emplace_back("notes", Value(std::move(said)));
        }
        pm.emplace_back(p.platform, Value(std::move(po)));
    }
    o.emplace_back("patch", Value(std::move(pm)));
    return Value(std::move(o));
}

std::string ProjectUpdateReport::text() const {
    std::string s = std::string(dry_run ? "project update (dry run): " : "project update: ") + pin_summary(from) + " -> " + pin_summary(to) + "\n";
    for (const FileTransaction::Recovered& r : recovered) s += "taken back first: " + FileTransaction::text(r) + "\n";
    s += "migrated documents: " + std::to_string(migrated.size()) + "\n";
    for (const std::string& m : migrated) s += "  " + m + "\n";
    if (!materials.empty()) s += "physics materials written: " + std::to_string(materials.size()) + "\n";
    for (const std::string& m : materials) s += "  " + m + "\n";
    for (const std::string& n : notes) s += "note: " + n + "\n";
    if (!csharp.empty()) {
        s += "C# findings: " + std::to_string(csharp.size()) + "\n";
        for (const ProjectCSharpFinding& f : csharp) {
            s += "  ";
            if (!f.file.empty()) {
                s += f.file;
                if (f.line > 0) s += ":" + std::to_string(f.line);
                s += ": ";
            }
            s += f.message + "\n";
        }
    }
    for (const ProjectPatchPrediction& p : patch) {
        s += "patch " + p.platform + ": runtime " + (p.runtime_available ? format_mib(p.runtime_bytes) : "unavailable") +
             ", content " + (p.content_available ? format_mib(p.content_bytes) : "unavailable") +
             ", budget " + format_mib(p.budget) + "\n";
        for (const std::string& n : p.notes) s += "  " + n + "\n";
    }
    return s;
}

bool project_status(std::string_view folder, ProjectStatusReport& out, std::string& error, std::string_view override_home) {
    out = ProjectStatusReport{};
    error.clear();
    const std::string root = platform::normalize(folder);
    const std::string pj_path = platform::join(root, "project.json");
    if (!platform::exists(pj_path)) {
        error = "cannot read " + pj_path;
        return false;
    }
    core::EnginePin pinned;
    if (!platform::read_project_engine_pin(root, pinned, error)) return false;
    out.project = root;
    out.pinned = pinned;
    out.running = core::current_engine_pin();
    out.check = platform::engine_pin_state(pinned, "<command>", override_home);
    out.installed_folder = out.check.installed_folder;
    out.installed = out.check.state == core::EnginePinState::Match || !out.installed_folder.empty();
    return true;
}

bool project_update(const ProjectUpdateOptions& options, ProjectUpdateReport& out, std::string& error) {
    out = ProjectUpdateReport{};
    out.dry_run = options.dry_run;
    error.clear();

    const std::string root = platform::normalize(options.project);
    const std::string pj_path = platform::join(root, "project.json");

    // Step 1: what a killed run left half way goes back first, a dry run included; only then the project's engine is the one of its files.
    out.recovered = recover_files(root);
    if (std::ranges::any_of(out.recovered, [](const FileTransaction::Recovered& r) { return !r.result.ok; })) {
        error = kNotBackWhole;
        return false;
    }
    std::string pj_text;
    if (!platform::read_text(pj_path, pj_text)) {
        error = "cannot read " + pj_path;
        return false;
    }
    Value pj;
    core::json::ParseError perr;
    if (!core::json::parse(platform::without_utf8_bom(pj_text), pj, perr) || pj.type() != Type::Object) {
        error = pj_path + ": malformed JSON" + (perr.message.empty() ? "" : ": " + perr.message);
        return false;
    }
    core::EnginePin from_pin;
    if (!core::parse_engine_pin(pj, from_pin, error)) return false;
    core::EnginePin to_pin = core::current_engine_pin();
    if (!to_pin.present) {
        error = "this engine was built outside a checkout and names no commit, so no project can name it";
        return false;
    }
    const bool named = from_pin.present && core::engine_pin_names(from_pin, core::version_name(), core::engine_key());
    if (from_pin.present && !named && core::engine_pin_newer(from_pin, core::version_name(), to_pin.revision)) {
        error = "this project needs JAGE " + pin_summary(from_pin) + ", a newer engine than this one, " + pin_summary(to_pin) + ": " + core::engine_pin_install_command(from_pin) + " installs it";
        return false;
    }
    if (named) to_pin = from_pin;  // a pin that names this engine stays as it is written
    // a range the project states stays while it holds the engine the project moves to
    else if (from_pin.present && core::engine_version_in_range(to_pin.version, from_pin.compatible_from, from_pin.compatible_below)) {
        to_pin.compatible_from = from_pin.compatible_from;
        to_pin.compatible_below = from_pin.compatible_below;
    }
    out.from = from_pin;
    out.to = to_pin;

    // Validate packs.json if present before staging anything.
    const std::string packs_path = platform::join(root, "packs.json");
    if (platform::exists(packs_path)) {
        build::PacksDocument packs_doc;
        std::vector<std::string> pack_issues;
        if (!build::load_packs(root, {}, packs_doc, pack_issues)) {
            error = "packs.json: " + (pack_issues.empty() ? "invalid" : pack_issues.front());
            return false;
        }
    }

    // Step 2: every migration runs on a copy below <project>/cache/update-<pid>/; a refusal moves nothing.
    scene::Project project;
    if (!project.open(root, error)) return false;
    const std::string cache_dir = platform::join(root, "cache");
    const std::string staging_dir = platform::join(cache_dir, "update-" + std::to_string(platform::current_process_id()));
    DryRunGuard dry_run_guard(options.dry_run ? root : std::string());
    if (const std::string file = dry_run_guard.unread(); !file.empty()) { error = "cannot read " + file + ", so the dry run could not leave it as it is: nothing was changed"; return false; }
    StagingGuard staging_guard{staging_dir};
    const Value* pj_ver = pj.find("version");
    const bool project_json_migrated = pj_ver == nullptr || !pj_ver->is_number() || pj_ver->as_int() < core::kProjectFormatVersion;
    if (project_json_migrated) out.migrated.push_back("project.json");
    ProjectMigrations staged;
    if (!stage_project_migrations(project, pj, staging_dir, staged, error)) return false;
    out.migrated.insert(out.migrated.end(), staged.migrated.begin(), staged.migrated.end());
    out.materials = std::move(staged.materials);
    out.notes = std::move(staged.notes);
    if (!to_pin.commit.empty())
        for (std::string& w : workflows_of_other_engines(root, to_pin.commit)) out.notes.push_back(std::move(w));

    // Step 3: compile project C# against the new runtime; errors become findings with file and line.
    if (!options.skip_csharp && scripting::project_has_code(root)) {
        scripting::CodeBuild cb;
        cb.project = root;
        cb.force = true;
        scripting::CodeResult cr;
        std::string cerr;
        if (!scripting::build_project_code(cb, cr, cerr)) {
            out.csharp_failed = true;
            parse_csharp_findings(cr.log, cerr, out.csharp);
        }
    }

    // Step 4: predict patch cost per builds/<platform>.shipped.json.
    const std::string builds_dir = platform::join(root, "builds");
    std::vector<platform::FileInfo> build_entries;
    if (platform::list_directory(builds_dir, build_entries)) {
        std::vector<std::pair<std::string, std::string>> shipped_files;
        constexpr std::string_view kSuffix = ".shipped.json";
        for (const platform::FileInfo& fi : build_entries) {
            if (fi.directory || fi.name.size() <= kSuffix.size() || !fi.name.ends_with(kSuffix)) continue;
            const std::string plat = fi.name.substr(0, fi.name.size() - kSuffix.size());
            shipped_files.emplace_back(plat, platform::join(builds_dir, fi.name));
        }
        std::sort(shipped_files.begin(), shipped_files.end());
        if (!shipped_files.empty()) {
            const std::string home = platform::engines_home(options.override_home);
            std::map<std::string, std::int64_t> old_derivs;
            std::string unavailable_note;
            const bool have_old = lookup_old_derivations(from_pin, home, old_derivs, unavailable_note);
            std::set<std::string> changed_kinds;
            if (have_old) {
                const auto cur_derivs = build::current_derivation_versions();
                for (const auto& [k, v] : cur_derivs) {
                    const auto it = old_derivs.find(k);
                    if (it == old_derivs.end() || it->second != v) changed_kinds.insert(k);
                }
            }
            for (const auto& [plat, sfile] : shipped_files) {
                ProjectPatchPrediction pred;
                if (!predict_platform_patch(sfile, plat, home, have_old, changed_kinds, unavailable_note, pred, error)) return false;
                out.patch.push_back(std::move(pred));
            }
        }
    }

    // Step 5: the staged files, the removals and the new engine member as one file step: whole, or the project stays as it was.
    if (options.staged) options.staged();
    const bool pins = !named || project_json_migrated;
    if (!options.dry_run && (pins || !staged.files.empty() || !staged.removals.empty())) {
        FilePlan plan("Update the project to JAGE " + core::engine_pin_label(to_pin));
        for (const StagedFile& f : staged.files) plan.copy(f.from, f.path, f.read_as);
        for (const auto& [path, read_as] : staged.removals) plan.remove(path, read_as);
        if (pins) {
            Value moved = pj;
            core::set_project_engine(moved, core::engine_pin_json(to_pin));
            if (project_json_migrated) moved.set("version", Value(core::kProjectFormatVersion));
            plan.write("project.json", core::json::write(moved) + "\n", core::content_hash(pj_text));
        }
        FileTransactionHost host;
        host.root = project.resolved_root();
        if (!project.cache_file(KeptStore::kFolder, host.kept, error)) return false;
        FileResult done;
        if (FileTransaction::apply(host, plan, done) == nullptr) {
            error = "the update did not go through: " + done.text();
            return false;
        }
    }
    return true;
}

int cmd_project_status(std::span<const std::string_view> args) {
    std::string folder;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--json") json = true;
        else if (a == "--project" && i + 1 < args.size()) folder = std::string(args[++i]);
        else if (!a.starts_with("--") && folder.empty()) folder = std::string(a);
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    if (folder.empty()) folder = ".";
    ProjectStatusReport r;
    std::string error;
    if (!project_status(platform::absolute_path(folder), r, error)) {
        std::printf("%s\n", error.c_str());
        return 1;
    }
    if (json) std::printf("%s\n", core::json::write(r.json()).c_str());
    else std::fputs(r.text().c_str(), stdout);
    return 0;
}

int cmd_project_update(std::span<const std::string_view> args) {
    ProjectUpdateOptions o;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--json") json = true;
        else if (a == "--dry-run") o.dry_run = true;
        else if (a == "--project" && i + 1 < args.size()) o.project = std::string(args[++i]);
        else if (!a.starts_with("--") && o.project.empty()) o.project = std::string(a);
        else { std::printf("unknown argument %.*s\n", static_cast<int>(a.size()), a.data()); return 2; }
    }
    if (o.project.empty()) o.project = ".";
    o.project = platform::absolute_path(o.project);
    ProjectUpdateReport r;
    std::string error;
    if (!project_update(o, r, error)) {
        std::printf("%s\n", refusal_text(r, error).c_str());
        return 1;
    }
    if (json) std::printf("%s\n", core::json::write(r.json()).c_str());
    else std::fputs(r.text().c_str(), stdout);
    return r.csharp_failed ? 3 : 0;
}

}  // namespace jage::editor

JAGE_EDITOR_COMMAND("project.status", "Project Engine Status", "File", "",
                    "reports the engine project.json names and how it compares to this one",
                    jage::editor::kStatusParams, &jage::editor::editor_project_status, false, false, false, None);
JAGE_EDITOR_COMMAND("project.update", "Update Project to This Engine", "File", "",
                    "names this engine in project.json, for a project without one or one of an older engine, after migrating its files and compiling its C# code, which is why a server started with --no-code refuses it; reports the predicted patch cost",
                    jage::editor::kUpdateParams, &jage::editor::editor_project_update, false, false, false, Runs);
