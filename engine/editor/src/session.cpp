#include "jage/platform/profile_recording.hpp"
#include "jage/core/profile_stream.hpp"
#include "animation_graph.hpp"
#include "editor_code.hpp"
#include "held_prefabs.hpp"
#include "sequence_preview.hpp"
#include "rewind_desk.hpp"
#include "terrain_unsaved.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/editor/edit_systems.hpp"
#include "jage/editor/session.hpp"
#include "collider_check.hpp"
#include "names_elsewhere.hpp"
#include "jage/editor/extensions.hpp"
#include "cli_args.hpp"
#include "earth_place.hpp"
#include "engine_parts.hpp"
#include "jage/core/command.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/project_update.hpp"
#include "jage/platform/engine_pin.hpp"
#include "vfx_graph_canvas.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_create.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/commands.hpp"
#include "jage/animation/system.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/tour.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/assets/level_meshes.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/packages.hpp"
#include "jage/audio/audio.hpp"
#include "jage/splash/splash.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <iterator>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/version.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/step_times.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/game_frame.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/scene/transform.hpp"
#include "jage/core/profiler.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/work.hpp"
#include "jage/debug/channel.hpp"
#include "jage/scripting/presentation.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/unit_load.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/pack.hpp"

#include "jage/player/world_start.hpp"
#include "corridor_follow.hpp"
#include "play_filling.hpp"
#include "object_brush.hpp"
#include "scene_tool.hpp"
#include "streamed_world.hpp"

namespace jage::editor {
namespace {
constexpr std::string_view kAssetIndexJob = "asset-index";
constexpr std::string_view kAssetCloseJob = "asset-close-";  // and a number
std::atomic<int> g_playing_sessions{0};
std::mutex& open_sessions_mutex() { static auto* m = new std::mutex(); return *m; }
std::vector<Session*>& open_project_sessions() { static auto* v = new std::vector<Session*>(); return *v; }
void remember_project_session(Session* s) {
    const std::lock_guard lock(open_sessions_mutex());
    auto& v = open_project_sessions();
    std::erase(v, s);
    v.push_back(s);
}
Session* forget_project_session(Session* s) {
    const std::lock_guard lock(open_sessions_mutex());
    auto& v = open_project_sessions();
    std::erase(v, s);
    return v.empty() ? nullptr : v.back();
}
void console_sink(const core::Diagnostic& d, void* user) {
    Session& s = *static_cast<Session*>(user);
    if (d.severity == core::Severity::Error && d.subsystem == "rhi" && s.gpu_hold_line(d.message)) return;
    s.log(d.severity, d.subsystem, d.message, true);
}
std::string stable_hex(std::uint64_t v) { char buf[17]; std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v)); return buf; }
}  // namespace

struct Session::BackgroundJob {
    std::string key, title;
    std::function<void()> work;
    std::function<void(Session&)> finish;
    CallerMarks caller;  // work and finish run for the one who started the job
    JobPanels panels = JobPanels::Build;
    std::int64_t started_ns = 0;
    std::atomic<bool> done{false};
    platform::ThreadHandle thread;
    static void run(void* self) {
        auto* job = static_cast<BackgroundJob*>(self);
        platform::set_current_thread_name("jage-editor-job");
        {
            const CallerMarksScope as_starter(job->caller);
            job->work();
        }
        job->done.store(true, std::memory_order_release);
        platform::wake_events();  // a waiting editor loop finishes it in the next tick
    }
};

// A save of project.json that waits for the project lock: the newest state of one project, saved once the lock is free.
struct Session::PendingProjectSave {
    std::mutex mutex;
    std::string folder;
    scene::Project latest;
    std::shared_ptr<ProjectOnDisk> base;
    std::vector<std::pair<std::shared_ptr<ProjectOnDisk>, std::shared_ptr<ProjectOnDisk>>> merges;
    std::vector<std::string> open_docs;
    FileTransactionHost host;
    std::string written_text;
    std::uint64_t generation = 0;
    std::string holder, state, error, stop_reason;
    bool saved = false, discard = false, keep_disk = false;
    std::atomic<bool> stop{false};
    [[nodiscard]] bool live() const { return !saved && error.empty(); }  // under `mutex`
};

Session::Session() : main_thread_(platform::current_thread_id()) {
    if (const platform::Confinement* held = platform::confinement(); held != nullptr) project_code = !held->no_code;
    graph::register_shader_palette(graphs.palette);
    (void)graphs.palette.add("vfxgraph", vfx_panel::choices);
    apply_user_preferences_to_session(*this);
}
Session::~Session() {
    frame_loop = false;  // no frame comes any more: what ends here ends at once
    // the jobs a hook started end before the project's database goes
    if (project_ != nullptr)
        for (const SessionHook& h : session_hook_registry.all()) if (h.project_closing != nullptr) h.project_closing(*this);
    if (playing()) { closing_project_ = true; stop(); }
    operations_.reset();
    unload_edit_schemas();
    editor_code(*this).stop_packages(*this);
    if (pending_save_ != nullptr) pending_save_->stop.store(true, std::memory_order_release);
    stop_leftovers();
    session_ends->store(true, std::memory_order_release);
    drop_opening();
    stop_material_check();
    if (!background_.empty()) finish_closed_streams();  // a job may wait for them
    for (auto& job : background_) platform::join_thread(job->thread);
    command_states_.clear();  // a state's view unhooks itself from the members declared after it
    scripting::bindings::unbind_quality(game_quality_.get());
    unbind_pickers(this);
    if (sink_installed_) core::set_diagnostic_sink(nullptr, nullptr);
    leave_game_name();
    console_log_.close();
    if (project_ != nullptr && shaders::project_root() == project_->folder()) shaders::set_project_root({});  // only the root this session set
    count_play(false);
    Session* survivor = forget_project_session(this);
    scene::unload_project(this);
    if (survivor != nullptr && g_playing_sessions == 0 && !scene::loaded_project_host()) survivor->load_project_settings();
}

namespace {
constexpr std::string_view console_header = R"({"format":"jage-console-log","version":1})";

bool headed_console_log(std::string_view head) {
    if (!head.starts_with(console_header)) return false;
    head.remove_prefix(console_header.size());
    return head.empty() || head.starts_with('\n') || head.starts_with("\r\n");
}

std::string console_line(core::Severity s, std::string_view subsystem, std::string_view message) {
    const std::int64_t now = platform::wall_ns();
    char utc[21];
    platform::format_utc(now, utc);
    char stamp[32];
    std::snprintf(stamp, sizeof stamp, "%.19s.%03dZ", utc, static_cast<int>((now / 1'000'000) % 1000));
    return std::string(stamp) + " " + severity_name(s) + " " + std::string(subsystem) + ": " + std::string(message) + "\n";
}

bool console_log_bytes(std::span<const std::uint8_t> bytes) {
    if (bytes.empty() || headed_console_log({reinterpret_cast<const char*>(bytes.data()), bytes.size()})) return true;
    constexpr std::string_view form = "0000-00-00T00:00:00.000Z ";
    for (std::size_t i = 0; i < bytes.size() && i < form.size(); ++i) {
        const char c = static_cast<char>(bytes[i]);
        if (form[i] == '0' ? (c < '0' || c > '9') : c != form[i]) return false;
    }
    return true;
}
}  // namespace

std::string editor_log_folder() { return platform::join(platform::engine_data_directory(), "logs"); }

bool Session::open_editor_log(std::string_view folder) {
    const std::string current = platform::join(folder, "editor.log"), previous = platform::join(folder, "editor-prev.log");
    const auto refuse = [](const std::string& why) { core::emit(core::Severity::Warning, "editor", why + ": no console log is written this session"); return false; };
    std::string removed;  // said once the new log is open, so the log has it too
    if (platform::is_link(current)) {
        std::string target;
        (void)platform::read_directory_link(current, target);
        if (!platform::remove_link(current)) return refuse(current + " is a link the editor cannot remove; remove it");
        removed = "removed the link at " + current + (target.empty() ? std::string() : " to " + target) + ": the console log is a file of its own";
    } else if (platform::exists(current)) {
        if (!platform::is_regular_file(current)) return refuse(current + " is no file; move or remove it");
        {
            platform::MappedFile last;
            if (!last.open(current)) return refuse(current + " cannot be read, so it is kept");
            if (!console_log_bytes(last.bytes())) return refuse(current + " is no console log of the editor and is kept; move or remove it");
        }
        std::string error;
        if (!platform::rename(current, previous, &error)) return refuse("the last console log cannot move to " + previous + " (" + error + "), so it is kept");
    }
    std::string error;
    if (!open_console_log(current, error)) return refuse(error);
    if (!removed.empty()) core::emit(core::Severity::Warning, "editor", removed);
    return true;
}

namespace {
std::string resolved_log(std::string_view file) {
    std::string path = platform::resolved_path(file);
    return path.empty() ? platform::absolute_path(file) : path;
}
}  // namespace

bool Session::open_console_log(std::string_view file, std::string& error) {
    const std::string path(file);
    console_log_.close();
    console_log_path_.clear();
    console_log_resolved_.clear();
    console_log_write_failed_ = false;
    const auto refuse = [&](std::string_view reason) {
        console_log_.close();
        error = "cannot open the console log " + path + ": " + std::string(reason);
        return false;
    };
    (void)platform::create_directories(std::string(platform::parent_path(path)));
    bool exists = false;
    std::string head;
    if (!console_log_.create_new(path, &exists)) {
        if (!exists) return refuse("its folder must be writable");
        if (platform::is_link(path)) return refuse("the name is a link");
        if (!console_log_.open_existing(path, head, console_header.size() + 2))
            return refuse("name a regular file and make it writable");
        if (!head.empty() && !headed_console_log(head)) return refuse("no console log header, file left unchanged");
    }
    std::string lines;
    if (head.empty()) lines = std::string(console_header) + "\n";
    else {
        char last = '\n';
        if (!console_log_.last_byte(last)) return refuse("cannot read the final byte");
        if (last != '\n') lines = "\n";
    }
    lines += console_line(core::Severity::Info, "editor", "console log opened by jage " + std::string(core::version_string()));
    if (!console_log_.write(lines)) return refuse("cannot append the start line");
    console_log_path_ = path;
    console_log_resolved_ = resolved_log(path);
    return true;
}

void Session::mirror(core::Severity s, std::string_view subsystem, std::string_view message) {
    if (!console_log_.is_open() && !console_stdout) return;
    const std::string line = console_line(s, subsystem, message);
    if (console_log_.is_open() && !console_log_write_failed_ && !console_log_.write(line)) {
        console_log_write_failed_ = true;
        core::emit(core::Severity::Warning, "editor", "cannot append to the console log " + console_log_path_);
    }
    if (console_stdout) { std::fputs(line.c_str(), stdout); std::fflush(stdout); }
}

Session& global_session() { static Session s; return s; }

bool Session::start_background(std::string_view key, std::string title, std::function<void()> work, std::function<void(Session&)> finish, std::string& error, JobPanels panels) {
    if (background_running(key)) { error = std::string(key) + " already runs in the background"; return false; }
    auto job = std::make_unique<BackgroundJob>();
    job->key = std::string(key);
    job->title = std::move(title);
    job->work = std::move(work);
    job->finish = std::move(finish);
    job->caller = CallerMarks::current();
    job->panels = panels;
    job->started_ns = platform::monotonic_ns();
    if (!platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &BackgroundJob::run, job.get(), job->thread)) { error = "the background thread for " + job->title + " did not start"; return false; }
    background_.push_back(std::move(job));
    if (panels == JobPanels::Build) build_panels();
    return true;
}

bool Session::background_running(std::string_view key) const {
    return std::any_of(background_.begin(), background_.end(), [&](const std::unique_ptr<BackgroundJob>& j) { return j->key == key; });
}

std::vector<Session::BackgroundProgress> Session::background() const {
    std::vector<BackgroundProgress> out;
    const std::int64_t now = platform::monotonic_ns();
    const std::string saving = project_save_state();
    for (const auto& j : background_) if (!j->title.empty()) out.push_back(BackgroundProgress{j->key, j->key == "project-save" && !saving.empty() ? saving : j->title, static_cast<double>(now - j->started_ns) / 1e9});
    return out;
}

void Session::end_background(std::size_t at) {
    const std::unique_ptr<BackgroundJob> ended = std::move(background_[at]);
    background_.erase(background_.begin() + static_cast<std::ptrdiff_t>(at));
    if (ended->key.starts_with(kAssetCloseJob) && !ended->done.load(std::memory_order_acquire)) finish_closed_streams();  // it waits for them, and no frame comes here
    platform::join_thread(ended->thread);
    if (ended->panels == JobPanels::Build) build_panels();
    if (!ended->finish) return;
    const CallerMarksScope as_starter(ended->caller);
    ended->finish(*this);
}

void Session::poll_background(bool wait) {
    // a load of the script types from before that game may still run their initialisers: what these make is freed after them
    const auto held = [&](const BackgroundJob& j) { return !wait && j.key == kCodeLeavesJob && background_running(kSchemasJob); };
    for (std::size_t i = 0; i < background_.size();) {
        if (wait || (background_[i]->done.load(std::memory_order_acquire) && !held(*background_[i]))) end_background(i); else ++i;
    }
}

void Session::finish_background(const std::string& key) {
    for (std::size_t i = 0; i < background_.size();) {
        if (background_[i]->key == key) { end_background(i); i = 0; } else ++i;
    }
}

void Session::finish_background() { poll_background(true); }

namespace {
constexpr std::int64_t kProjectSaveRetryNs = std::int64_t{100} * 1'000'000;

// The id of this project's folder, kept in its cache: a rename or move carries it, a new project or a clone makes its own.
std::string folder_identity(const std::string& folder) {
    const std::string file = platform::join(folder, "cache/project-id.txt");
    std::string text;
    if (platform::read_text(file, text)) {
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        if (text.size() == 32 && text.find_first_not_of("0123456789abcdef") == std::string::npos) return text;
    }
    std::array<std::uint8_t, 16> bytes{};
    if (!platform::secure_random(bytes)) return {};
    std::string id;
    for (const std::uint8_t b : bytes) { char hex[3]; std::snprintf(hex, sizeof hex, "%02x", b); id += hex; }
    if (!platform::create_directories(platform::join(folder, "cache")) || !platform::write_text(file, id + "\n")) return {};
    return id;
}

// A project without preferences of its own takes those of the same folder before its rename or move: its name and folder id, its old folder gone.
void adopt_moved_preferences(const std::string& file, std::string_view name, std::string_view identity) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Preferences, platform::parent_path(file), platform::EngineFolderOnly{});
    if (file.empty() || name.empty() || identity.empty() || platform::exists(file)) return;
    const std::string dir(platform::parent_path(file));
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) return;
    std::string found;
    std::int64_t newest = 0;
    for (const platform::FileInfo& e : entries) {
        if (e.directory || !e.name.ends_with(".json") || (!found.empty() && e.modified_ns <= newest)) continue;
        std::string text;
        core::json::Value v;
        core::json::ParseError perr;
        if (!platform::read_text(platform::join(dir, e.name), text) || !core::json::parse(text, v, perr) || v.type() != core::json::Type::Object) continue;
        const core::json::Value* n = v.find("name");
        const core::json::Value* id = v.find("folder_id");
        const core::json::Value* folder = v.find("project");
        if (n == nullptr || n->type() != core::json::Type::String || n->as_string() != name || id == nullptr || id->type() != core::json::Type::String || id->as_string() != identity ||
            folder == nullptr || folder->type() != core::json::Type::String) continue;
        if (platform::exists(platform::join(folder->as_string(), "project.json"))) continue;
        found = platform::join(dir, e.name);
        newest = e.modified_ns;
    }
    if (!found.empty() && platform::rename(found, file)) core::emit(core::Severity::Info, "editor", "the preferences of " + std::string(name) + " followed its folder");
}
}  // namespace

void Session::stop_project_save(std::string_view reason, bool quiet) {
    if (pending_save_ == nullptr) return;
    {
        const std::lock_guard lock(pending_save_->mutex);
        pending_save_->stop_reason = std::string(reason);
        pending_save_->discard = quiet;
    }
    pending_save_->stop.store(true, std::memory_order_release);
    finish_background_job("project-save");
}

void Session::finish_background_job(std::string_view key) {
    for (std::size_t i = 0; i < background_.size(); ++i) {
        if (background_[i]->key != key) continue;
        end_background(i);
        return;
    }
}

// `beside`: the job writes it in any case, not only while another program holds the project lock.
bool Session::save_project(std::string& error, bool beside) {
    last_project_save_error_.clear();
    if (project_ == nullptr) { error = "no project open"; return false; }
    std::vector<std::string> open_docs;
    open_docs.reserve(documents_.size());
    for (const std::unique_ptr<OpenDocument>& d : documents_) open_docs.push_back(d->name);
    if (pending_save_ != nullptr) {
        bool live = false, same = false;
        {
            const std::lock_guard lock(pending_save_->mutex);
            live = pending_save_->live();
            same = pending_save_->folder == project_->folder();
            // a change joins the queued save only while it waits, and only for its project
            if (live && same) {
                pending_save_->latest = *project_;
                pending_save_->open_docs = std::move(open_docs);
                for (const auto& [mbase, mdisk] : pending_save_->merges) {
                    merge_into_project(mbase, mdisk, pending_save_->latest, pending_save_->open_docs);
                }
                if (project_keep_disk_) pending_save_->keep_disk = true;
                ++pending_save_->generation;
                return true;
            }
        }
        // a save that ended already is finished first, so its outcome is reported and this change saves on its own
        if (live) stop_project_save("another project was opened");
        else finish_background_job("project-save");
    }
    const auto make_host = [&] {
        FileTransactionHost host;
        host.root = resolved_root();
        if (std::string ignored; !project_->cache_file(KeptStore::kFolder, host.kept, ignored)) host.root.reset();
        host.refusal = [drives = project_->drives()]() -> std::string { std::string away; (void)drives.there(away); return away; };
        return host;
    };
    std::string holder, written_text;
    if (!take_project_from_disk(error)) return false;
    const FileTransactionHost host = make_host();
    if (host.root == nullptr) { error = "no project open"; return false; }
    std::shared_ptr<ProjectOnDisk> merged_disk;
    if (!beside && save_project_under_lock(on_disk_, *project_, host, open_docs, written_text, holder, error, project_keep_disk_, &merged_disk)) {
        project_dirty_ = false;
        project_keep_disk_ = false;
        project_dirty_holder_.clear();
        project_unsaved_why_.clear();
        note_project_on_disk(*project_, std::move(written_text));
        if (merged_disk != nullptr) {
            log(core::Severity::Info, "project", "project.json was changed outside the editor: its changes are taken in");
            if (!playing()) load_project_settings();
            sprite_settings_changed();
            renderer_features_changed();
            touch("project");
        }
        return true;
    }
    if (!beside && (holder.empty() || !frame_loop)) {
        if (!holder.empty()) last_project_save_error_ = error;
        // the file is another engine's by now: the change stays in the editor, unsaved, and the status bar says why
        else if (std::string why; project_->names_other_engine(why)) { project_dirty_ = true; project_unsaved_why_ = why; touch("project"); }
        return false;
    }
    auto pending = std::make_shared<PendingProjectSave>();
    pending->folder = std::string(project_->folder());
    pending->latest = *project_;
    pending->base = on_disk_;
    pending->open_docs = std::move(open_docs);
    pending->host = host;
    pending->keep_disk = project_keep_disk_;
    pending->holder = holder;
    pending->state = holder.empty() ? std::string("saving project.json") : "saving project.json, waiting for " + holder;
    const std::int64_t wait_ns = project_save_wait_ns;
    const auto work = [pending, wait_ns] {
        const std::int64_t deadline = platform::monotonic_ns() + wait_ns;
        std::shared_ptr<ProjectOnDisk> base;
        {
            const std::lock_guard lock(pending->mutex);
            base = pending->base;
        }
        for (;;) {
            scene::Project snapshot;
            std::vector<std::string> docs;
            std::uint64_t generation = 0;
            bool keep_disk = false;
            {
                const std::lock_guard lock(pending->mutex);
                snapshot = pending->latest;
                docs = pending->open_docs;
                generation = pending->generation;
                keep_disk = pending->keep_disk;
            }
            std::string why, holding, written;
            std::shared_ptr<ProjectOnDisk> disk_read;
            const bool saved = save_project_under_lock(base, snapshot, pending->host, docs, written, holding, why, keep_disk, &disk_read);
            {
                const std::lock_guard lock(pending->mutex);
                if (saved) {
                    if (disk_read != nullptr) pending->merges.emplace_back(base, disk_read);
                    if (pending->generation == generation) {
                        pending->latest = std::move(snapshot);
                        pending->written_text = std::move(written);
                        pending->keep_disk = false;
                        pending->saved = true;
                        return;
                    }
                    if (disk_read != nullptr) merge_into_project(base, disk_read, pending->latest, pending->open_docs);
                    base = make_project_on_disk(snapshot, written);
                    pending->keep_disk = false;
                    continue;
                }
                if (holding.empty()) { pending->error = why; return; }
                pending->holder = holding;
                if (pending->stop.load(std::memory_order_acquire)) { pending->error = pending->stop_reason + " while " + holding + " held the project lock"; return; }
                if (platform::monotonic_ns() >= deadline) { pending->error = holding + " held the project lock for " + std::to_string(wait_ns / 1'000'000'000) + " s"; return; }
                pending->state = "saving project.json, waiting for " + holding;
            }
            platform::sleep_ns(kProjectSaveRetryNs);
        }
    };
    const auto finish = [pending](Session& s) {
        if (s.pending_save_ == pending) s.pending_save_.reset();
        bool saved = false, discard = false, merged = false;
        std::string err, held, written;
        scene::Project written_project;
        std::vector<std::pair<std::shared_ptr<ProjectOnDisk>, std::shared_ptr<ProjectOnDisk>>> merges;
        {
            const std::lock_guard lock(pending->mutex);
            saved = pending->saved;
            discard = pending->discard;
            err = pending->error;
            held = pending->holder;
            if (saved) {
                written_project = pending->latest;
                written = pending->written_text;
                merges = pending->merges;
            }
        }
        if (saved && s.project_ != nullptr && pending->folder == s.project_->folder()) {
            s.note_project_on_disk(written_project, std::move(written));
            for (const auto& [b, d] : merges) { s.apply_merged_project(b, d); merged = true; }
            if (merged) {
                s.log(core::Severity::Info, "project", "project.json was changed outside the editor: its changes are taken in");
                if (!s.playing()) s.load_project_settings();
                s.sprite_settings_changed();
                s.renderer_features_changed();
            }
        }
        if (saved) {
            s.project_dirty_ = false;
            s.project_keep_disk_ = false;
            s.project_dirty_holder_.clear();
            s.project_unsaved_why_.clear();
        } else if (!discard) {
            if (s.project_ != nullptr && s.project_->folder() == pending->folder) {
                s.project_dirty_ = true;
                s.project_dirty_holder_ = held;
                s.project_unsaved_why_ = err;
            }
            s.log(core::Severity::Error, "editor", "project.json of " + pending->folder + " was not saved: " + err + "; the change stays in the editor, save again");
        }
        s.touch("project");
    };
    const std::string said = pending->state;  // the job writes the state from its start on
    if (!start_background("project-save", said, work, finish, error)) return false;
    log(core::Severity::Info, "editor", said + ": the change is saved when it ends");
    pending_save_ = std::move(pending);
    return true;
}

// Whether a save of project.json that was started has ended well; false without an error while it runs.
bool Session::project_saved(PendingProjectSave& file, std::string& error) const {
    if (pending_save_.get() == &file) return false;
    const std::lock_guard lock(file.mutex);
    if (!file.saved) error = "project.json of " + file.folder + " was not saved: " + file.error;
    return file.saved;
}

bool Session::has_unsaved_project(std::string& holder) const {
    holder.clear();
    if (project_ == nullptr) return false;
    if (pending_save_ != nullptr) {
        const std::lock_guard lock(pending_save_->mutex);
        if (pending_save_->folder == project_->folder() && !pending_save_->saved && !pending_save_->discard) {
            holder = pending_save_->holder;
            return true;
        }
    }
    if (project_dirty_) {
        holder = project_dirty_holder_;
        return true;
    }
    return false;
}

std::string Session::unsaved_project_message(std::string_view holder) const {
    const std::string folder = project_ != nullptr ? std::string(project_->folder()) : std::string();
    if (!holder.empty()) return "project.json of " + folder + " was not saved: " + std::string(holder) + " holds the project lock";
    return "project.json of " + folder + " was not saved";
}

bool Session::wait_project_save(std::string& error) {
    last_project_save_error_.clear();
    if (project_ == nullptr) return true;
    if (pending_save_ != nullptr) {
        std::shared_ptr<PendingProjectSave> pending = pending_save_;
        finish_background_job("project-save");
        bool saved = false;
        std::string err;
        {
            const std::lock_guard lock(pending->mutex);
            saved = pending->saved;
            err = pending->error;
        }
        if (saved) return true;
        error = "project.json of " + pending->folder + " was not saved: " + err;
        last_project_save_error_ = error;
        return false;
    }
    if (!project_dirty_) return true;
    std::string holder, written_text;
    std::vector<std::string> open_docs;
    open_docs.reserve(documents_.size());
    for (const std::unique_ptr<OpenDocument>& d : documents_) open_docs.push_back(d->name);
    FileTransactionHost host;
    host.root = resolved_root();
    if (std::string ignored; !project_->cache_file(KeptStore::kFolder, host.kept, ignored)) host.root.reset();
    host.refusal = [drives = project_->drives()]() -> std::string { std::string away; (void)drives.there(away); return away; };
    std::shared_ptr<ProjectOnDisk> merged_disk;
    if (host.root != nullptr && take_project_from_disk(error) && save_project_under_lock(on_disk_, *project_, host, open_docs, written_text, holder, error, project_keep_disk_, &merged_disk)) {
        project_dirty_ = false;
        project_keep_disk_ = false;
        project_dirty_holder_.clear();
        project_unsaved_why_.clear();
        note_project_on_disk(*project_, std::move(written_text));
        if (merged_disk != nullptr) {
            log(core::Severity::Info, "project", "project.json was changed outside the editor: its changes are taken in");
            if (!playing()) load_project_settings();
            sprite_settings_changed();
            renderer_features_changed();
            touch("project");
        }
        return true;
    }
    if (!holder.empty()) project_dirty_holder_ = holder;
    else project_unsaved_why_ = error;
    last_project_save_error_ = error;
    return false;
}

void Session::discard_project_save() {
    project_dirty_ = false;
    project_keep_disk_ = false;
    project_dirty_holder_.clear();
    project_unsaved_why_.clear();
    stop_project_save("unsaved changes discarded", true);
}

std::string Session::project_save_state() const {
    if (pending_save_ != nullptr) {
        const std::lock_guard lock(pending_save_->mutex);
        if (pending_save_->live()) return pending_save_->state;
    }
    return project_dirty_ && !project_unsaved_why_.empty() ? "project.json is not saved: " + project_unsaved_why_ : std::string();
}

core::json::Value Session::project_save_result() const {
    std::string state;
    if (pending_save_ != nullptr) {
        const std::lock_guard lock(pending_save_->mutex);
        if (pending_save_->live()) state = pending_save_->state;
    }
    if (state.empty()) return core::json::Value(core::json::Object{{"queued", core::json::Value(false)}});
    return core::json::Value(core::json::Object{{"queued", core::json::Value(true)}, {"state", core::json::Value(state)}});
}

std::uint64_t Session::add_view_hook(std::function<void(ViewEvent)> hook) {
    view_hooks_.emplace_back(next_view_hook_, std::move(hook));
    return next_view_hook_++;
}
void Session::remove_view_hook(std::uint64_t id) {
    std::erase_if(view_hooks_, [id](const auto& h) { return h.first == id; });
}
void Session::view_event(ViewEvent e) {
    const auto hooks = view_hooks_;
    for (const auto& [id, hook] : hooks) hook(e);
}

renderer::QualitySettings& Session::game_quality() {
    if (game_quality_ == nullptr) game_quality_ = std::make_unique<renderer::QualitySettings>();
    return *game_quality_;
}

void Session::open_game_quality(std::string_view profile, std::string_view tier) {
    if (project_ == nullptr) return;
    renderer::QualitySettings& quality = game_quality();
    const auto lock = scripting::bindings::lock_services();
    scripting::bindings::unbind_quality(&quality);
    if (!game_hosted) {
        renderer::QualityRequest q;
        q.profile = profile.empty() ? std::string_view("desktop") : profile;
        q.tier = tier;
        q.platform = core::platform_descriptor::kName;
        q.project_settings = &project_->settings();
        for (const scene::Profile& p : project_->profiles()) if (p.name == q.profile) q.profile_settings = &p.settings;
        quality.configure(q, {}, {});
    }
    quality.begin_run();
    quality_opens_ = true;
    scripting::bindings::bind_quality(&quality, quality.requested().settings.lod_bias);
}

void Session::play_started() {
    play_hosted_ = false;
    open_game_quality({}, {});
    view_event(ViewEvent::PlayStarted);
}

void Session::quality_opened() {
    if (!std::exchange(quality_opens_, false)) return;
    const auto lock = scripting::bindings::lock_services();
    game_quality().run_opened();
}

// The play's code is gone: a view that stays draws the project's values again.
void Session::quality_closed() {
    quality_opens_ = false;
    if (game_quality_ == nullptr) return;
    std::string unseen;
    {
        const auto lock = scripting::bindings::lock_services();
        if (!play_hosted_ && !game_hosted) unseen = game_quality_->asked();
        game_quality_->begin_run();
        game_quality_->run_opened();
    }
    if (!unseen.empty()) log(core::Severity::Info, "quality", "no Game view drew this play, so the graphics settings its code asked for changed no picture: " + unseen);
}

void Session::shutdown() {
    finish_play_trace(true);
    if (project_) platform::play_recorder().end_session();
    write_due_copy();
    stop_project_save("the editor closed");
    stop_leftovers();
    std::exchange(session_ends, std::make_shared<std::atomic<bool>>(false))->store(true, std::memory_order_release);
    drop_opening();
    stop_asset_walks();
    stop_material_check();
    stop_world_check();
    stop_names_look(*this);
    // here and not in the destructor: the global session's runs after the locks a reader thread takes are gone
    operation_ends_.clear();
    operations_.reset();
    release_viewport_annotate(*this);
    finish_background();
    drop_play_start();
    closing_project_ = true;
    stop();
    closing_project_ = false;
    refresh_next_.reset();
    schemas_next_.clear();
    if (!editor_game_.empty()) unload_edit_schemas();
    stop_audition(*this);
    if (assets_ != nullptr) assets_->drop_queued_imports();  // the editor quits: it waits for those that run
    finish_background_job(kCodeLeavesJob);
    view_event(ViewEvent::ProjectClosing);
    release_scene_view(*this);
    finish_closed_streams();
    release_edit_mirror(*this);
    command_states_.clear();  // the worlds the commands kept end while every module's state lives
    stop_language_server();
    // After the last frame, give the final recording time to write its footer.
    const auto deadline = platform::monotonic_ns() + 500'000'000;
    while (platform::play_recorder().busy() && platform::monotonic_ns() < deadline) platform::sleep_ns(1'000'000);
}

void Session::touch(std::string_view event) {
    beyond_values_ = ++version_;
    if (event == "assets") { ++assets_revision_; asset_turns_raised_ = false; }  // every change of the asset index: imports, scans, bakes
    if (event == "files") request_asset_poll();  // an edit, its undo or redo shows with the next frames, not at the watcher's second
    if (event == "volume") ++volumes_revision_;
    if (event == "annotate") ++annotations_revision_;
    if (on_event) on_event(event, core::json::Value(core::json::Object{}));
}

void Session::touch_values() {
    ++version_;
    if (on_event) on_event("edit", core::json::Value(core::json::Object{}));
}

void Session::count_play(bool plays) {
    if (std::exchange(counted_play_, plays) != plays) g_playing_sessions += plays ? 1 : -1;
}

void Session::load_project_settings() {
    if (project_ == nullptr) return;
    for (const std::string& i : scene::load_project(scene::ProjectHost::Editor, *project_, {}, {}, this)) log(core::Severity::Warning, "project", i);
    const bool follows = sim_base_hz == project_hz_;
    project_hz_ = scene::project_base_rate(*project_, sim::kDefaultBaseHz);
    if (follows) sim_base_hz = project_hz_;
}

Session::EnginePinQuestion Session::engine_pin_question(const core::EnginePinCheck& check, bool can_update) {
    const bool update = can_update && !check.newer, open = !check.installed_folder.empty();
    EnginePinQuestion q;
    if (!can_update) {  // an engine no project can name: its developer reads the terminal's text
        q.text = check.message;
        if (open) {
            q.buttons = platform::MessageButtons::OkCancel;
            q.accept = EnginePinChoice::OpenWithItsEngine;
            q.text += "\n\nOK opens the project with its engine, Cancel opens nothing.";
        }
        return q;
    }
    // a person reads the versions; the commits only where the versions alone do not tell the two engines apart
    const core::EnginePin own = core::current_engine_pin();
    const bool apart = check.pin.version != own.version && core::engine_version_released(check.pin.version) && core::engine_version_released(own.version);
    const std::string its = "JAGE " + (apart ? check.pin.version : core::engine_pin_label(check.pin)), ours = "JAGE " + (apart ? own.version : core::engine_pin_label(own));
    q.text = "This project was made with " + its + ". You are running " + ours + ".\n\n";
    const std::string updates = " updates the project's files to " + ours + ". Make a copy of the project's folder first: " + its + " cannot open the project afterwards.\n";
    if (update && open) {
        q.buttons = platform::MessageButtons::ProjectPin;
        q.accept = EnginePinChoice::Update;
        q.text += std::string(platform::kProjectPinUpdate) + updates + std::string(platform::kProjectPinOpen) + " opens it in " + its + " and changes nothing.\nCancel opens nothing.";
    } else if (update) {
        q.buttons = platform::MessageButtons::OkCancel;
        q.accept = EnginePinChoice::Update;
        q.text += "OK" + updates + "Cancel opens nothing and changes nothing.";
    } else if (open) {
        q.buttons = platform::MessageButtons::OkCancel;
        q.accept = EnginePinChoice::OpenWithItsEngine;
        q.text += "OK opens the project in " + its + ". Cancel opens nothing.";
    } else {
        q.text += "This version is too old for the project. Install " + its + " and open the project there.";
    }
    return q;
}

namespace {
// A world a broken off conversion moved aside goes back first: a save's old files written into its missing folder would stand in its way.
bool return_moved_worlds(Session& s, std::string_view folder, std::string& error) {
    constexpr std::string_view kAside = ".replaced";
    std::vector<platform::FileInfo> found;
    if (!platform::read_only_root(folder).empty()) return true;
    const std::string scenes = platform::join(folder, "scenes");
    if (!platform::list_if_there(scenes, found)) { error = "cannot read " + scenes + " to its end, and a world that a conversion moved aside may lie there: nothing was opened"; return false; }
    std::erase_if(found, [&](const platform::FileInfo& f) { return !f.directory || !f.name.ends_with(kAside); });
    scene::Project project;
    std::string why;
    if (found.empty() || !project.open(folder, why)) return true;  // the open that follows says why
    for (const platform::FileInfo& f : found) {
        std::vector<std::string> notes;
        if (!streaming::recover_world_swap(project, f.name.substr(0, f.name.size() - kAside.size()), notes, why)) s.log(core::Severity::Warning, "editor", why);
        for (const std::string& n : notes) s.log(core::Severity::Info, "editor", n);
    }
    return true;
}
}  // namespace

namespace { constexpr std::int64_t kReadKeptNs = 2'000'000'000; }  // how long a scene's read stands for its file

struct Session::SceneRead {
    std::string folder, name, why;
    std::unique_ptr<scene::Document> doc = std::make_unique<scene::Document>();
    std::vector<scene::Issue> issues;
    scene::PrefabCache prefabs;  // that its instances name
    bool ok = false;
    bool mixed = false;  // another program's step changed files meanwhile: read again
    std::atomic<bool> ended{false};
    std::int64_t ended_ns = 0;
    void run() {
        const schema::ReadScope scope("editor");
        const scene::FileStepNow before = scene::file_step_now(folder);
        scene::Project own;
        ok = !before.elsewhere() && own.open(folder, why) && own.load_document(name, *doc, issues, why);
        mixed = before.elsewhere() || scene::file_step_now(folder).last_elsewhere != before.last_elsewhere;
        if (ok) prefabs.read_named(own.resolved_root(), *doc);
        ended_ns = platform::monotonic_ns();
        ended.store(true, std::memory_order_release);
    }
};

// A project on its way: what of it is read before a frame takes it, on a job when a window's frames go on meanwhile.
struct Session::Opening {
    std::unique_ptr<scene::Project> project;
    bool reloading = false;
    std::string file_text;                          // of the project.json it was read from
    std::optional<bool> trust;
    core::json::Array extensions_off;
    build::EditorPackages tools;
    bool extensions = false, watches = false, editor_present = false, source_present = false;
    std::vector<std::string> scripts;
    std::string editor;
    std::vector<std::string> games;
    bool types = false;                             // the caller may load the project's C#
    bool debug_code = false;                        // the build whose types it reads: Session::debug_code of its preferences
    std::vector<FileTransaction::Recovered> recovered;
    bool adopts = false;                            // a project whose folder moved takes its preferences along
    std::vector<std::shared_ptr<std::atomic<bool>>> former;  // the same folder's closes and openings that still end
    std::unique_ptr<assets::Database> assets;
    std::unique_ptr<AssetIndex> index;              // the Project window's, of the database after its first pass
    std::string package_refusal;
    std::vector<build::MaterialShaderIssue> shader_issues;
    std::map<std::string, std::shared_ptr<SceneRead>, std::less<>> reads;
    std::shared_ptr<std::atomic<bool>> dropped = std::make_shared<std::atomic<bool>>(false);  // nobody waits for it any more
    std::shared_ptr<std::atomic<bool>> read_ended = std::make_shared<std::atomic<bool>>(false);
    bool recovers_beside = false;                   // another program's step ran when it began: `recovered` is asked for on its job
    bool updates = false;                           // the answer about its engine was Update: that comes before anything else of it
    std::string_view uses;                          // the kind of its session on the derivation cache

    void read(bool batch, bool beside);
    [[nodiscard]] bool wait_for_step();
    void read_beside();
};

static bool starts_play(std::string_view command) { return command.starts_with("play.") || command == "net.play" || command == "run.replay"; }

struct Session::Openings final : CommandState {
    ~Openings() override { if (started_jobs && jobs::started()) jobs::stop(); }
    bool started_jobs = false;
    std::shared_ptr<Opening> now;
    std::vector<std::pair<std::string, std::shared_ptr<std::atomic<bool>>>> closing;  // folder, and whether its index is written
    std::shared_ptr<std::atomic<bool>> stop_check;                                    // of the open project's material check
    std::vector<std::shared_ptr<std::atomic<bool>>> users;                            // of its database: whether each job has ended
    std::uint64_t jobs = 0;
    std::string clearing;  // the folder whose cache a job clears, and whether it still does
    std::shared_ptr<std::atomic<bool>> cleared;
    struct Answer { bool over = false; CommandResult made; };
    struct Held {
        std::string name, command;  // the scene whose files it needs, empty for one that only keeps its place
        core::json::Value args;
        CallerMarks caller;
        bool client = false;  // no person asked for it
        core::Work work;
        std::shared_ptr<Answer> answer = std::make_shared<Answer>();
        [[nodiscard]] bool plays() const { return starts_play(command); }
        // what the status bar and the Console call it
        [[nodiscard]] static std::string title(std::string_view command, std::string_view name) {
            if (starts_play(command)) return "Play";
            if (!name.empty()) return "Open " + std::string(name);
            const EditorCommand* const c = find_editor_command(command);
            return c != nullptr ? std::string(c->title) : std::string(command);
        }
    };
    std::vector<Held> held;   // commands that wait for a scene's files, in the order they were asked
    bool runs_held = false;
    bool refused = false;     // the last read was refused for such a step
    std::int64_t looked_ns = 0, world_looked_ns = 0;
};

Session::Openings& Session::openings() {
    std::unique_ptr<CommandState>& state = command_state("project.openings");
    if (state == nullptr) state = std::make_unique<Openings>();
    return static_cast<Openings&>(*state);
}

bool Session::writes_closed(std::string_view folder) {
    return std::ranges::any_of(openings().closing, [at = platform::normalize(folder)](const auto& c) { return c.first == at && !c.second->load(std::memory_order_acquire); });
}

const scene::Project* Session::project_opening() {
    const std::shared_ptr<Opening>& now = openings().now;
    return now != nullptr ? now->project.get() : nullptr;
}

// Its job ends at the next step it takes, and a new opening of the same folder waits for that.
void Session::drop_opening() {
    Openings& o = openings();
    if (o.now == nullptr) return;
    const std::string folder(o.now->project->folder());
    if (o.now->reloading) close_project_logs(*o.now->project);
    o.now->dropped->store(true, std::memory_order_release);
    o.closing.emplace_back(platform::normalize(folder), o.now->read_ended);
    o.now.reset();
    if (shaders::project_root() == folder) shaders::set_project_root({});
    ++project_revision_;
    touch("project");
}

std::string Session::other_engine_text(std::string_view folder, const core::EnginePin& pin) {
    const core::EnginePin own = core::current_engine_pin();
    return "the project " + std::string(folder) + " is made with JAGE " + core::engine_pin_label(pin) + " and this is JAGE " + (own.present ? core::engine_pin_label(own) : std::string(core::version_string())) +
           ": a caller without a person opens no project of another engine, starts no other engine and updates none on the way";
}

namespace {
void tell_code_findings(Session& s, const ProjectUpdateReport& update) {
    for (const ProjectCSharpFinding& f : update.csharp) {
        const std::string where = f.file.empty() ? std::string() : f.file + (f.line > 0 ? ":" + std::to_string(f.line) : std::string()) + ": ";
        s.log(core::Severity::Error, "editor", where + f.message);
    }
}
}  // namespace

// False with `error` when the project is another engine's and stays so: refused, cancelled, handed to its engine, or an update that failed.
// `updates`: a chosen update is left to the caller.
bool Session::settle_engine_pin(std::string_view folder, std::vector<FileTransaction::Recovered>& recovered, std::string& error, bool* updates) {
    core::EnginePinCheck check;
    std::string refusal;
    if (platform::judge_project_engine_pin(folder, pin_command, false, check, refusal)) return true;
    if (!check.pin.present) { error = refusal; return false; }  // the member does not read
    if (mcp_call()) { error = other_engine_text(folder, check.pin); return false; }
    if (!ask_engine_pin || asks_nobody()) { error = refusal; return false; }
    switch (ask_engine_pin(check)) {
    case EnginePinChoice::Update: {
        if (std::ranges::any_of(recovered, [](const FileTransaction::Recovered& r) { return !r.result.ok; })) {
            error = "the update did not start, since an earlier change of the project's files is not back whole";
            return false;
        }
        if (updates != nullptr) return *updates = true;
        ProjectUpdateOptions uo;
        uo.project = platform::absolute_path(folder);
        ProjectUpdateReport ur;
        const bool updated = project_update(uo, ur, error);
        recovered.insert(recovered.end(), ur.recovered.begin(), ur.recovered.end());
        if (updated) tell_code_findings(*this, ur);
        return updated;
    }
    case EnginePinChoice::OpenWithItsEngine: {
        // the folder is one find_pinned_engine listed in the user's engines, never a path the project's file gives
        if (check.installed_folder.empty()) {
            error = "JAGE " + core::engine_pin_label(check.pin) + " is not installed: " + core::engine_pin_install_command(check.pin);
            return false;
        }
        const std::string program = platform::installed_engine_program(check.installed_folder), project = platform::absolute_path(folder);
        const std::string_view arguments[] = {"editor", project};
        if (platform::launch_detached(platform::ProgramClass::Engine, program, arguments) == 0) { error = "cannot start " + program; return false; }
        handed_off_to_engine = true;
        error = "opened with JAGE " + core::engine_pin_label(check.pin);
        return false;
    }
    case EnginePinChoice::Cancel: break;
    }
    error = "cancelled";
    return false;
}

// Steps on a project that is not open here: in place, for a caller without frames.
static void wait_for_step_elsewhere(std::string_view folder) {
    for (bool told = false;; told = true) {
        const scene::FileStepNow step = scene::file_step_now(folder);
        if (!step.elsewhere()) return;
        if (!told) core::emit(core::Severity::Info, "files", "waits until " + step.text() + " has ended in " + std::string(folder));
        platform::sleep_ns(20'000'000);
    }
}

std::string Session::files_held_elsewhere() const {
    const scene::FileStepNow step = project_ != nullptr ? scene::file_step_now(project_->folder()) : scene::FileStepNow{};
    return step.elsewhere() ? step.text() : std::string();
}

bool Session::files_free(std::string& error) {
    if (project_ == nullptr) return true;
    if (in_window()) {
        const std::string held = files_held_elsewhere();
        openings().refused = !held.empty();
        if (!held.empty()) error = held + " changes files of this project now";
        return held.empty();
    }
    wait_for_step_elsewhere(project_->folder());
    return true;
}

bool Session::read_between_steps(const std::function<void()>& read, std::string& error) {
    for (;;) {
        if (!files_free(error)) return false;
        settle_open_steps();
        const scene::FileStepNow before = scene::file_step_now(project_->folder());
        if (before.elsewhere()) continue;
        read();
        if (scene::file_step_now(project_->folder()).last_elsewhere == before.last_elsewhere) return true;
    }
}

bool Session::open_when_free(std::string_view name) {
    Openings& o = openings();
    if (!std::exchange(o.refused, false) || project_ == nullptr || !in_window() || seat_ != nullptr) return false;
    if (std::ranges::any_of(o.held, [&](const Openings::Held& h) { return h.name == name; })) return true;
    o.held.push_back({std::string(name), "scene.open", core::json::Value(core::json::Object{{"name", core::json::Value(std::string(name))}}), CallerMarks::current(), unattended(), core::Work("Open " + std::string(name), true)});
    const std::string held = files_held_elsewhere();
    o.held.back().work.step("Waiting for " + (held.empty() ? std::string("another program") : held));
    return true;
}

bool Session::commands_wait() const { return !const_cast<Session*>(this)->openings().held.empty(); }
bool Session::play_waits() const { return std::ranges::any_of(const_cast<Session*>(this)->openings().held, &Openings::Held::plays); }

std::optional<CommandResult> Session::after_read(std::string_view command, const core::json::Value& args, std::string_view name) {
    Openings& o = openings();
    if (o.runs_held || project_ == nullptr || replaying() || answers_now() || !rescans_beside()) return std::nullopt;
    // one that failed before is read again
    if (const auto it = scene_reads_.find(name); it != scene_reads_.end() && it->second->ended.load(std::memory_order_acquire) && !it->second->ok) scene_reads_.erase(it);
    const bool reads = !name.empty() && project_->document(name) != nullptr && !read_scene_beside(std::string(name));
    if (seat_ != nullptr) return reads ? std::optional<CommandResult>(at_seat_after_read(command, args, name)) : std::nullopt;
    if (!reads && o.held.empty()) return std::nullopt;
    o.held.push_back({std::string(name), std::string(command), args, CallerMarks::current(), unattended(), core::Work(Openings::Held::title(command, name), true)});
    Openings::Held& h = o.held.back();
    const std::string held = files_held_elsewhere();
    h.work.step(held.empty() ? "Reading the scene's files" : "Waiting for " + held);
    CommandResult r = CommandResult::success(core::json::Value(core::json::Object{{"opening", core::json::Value(true)}}));
    r.later = [answer = h.answer](Session& to, CommandResult& out) {
        if (!answer->over) return false;
        const CommandResult made = answer->made;  // `out` may hold this function
        if (made.later) return made.later(to, out);
        out = made;
        return true;
    };
    return r;
}

// A client's own scene: nothing of it waits in the window's order, and its command runs where its seat is asked for the answer.
CommandResult Session::at_seat_after_read(std::string_view command, const core::json::Value& args, std::string_view name) {
    struct Turn { std::string command, name; core::json::Value args; std::uint64_t project = 0; LaterAnswer next; };
    const auto turn = std::make_shared<Turn>(Turn{std::string(command), std::string(name), args, project_revision_, {}});
    CommandResult r = CommandResult::success(core::json::Value(core::json::Object{{"opening", core::json::Value(true)}}));
    r.later = [turn](Session& to, CommandResult& out) {
        const std::shared_ptr<Turn> kept = turn;  // `out` may hold this function
        if (kept->next) return kept->next(to, out);
        if (to.project_ == nullptr || to.project_revision_ != kept->project) { out = CommandResult::fail("the project was closed"); return true; }
        if (to.seat_ == nullptr || !to.read_scene_beside(kept->name)) return false;
        Openings& o = to.openings();
        o.runs_held = true;
        CommandResult made = to.run(kept->command, kept->args);
        o.runs_held = false;
        if (made.later) { kept->next = made.later; return kept->next(to, out); }
        out = std::move(made);
        return true;
    };
    return r;
}

// PlaysOfIt: the plays that stand at `from`, up to the next command that opens or changes the scene.
void Session::end_waiting(const std::string& why, Waiting which, std::size_t from) {
    std::vector<Openings::Held>& held = openings().held;
    for (std::size_t i = which == Waiting::PlaysOfIt ? from : 0; i < held.size();) {
        const bool own = held[i].plays() && held[i].name.empty();  // a play of the scene that is there then
        if (which == Waiting::PlaysOfIt && !own) break;
        if (which == Waiting::Plays && !held[i].plays()) { ++i; continue; }
        held[i].answer->made = CommandResult::fail(why);
        held[i].answer->over = true;
        held.erase(held.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

std::shared_ptr<Session::Opening> Session::begin_opening(std::string_view folder, std::string& error, const std::function<bool(std::string&)>& before_close, bool beside) {
    core::ZoneSequence step("editor.open.recover-files", "editor");
    auto o = std::make_shared<Opening>();
    o->uses = use_kind();
    o->project = std::make_unique<scene::Project>();
    o->adopts = created_from.empty();  // a new project starts from its template
    handed_off_to_engine = false;
    if (project_ != nullptr && platform::normalize(project_->folder()) == platform::normalize(folder)) settle_open_steps();
    o->recovers_beside = beside && scene::file_step_now(folder).elsewhere();
    if (!beside) wait_for_step_elsewhere(folder);
    if (!return_moved_worlds(*this, folder, error)) return nullptr;
    if (!o->recovers_beside) o->recovered = recover_files(folder);  // before anything reads the project's files
    struct Tell { Session& s; const std::vector<FileTransaction::Recovered>& r; bool opens = false; ~Tell() { tell_recovery(s, r, opens); } } tell{*this, o->recovered};  // however the open ends
    // the engine the project names is judged after the recovery: a killed update may have written the new pin already
    step.next("editor.open.engine");
    if (core::EnginePinCheck half; o->recovers_beside && !platform::judge_project_engine_pin(folder, pin_command, false, half, error)) {
        error = scene::file_step_now(folder).text() + " changes files of this project now, and it may not be this engine's: open it when that has ended";
        return nullptr;
    }
    if (!o->recovers_beside && !settle_engine_pin(folder, o->recovered, error, beside ? &o->updates : nullptr)) return nullptr;
    if (o->updates) return o->project->open(folder, error) ? o : nullptr;
    step.next("editor.open.read-project");
    (void)platform::read_text(platform::join(folder, "project.json"), o->file_text);  // before the read, so a change between the two shows
    if (!o->project->open(folder, error)) return nullptr;
    o->types = project_code_open();
    o->extensions = o->types && !no_extensions;
    o->watches = o->types && auto_compile_schemas && frame_loop;
    // a batch run fails on packages the reader refuses before it closes the project that is open
    if (std::vector<assets::GamePackage> packages; platform::batch_mode() && platform::read_only_root(o->project->folder()).empty() && !assets::read_packages(o->project->folder(), packages, error))
        return nullptr;
    step.next("editor.open.settle-former");
    if (before_close ? !before_close(error) : project_ != nullptr && !annotation_drafts_kept(*this, error)) return nullptr;
    step.next("editor.open.close-former");
    close_for_opening(o.get());
    shaders::set_project_root(o->project->folder());  // the project's shaders and graphs read below it (manual 07, "Shader roots")
    std::erase_if(openings().closing, [](const auto& c) { return c.second->load(std::memory_order_acquire); });
    for (const auto& [closed, written] : openings().closing) if (closed == platform::normalize(folder)) o->former.push_back(written);
    tell.opens = true;
    return o;
}

namespace {
// What one pass over the folder reads of new and changed sources: an opening's on its job, and one a frame takes over, which queues them.
constexpr std::uint64_t kOpeningBytes = 256u << 20u, kPassBytes = 64u << 20u;
constexpr std::size_t kPassSources = 1024;               // sources one walk reads, and imports that may wait
constexpr std::int64_t kPassBudget = 4'000'000;          // of a frame for a turn of the watcher's pass
constexpr std::int64_t kBetweenSetLooks = 100'000'000;   // at the files of a texture set that is being written
constexpr std::int64_t kBetweenTurns = 250'000'000;      // between two looks at imports while more of them run
const assets::Database::WalkShare kPassShare{.stop = nullptr, .bytes = kPassBytes, .sources = kPassSources};

// The assemblies whose types the Inspector shows: those project.json names, else the built one.
std::vector<std::string> type_assemblies(const std::string& folder, bool debug, std::string* editor, bool* source = nullptr) {
    std::vector<std::string> paths;
    if (const player::GameCode code = player::project_game_code(folder); !code.assemblies.empty()) {
        for (const std::string& a : code.assemblies) if (platform::exists(a)) paths.push_back(a);
    } else if (scripting::project_has_code(folder)) {
        if (source) *source = true;
        std::string built = scripting::find_built_project_assembly(folder, debug);
        // the other kind when it is newer: a terminal or an agent compiled it since, and a session without a window compiles nothing by itself
        const std::string other = scripting::find_built_project_assembly(folder, !debug);
        platform::FileInfo own, its;
        if (!other.empty() && platform::stat(other, its) && (built.empty() || !platform::stat(built, own) || its.modified_ns > own.modified_ns)) built = other;
        if (!built.empty()) {
            if (editor != nullptr) *editor = scripting::find_built_editor_assembly(folder, built == other ? !debug : debug);
            paths.push_back(std::move(built));
        }
    }
    return paths;
}

void script_stamps(const std::string& dir, std::vector<std::string>& files, bool& has_code, bool editor = false) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) return;
    for (const auto& f : entries) {
        if (f.link || f.name.starts_with('.') || f.name == "obj" || f.name == "bin") continue;
        if (f.directory) {
            script_stamps(platform::join(dir, f.name), files, has_code, editor);
        } else if (f.name.ends_with(".cs") || f.name.ends_with(".csproj") || (editor && f.name.ends_with(".uss"))) {
            has_code = has_code || f.name.ends_with(".cs");
            files.push_back(platform::join(dir, f.name) + "\n" + std::to_string(f.modified_ns) + "/" + std::to_string(f.size) + "/" + std::to_string(f.changed_ns));
        }
    }
}

std::vector<std::string> script_files(const std::string& folder, bool extensions, bool& has_editor, bool& has_game) {
    std::vector<std::string> files;
    if (extensions) script_stamps(platform::join(folder, "editor"), files, has_editor, true);
    script_stamps(platform::join(folder, "source"), files, has_game);
    std::sort(files.begin(), files.end());
    return files;
}

core::json::Value read_project_preferences(const std::string& file) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Preferences, platform::parent_path(file), platform::EngineFolderOnly{});
    std::string text;
    core::json::Value preferences;
    core::json::ParseError perr;
    return platform::read_text(file, text) && core::json::parse(text, preferences, perr) ? preferences : core::json::Value();
}

bool debug_code_of(const core::json::Value& preferences) {
    const core::json::Value* const tools = preferences.find("scene_tools");
    const core::json::Value* const chosen = tools != nullptr ? tools->find("debug_code") : nullptr;
    return chosen != nullptr && chosen->type() == core::json::Type::Bool && chosen->as_bool();
}
}  // namespace

// Its job's: false when nobody waits for the project any more.
bool Session::Opening::wait_for_step() {
    std::optional<core::Work> says;
    for (;;) {
        if (dropped->load(std::memory_order_acquire)) return false;
        const scene::FileStepNow step = scene::file_step_now(project->folder());
        if (!step.elsewhere()) return true;
        if (!says) says.emplace(project->title() + " opens when another program has ended its step");
        says->step("Waiting for " + step.text());
        platform::sleep_ns(20'000'000);
    }
}

void Session::Opening::read(bool batch, bool beside) {
    const auto gone = [this] { return dropped->load(std::memory_order_acquire); };
    for (const std::shared_ptr<std::atomic<bool>>& ended : former)
        while (!ended->load(std::memory_order_acquire)) {
            if (gone()) return;
            platform::sleep_ns(2'000'000);
        }
    if (beside && !wait_for_step()) return;
    if (recovers_beside) recovered = recover_files(project->folder());
    core::ZoneSequence step("editor.open.asset-database", "editor");
    assets = std::make_unique<assets::Database>(project->resolved_root());
    if (!assets->open()) {
        // a lock the package reader refuses: batch runs fail with its sentence, a person chooses on the Packages page
        package_refusal = assets->package_refusal();
        assets.reset();
        if (package_refusal.empty() || batch) return;
        assets = std::make_unique<assets::Database>(project->resolved_root());
        assets->skip_packages();
        if (!assets->open()) assets.reset();
    }
    if (assets != nullptr) assets->begin_use(uses);
    if (gone()) return;
    step.next("editor.open.material-check");
    if (assets != nullptr) shader_issues = build::material_shader_issues(*project, *assets, dropped.get());
    if (gone()) return;
    step.next("editor.open.find-preferences");
    const std::string file = preferences_file(*project);
    if (adopts) adopt_moved_preferences(file, project->name(), folder_identity(std::string(project->folder())));
    const core::json::Value preferences = read_project_preferences(file);
    debug_code = debug_code_of(preferences);
    if (const auto* off = preferences.find("extensions_off"); off && off->type() == core::json::Type::Array)
        for (const auto& name : off->as_array()) if (name.type() == core::json::Type::String) extensions_off.push_back(name);
    const std::string root(project->folder());
    tools = build::editor_packages(project->settings());
    const bool user_tools = std::ranges::any_of(tools.packages, [](const auto& p) { return p.error.empty(); });
    if (types) trust = build::extension_choice(root, user_tools);
    if (extensions && !gone() && user_tools) {
        std::string why;
        if (!scripting::clr_start(scripting::default_gc_profile(), why) || !prepare_editor_code(why))
            for (auto& package : tools.packages) if (package.error.empty()) package.error = why;
    }
    if (watches) scripts = script_files(root, extensions, editor_present, source_present);
    else if (extensions) editor_present = scripting::project_has_editor_code(root);
    if (types && !gone()) games = type_assemblies(root, debug_code, trust == true && editor_present ? &editor : nullptr, watches ? nullptr : &source_present);
    if (!beside) return;
    step.next("editor.open.first-pass");
    if (assets != nullptr) {
        assets::Database::Walk walk = assets->walker(assets::ScanMode::Stamps, {.stop = dropped, .bytes = kOpeningBytes})();
        if (gone()) return;
        (void)assets->poll(std::move(walk), false);
        if (gone()) return;
        index = std::make_unique<AssetIndex>();
        index->rebuild(*assets);
    }
    step.next("editor.open.read-types");
    if (types && !gone()) for (const std::string& a : games) (void)scripting::prepare_assembly(editor.empty() ? a : editor, scripting::AssemblyStep::Types);
    step.next("editor.open.read-scenes");
    if (gone()) return;
    physics::read_materials_ahead(*project);
    // the scenes this user's preferences open, else the boot scene, which project_changed asks for; a world reads its own documents
    std::vector<std::string> scenes;
    if (const core::json::Value* open = preferences.find("open"); open != nullptr && open->type() == core::json::Type::Array)
        for (const core::json::Value& n : open->as_array()) if (n.type() == core::json::Type::String && project->document(n.as_string()) != nullptr) scenes.push_back(n.as_string());
    const core::json::Value* const world = preferences.find("world");
    if (scenes.empty() && (world == nullptr || world->type() != core::json::Type::String || world->as_string().empty()))
        for (const scene::DocumentEntry& d : project->documents()) if (d.boot) { scenes.push_back(d.name); break; }
    for (const std::string& name : scenes) {
        std::shared_ptr<SceneRead> r;
        do {
            if (!wait_for_step()) return;
            r = std::make_shared<SceneRead>();
            r->folder = std::string(project->folder());
            r->name = name;
            r->run();
        } while (r->mixed);
        reads.emplace(name, std::move(r));
    }
}

void Session::Opening::read_beside() {
    if (!dropped->load(std::memory_order_acquire)) read(false, true);
    if (dropped->load(std::memory_order_acquire)) {
        reads.clear();
        if (assets != nullptr) assets->drop_queued_imports();
        assets.reset();
    }
    read_ended->store(true, std::memory_order_release);
}

bool Session::open_project(std::string_view folder, std::string& error, const std::function<bool(std::string&)>& before_close) {
    JAGE_PROFILE_ZONE("editor.open", "editor");
    const std::shared_ptr<Opening> o = begin_opening(folder, error, before_close, false);
    if (o == nullptr) return false;
    if (!o->former.empty()) finish_closed_streams();  // the read waits for the folder's last close, and no frame comes before it
    o->read(platform::batch_mode(), false);
    return take_opening(*o, error);
}

// The project's files move to this engine on a job, and then it opens as if it was asked for again; what is open stays until then.
bool Session::update_then_open(const std::shared_ptr<Opening>& o, bool by_command, std::string& error) {
    struct Update { ProjectUpdateReport report; std::string error; bool ok = false; };
    const auto made = std::make_shared<Update>();
    const std::string folder(o->project->folder());
    drop_opening();
    openings().now = o;
    for (const auto& [closed, written] : openings().closing) if (closed == platform::normalize(folder)) o->former.push_back(written);
    const auto work = [made, folder, former = o->former, ended = o->read_ended] {
        for (const std::shared_ptr<std::atomic<bool>>& before : former) while (!before->load(std::memory_order_acquire)) platform::sleep_ns(2'000'000);
        ProjectUpdateOptions options;
        options.project = folder;
        made->ok = project_update(options, made->report, made->error);
        ended->store(true, std::memory_order_release);
    };
    const auto then = [o, made, folder, by_command, caller = CallerMarks::current()](Session& s) {
        tell_recovery(s, made->report.recovered);
        if (!made->ok) s.log(core::Severity::Error, "editor", folder + " was not updated and is not opened: " + made->error);
        tell_code_findings(s, made->report);
        if (s.openings().now != o) return;  // another project was asked for meanwhile, or none
        s.openings().now.reset();
        s.touch("project");
        if (!made->ok) return;
        const CallerMarksScope as_asked(caller);
        std::string why;
        if (!by_command) {
            if (!s.open_project_beside(folder, why)) s.log(core::Severity::Error, "editor", why);
            return;
        }
        CommandResult opens = s.run("project.open", core::json::Value(core::json::Object{{"folder", core::json::Value(folder)}}));
        if (!opens.later || s.project_opening() != nullptr) return;
        // the open project saves first: until then this one is still on its way
        s.openings().now = o;
        when_answered(s, std::move(opens), [o](Session& to, const CommandResult&) {
            if (to.openings().now != o) return;
            to.openings().now.reset();
            to.touch("project");
        });
    };
    if (start_background("project-update-" + std::to_string(++openings().jobs), "Updating " + o->project->title() + " to this engine", work, then, error)) { touch("project"); return true; }
    openings().now.reset();
    return false;
}

void Session::start_jobs() {
    if (!jobs::started()) { jobs::start(); openings().started_jobs = true; }
}

bool Session::open_project_beside(std::string_view folder, std::string& error, const std::function<bool(std::string&)>& before_close) {
    if (!in_window() || platform::batch_mode()) return open_project(folder, error, before_close);
    const std::shared_ptr<Opening> o = begin_opening(folder, error, before_close, true);
    if (o == nullptr) return false;
    start_jobs();  // the first pass imports what is new on them
    if (o->updates) return update_then_open(o, before_close != nullptr, error);
    openings().now = o;
    const auto take = [o](Session& s) {
        if (s.openings().now != o) return;  // another project was asked for meanwhile, or none
        s.openings().now.reset();
        std::string why;
        if (!s.take_opening(*o, why)) s.log(core::Severity::Error, "editor", why);
    };
    const std::string key = "project-open-" + std::to_string(++openings().jobs);
    if (!start_background(key, "Opening " + o->project->title(), [o] { o->read_beside(); }, take, error)) {
        openings().now.reset();
        o->read(false, false);
        return take_opening(*o, error);
    }
    ++project_revision_;
    touch("project");
    return true;
}

// A frame's part: the project becomes the session's, with its settings, preferences, views and open scenes.
bool Session::take_opening(Opening& o, std::string& error) {
    JAGE_PROFILE_ZONE("editor.open.take", "editor");
    core::ZoneSequence step("editor.open.check-settings", "editor");
    // git or another program wrote project.json while the project was read: the engine it names now is judged as the first one was
    if (std::string text; platform::read_text(platform::join(o.project->folder(), "project.json"), text) && text != o.file_text) {
        if (std::string refusal; o.project->names_other_engine(refusal)) {
            core::EnginePin pin;
            std::string unread;
            const bool named = platform::read_project_engine_pin(o.project->folder(), pin, unread);
            error = "project.json was changed while the project opened, and it is not opened: " + (mcp_call() && named ? other_engine_text(o.project->folder(), pin) : refusal);
            if (o.reloading) close_project_logs(*o.project);
            return false;
        }
    }
    look_at_types();  // what the engine and the last project registered is no news
    project_ = std::move(o.project);
    open_folder_ = std::make_unique<platform::OpenFolder>(project_->folder());
    platform::set_crash_project(project_->folder());
    // git or another program wrote project.json since: the project is the file's, not the one read before
    if (std::string file, text, why; project_->resolved_root() != nullptr && project_->resolved_root()->inside("project.json", file, why) && platform::read_text(file, text) && text != o.file_text) {
        if (scene::Project now; now.open(project_->resolved_root(), why)) {
            std::erase_if(o.reads, [&](const auto& r) {
                const scene::DocumentEntry *was = project_->document(r.first), *is = now.document(r.first);
                return was == nullptr || is == nullptr || was->path != is->path;
            });
            *project_ = std::move(now);
            o.file_text = std::move(text);
        } else log(core::Severity::Warning, "project", "project.json was changed while the project opened and does not read, the editor shows it as it was before: " + why);
    }
    if (std::string target; project_->cache_outside(target)) log(core::Severity::Warning, "editor", "the project's cache folder is a link to " + target + ", outside the project; derived files are read and written there");
    for (const std::string& unknown : project_->unknown_keys()) log(core::Severity::Warning, "editor", unknown);
    for (const std::string& unknown : assets::package_unknown_keys(project_->folder())) log(core::Severity::Warning, "editor", unknown);
    {
        splash::SplashSettings splash_check;
        std::vector<std::string> splash_issues;
        (void)splash::settings_from_json(splash::project_splash_json(project_->settings(), nullptr), splash_check, splash_issues);
        for (const std::string& si : splash_issues) log(core::Severity::Warning, "splash", si);
        for (const scene::Profile& pr : project_->profiles()) {
            if (pr.settings.type() != core::json::Type::Object || pr.settings.find("splash") == nullptr) continue;
            std::vector<std::string> prof_issues;
            (void)splash::settings_from_json(*pr.settings.find("splash"), splash_check, prof_issues);
            for (const std::string& si : prof_issues) log(core::Severity::Warning, "splash", "profile " + pr.name + ": " + si);
        }
    }
    package_refusal_.clear();
    package_prompt_dismissed = false;
    ++packages_revision_;
    assets_ = std::move(o.assets);
    index_retry_ns_ = index_pause_ns_ = 0;
    const auto missing = o.tools.missing();
    if ((!o.package_refusal.empty() && platform::batch_mode()) || (!missing.empty() && !in_window())) {
        error = missing.empty() ? o.package_refusal : missing;
        if (o.reloading) close_project_logs(*project_);
        if (shaders::project_root() == project_->folder()) shaders::set_project_root({});
        project_.reset();
        open_folder_.reset();
        ++project_revision_;
        touch("project");
        return false;
    }
    if (!o.package_refusal.empty()) {
        package_refusal_ = o.package_refusal;
        log(core::Severity::Warning, "packages", "the project opened without its packages: " + package_refusal_);
    }
    if (assets_ == nullptr) log(core::Severity::Warning, "assets", "asset database did not open");
    if (std::string absent; !assets::project_has_modules(project_->folder(), absent)) log(core::Severity::Error, "packages", absent);
    say_missing_tools();
    // the editor holds the project's index: a jage play beside it leaves the settled marks to this session (manual 10)
    if (assets_ != nullptr) (void)assets_->hold_owner();
    for (const build::MaterialShaderIssue& issue : o.shader_issues) log(issue.used ? core::Severity::Error : core::Severity::Warning, "build", issue.message);
    for (auto& [name, read] : o.reads) {
        read->ended_ns = platform::monotonic_ns();  // kept from here on until a scene's open takes it
        scene_reads_.insert_or_assign(name, std::move(read));
    }
    step.next("editor.open.project-settings");
    remember_project_session(this);
    sim_base_hz = project_hz_ = scene::project_base_rate(*project_, sim::kDefaultBaseHz);
    if (g_playing_sessions == 0) load_project_settings();  // under another session's play the next play of this one loads them
    note_project_on_disk(*project_, std::move(o.file_text));
    step.next("editor.open.preferences");
    material_migration_offered = false;
    if (o.recovers_beside) tell_recovery(*this, o.recovered);
    const bool asked_later = !o.recovers_beside && ask_give_up && !asks_nobody();
    for (const FileTransaction::Recovered& r : o.recovered) if (!r.result.ok && !(asked_later && r.unread)) told_open_.insert(r.id);
    entries_recovered(*this, o.recovered);
    template_id.clear();
    build_and_run = core::json::Value();
    game_view = core::json::Value();
    animation_graph_view = core::json::Value();
    project_window = core::json::Value();
    {
        const platform::EngineRootAccess own_folder(platform::EngineRoot::Preferences, platform::parent_path(preferences_file()), platform::EngineFolderOnly{});
        first_open_ = !platform::exists(preferences_file());
    }
    project_plays_ = 0;
    opening_project_ = true;
    step.next("editor.open.script-types");  // before the scenes: they hold components of the project
    debug_code = o.debug_code;
    extension_trust_ = o.trust;
    auto& tools = editor_code(*this);
    const auto revision = tools.revision;
    const auto windows_revision = tools.windows_revision;
    tools = EditorCode{};
    tools.revision = revision + 1;
    tools.windows_revision = windows_revision + 1;
    tools.disabled = std::move(o.extensions_off);
    tools.installed = std::move(o.tools);
    if (!missing.empty()) log(core::Severity::Warning, "extension", missing);
    for (const auto& p : tools.installed.packages)
        if (!p.error.empty()) log(core::Severity::Error, "extension", p.name + ": " + p.error);
    watch_code_ = o.watches;
    source_present_ = o.source_present;
    first_build_pending_ = !watch_code_ && source_present_ && o.games.empty();
    scripts_saved_ = false;
    script_files_ = std::move(o.scripts);
    scripts_changed_ = false;
    next_script_scan_ = 0;
    editor_present_ = o.editor_present;
    if (std::exchange(trust_on_open, false) && o.extensions && !core::mcp_call() && !asks_nobody() && !replaying()) extension_trust_ = true;
    if (o.extensions && (editor_present_ || std::ranges::any_of(tools.installed.packages, [](const auto& p) { return p.error.empty(); }))) offer_extensions();
    tools.start_packages(*this);
    schema_error_.clear();
    if (project_code && !project_code_open()) {
        unload_edit_schemas();
        log(core::Severity::Info, "script", "the project's C# stays unloaded: a caller without project code opened the project; script.schemas loads it");
    } else if (!o.games.empty()) {
        if (extensions_allowed() && o.trust != true && editor_present_ && !in_window()) refresh_edit_schemas_beside_frame();
        else load_edit_schemas_beside_frame(std::move(o.games), std::move(o.editor));
    } else forget_edit_schemas();
    (void)load_preferences();
    step.next("editor.open.stream-world");
    stream_active_world(false);
    step.next("editor.open.script-build");
    if (auto_compile_schemas && frame_loop) {
        if (editor_present_ && extensions_allowed() && !source_present_ && extension_build_reason().empty()) log(core::Severity::Error, "extension", "Add a C# script in source before building editor extensions.");
        (void)start_schema_build();
    }
    opening_project_ = false;
    step.next("editor.open.settle-issues");
    settle_issues();
    ++project_revision_;
    log(core::Severity::Info, "editor", "opened project " + project_->title());
    step.next("editor.open.views");
    view_event(ViewEvent::ProjectOpened);  // the views read their choices of this project's preferences
    for (const SessionHook& h : session_hook_registry.all()) if (h.project_opened != nullptr) h.project_opened(*this);
    step.next("editor.open.unsaved-work");
    add_terrain_unsaved(*this);            // before the recovery question
    touch("project");
    quiet_open_ = asks_nobody();
    opened_by_ = CallerMarks::current();
    if (o.index != nullptr) adopt_asset_index(*this, std::move(*o.index), assets_->revision(), assets_->folders_revision());
    if (opens_start_scene) open_start_scene();
    if (!frame_loop) offer_recovery();  // the editor asks once its scenes are open
    return true;
}

void Session::open_start_scene() {
    if (project_ == nullptr || active() != nullptr || world_checking()) return;
    for (const scene::DocumentEntry& d : project_->documents()) {
        if (!d.boot) continue;
        if (std::string error; open_scene(d.name, error) == nullptr && !open_when_free(d.name)) log(core::Severity::Warning, "editor", error);
        return;
    }
}

// The manifest and the index of the closed project: in a window a job writes them and frees the records.
void Session::close_assets() {
    if (assets_ == nullptr) return;
    const std::string folder(project_->folder());
    const auto unwritten = [folder](Session& s) { s.log(core::Severity::Warning, "assets", "the asset manifest or index of " + folder + " was not written"); };
    if (in_window()) {
        struct Closed { std::unique_ptr<assets::Database> assets; std::unique_ptr<platform::OpenFolder> folder; bool ok = false; };
        const auto closed = std::make_shared<Closed>();
        const auto written = std::make_shared<std::atomic<bool>>(false);
        closed->assets = std::move(assets_);
        closed->folder = std::move(open_folder_);
        const auto write = [closed, written, users = std::exchange(openings().users, {}), packs = std::exchange(closing_packs_, {})] {
            JAGE_PROFILE_ZONE("write-closed", "assets");
            for (const std::shared_ptr<std::atomic<bool>>& ended : users) while (!ended->load(std::memory_order_acquire)) platform::sleep_ns(1'000'000);
            for (const std::shared_ptr<streaming::PendingBakes>& pack : packs) while (!pack->closed()) platform::sleep_ns(1'000'000);
            closed->ok = closed->assets->save();
            closed->assets->drop_queued_imports();
            closed->assets.reset();
            closed->folder->finish();  // from here on no job that still runs writes into the project
            written->store(true, std::memory_order_release);
        };
        openings().closing.emplace_back(platform::normalize(folder), written);
        std::string error;
        if (!start_background(std::string(kAssetCloseJob) + std::to_string(++openings().jobs), "Writing the asset index", write, [closed, unwritten](Session& s) { if (!closed->ok) unwritten(s); }, error)) {
            finish_closed_streams();  // no frame comes before it
            write();
            if (!closed->ok) unwritten(*this);
        }
        return;
    }
    if (!assets_->save()) unwritten(*this);
    assets_.reset();
}

void Session::close_project_logs(const scene::Project& project) {
    if (recording_.file == nullptr && paused_logs_.empty() && !console_log_.is_open()) return;
    std::string root = project.resolved_root()->resolved();
    if (root.empty()) root = platform::absolute_path(project.folder());
    const auto inside = [&](const std::string& path) {
        return !root.empty() && platform::detail::root_contains(path, root);
    };
    const auto stop = [&](Recording& recording) {
        if (!inside(recording.resolved)) return;
        log(core::Severity::Info, "editor", "Project closed. Command recording stopped at " + recording.path);
        recording = {};
    };
    stop(recording_);
    for (Recording& recording : paused_logs_) stop(recording);
    if (inside(console_log_resolved_)) {
        console_log_.close();
        console_log_path_.clear();
        console_log_resolved_.clear();
    }
}

void Session::close_project() { close_for_opening(nullptr); }

void Session::close_for_opening(Opening* next) {
    drop_opening();
    finish_play_trace(true);
    if (project_) platform::play_recorder().end_session();
    profiler_view = {};
    profiler_capture.reset();
    profiler_files.clear();
    profiler_error.clear();
    if (project_ == nullptr) return;
    stop_material_check();
    end_waiting("the project was closed", Waiting::All);
    core::ZoneSequence step("editor.close.jobs", "editor");
    for (const SessionHook& h : session_hook_registry.all()) if (h.project_closing != nullptr) h.project_closing(*this);
    finish_save();
    // a step whose files change now is made before its project goes
    finish_edit_files();
    if (!files_title_.empty()) { closing_files_ = true; stop_yielding_files(); finish_background(); closing_files_ = false; }
    run_steps(true);
    stop_asset_walks();
    if (!in_window()) finish_background_job(kCacheClearJob);
    else if (clearing_cache()) openings().closing.emplace_back(platform::normalize(project_->folder()), openings().cleared);
    stop_leftovers();
    // in a window these end beside the frames: the job that writes the closed project's index waits for those that use the database
    if (!in_window()) { finish_background_job(kAssetIndexJob); finish_background_job(kLeftoversJob); }
    end_asset_scan("the project was closed", true);
    step.next("editor.close.project-file");
    graphs.files.clear();
    inspector_lock_.reset();
    inspected_volume.clear();
    inspected_texture.clear();
    graph_choice.clear();
    inspected_content.clear();
    expanded_volume_profiles.clear();
    folded_volume_effects.clear();
    project_dirty_ = false;
    project_keep_disk_ = false;
    project_dirty_holder_.clear();
    project_unsaved_why_.clear();
    stop_project_save("the project was closed");
    // a compile for Play belongs to the project it compiles: closing it ends the compile and Play does not start
    if (play_build_ != 0) {
        play_build_ended_ = std::exchange(play_build_, std::uint64_t{0});
        if (operations_ != nullptr) (void)operations_->cancel(play_build_ended_);
        play_refusal_ = "Play was cancelled: the project was closed while its C# compiled";
        log(core::Severity::Info, "play", play_refusal_);
    }
    drop_play_start();
    play_ready_ = play_held_ = false;
    play_write_ = PlayWrite::None;
    play_save_.reset();
    play_code_.clear();
    play_load_.clear();
    play_modules_.clear();
    play_pressed_ns_ = 0;
    project_plays_ = 0;
    step.next("editor.close.preferences");
    std::string error;
    (void)save_preferences(error);
    step.next("editor.close.play");
    waiting_issues_.clear();
    new_script_ = false;
    cancel_schema_build();
    stop_world_check();
    waiting_world_.clear();
    refused_world_.clear();
    release_viewport_annotate(*this);
    closing_project_ = true;
    stop();
    stop_audition(*this);
    closing_project_ = false;
    unload_edit_schemas();
    editor_code(*this).stop_packages(*this);
    editor_code(*this).installed = {};
    refresh_next_.reset();
    schemas_next_.clear();
    schema_error_.clear();
    step.next("editor.close.world");
    flush_all_world_rehomes(false);
    end_world_editing();
    recovered_rehomes_.clear();
    pointer_drag_active_ = false;
    step.next("editor.close.views");
    view_event(ViewEvent::ProjectClosing);
    scripting::bindings::unbind_quality(game_quality_.get());
    if (!game_hosted) game_quality_.reset();
    unsaved_work_.clear();  // each belongs to this project
    release_scene_view(*this, in_window() ? note_database_job() : nullptr);  // its renderer holds the project's assets
    release_edit_mirror(*this);
    step.next("editor.close.assets");
    stop_language_server();
    if (!in_window()) finish_background_job(kAssetIndexJob);
    assets_written_ = ~std::uint64_t{0};
    close_assets();
    if (open_folder_ != nullptr && in_window()) open_folder_->close();
    if (!in_window()) finish_closed_streams();
    open_folder_.reset();
    step.next("editor.close.recovery");
    leave_recovery();
    step.next("editor.close.documents");
    prefab_returns_.clear();
    prefab_revision_ = 0;
    prefab_global_revision_ = 0;
    prefab_path_revisions_.clear();
    held_.reset();
    effects_changed_.clear();
    documents_.clear();
    scene_reads_.clear();
    forget_project_steps();
    active_.clear();
    selection_.clear();
    primary_ = {};
    if (shaders::project_root() == project_->folder()) shaders::set_project_root({});  // another session's root stays
    if (next != nullptr) next->reloading = next->project->folder() == project_->folder();
    if (next == nullptr || !next->reloading) {
        close_project_logs(*project_);
        unread_error_ = covered_error_ = said_ = 0;
        ++said_revision_;
    }
    Session* survivor = forget_project_session(this);
    scene::unload_project(this);
    project_.reset();
    if (survivor != nullptr && g_playing_sessions == 0 && !scene::loaded_project_host()) survivor->load_project_settings();
    platform::set_crash_project({});
    sim_base_hz = project_hz_ = sim::kDefaultBaseHz;
    template_id.clear();
    build_and_run = core::json::Value();
    game_view = core::json::Value();
    animation_graph_view = core::json::Value();
    project_window = core::json::Value();
    package_refusal_.clear();
    package_prompt_dismissed = false;
    ++packages_revision_;
    ++project_revision_;
    touch("project");
}

constinit core::Registry<SessionHook> session_hook_registry{"editor session hooks", "editor", [](const SessionHook& h) noexcept { return h.name; }};

std::unique_lock<scripting::bindings::ServicesMutex> Session::asset_lock() { return scripting::bindings::lock_services(); }

bool Session::save_assets() { const auto hold = asset_lock(); return assets_ == nullptr || assets_->save_manifest(); }

// Also before a question about files on disk: what an import rewrote there is this editor's own write.
void Session::take_asset_events() {
    const auto hold = asset_lock();
    if (assets_ == nullptr) return;
    // the events of a command's scan too: the viewport reads the sprite pages they touch again
    const std::vector<assets::ChangeEvent> events = assets_->take_events();
    asset_turns_raised_ = asset_turns_raised_ || !events.empty();  // a reader that waited for an import ended it, and no pass counts it
    for (const assets::ChangeEvent& e : events) {
        if (e.type == assets::ChangeEvent::Failed) {
            const auto r = assets_->find(e.id);
            log(core::Severity::Warning, "assets", "import failed: " + e.path + (r != nullptr && !r->error.empty() ? ": " + r->error : std::string()));
        }
        else if (e.type == assets::ChangeEvent::Rebased) {
            for (const assets::FileRewrite& f : e.rewrites)
                for (const auto& d : documents_)
                    if (std::string folder, why; project_->scene_relative(d->name, folder, why) && f.path.starts_with(folder + "/")) note_own_write(d->name, std::string_view(f.path).substr(folder.size() + 1), f.before, f.after);
            if (!e.rewrites.empty()) check_prefab_files();
            rebases_asked_.push_back(e.id);
        }
        else if (e.type != assets::ChangeEvent::Added) {
            if (e.type == assets::ChangeEvent::Imported && assets::is_ui_text_path(e.path))
                for (const assets::Issue& i : assets_->issues()) if (i.id == e.id) log(core::Severity::Warning, "assets", e.path + (i.reason.starts_with("line ") ? ":" + i.reason.substr(5) : ": " + i.reason));
            if (const auto r = e.type == assets::ChangeEvent::Imported ? assets_->find(e.id) : nullptr; r != nullptr && r->kind == assets::Kind::Model)
                if (const std::string levels = assets::level_meshes_text(*r); !levels.empty()) log(core::Severity::Info, "assets", e.path + " holds the levels " + levels + ": a vegetation plant takes them as one (Vegetation Levels)");
            if (e.type == assets::ChangeEvent::Modified && e.path.ends_with(".particles.json")) {
                std::string verr;
                if (in_window()) effects_changed_[e.id.value] = e.path;
                else {
                    if (!vfx::bind_database_asset(*assets_, e.id.value, verr)) log(core::Severity::Warning, "vfx", verr);
                    ++particle_asset_change_serial_;
                }
            }
            if (!asset_changes_overflowed_) asset_changes_.push_back(e.id.value);
            ++asset_change_serial_;
        }
    }
    constexpr std::size_t kMostChanges = 65536;
    if (asset_changes_.size() > kMostChanges) { asset_changes_.clear(); asset_changes_overflowed_ = true; }
    if (!events.empty())
        for (const SessionHook& h : session_hook_registry.all()) if (h.asset_events != nullptr) h.asset_events(*this, events);
    if (!in_window()) (void)step_open_rebases(assets::Database::kNoEnd);
}

std::string_view Session::use_kind() const noexcept { return in_window() ? "edit" : frame_loop ? "edit without a window" : "edit, one command"; }

// An editor's start is through once it asked its derivation cache for nothing new for ten seconds: then its list counts, and the log says what was derived.
void Session::step_derived_use() {
    assets::DerivationCache::UseSession* const use = assets_ != nullptr ? assets_->use() : nullptr;
    if (use == nullptr) return;
    use->tick();
    if (use->quiet_ns() < 10'000'000'000) return;
    use->started([](const assets::DerivationCache::UseSession::Use& of) {
        if (of.made != 0) core::emit(core::Severity::Info, "startup", assets::DerivationCache::UseSession::made_text(of));
    });
}

// A window reads the changed effects on a job; the views bind what they name of them at its end.
void Session::step_changed_effects() {
    if (effects_changed_.empty() || assets_ == nullptr || background_running("vfx.changed")) return;
    struct Changed { std::uint64_t id = 0; std::string path, file, error; };
    const auto list = std::make_shared<std::vector<Changed>>();
    for (const auto& [id, path] : effects_changed_) list->push_back({id, path, assets_->checked_file(path), {}});
    std::string refused;
    if (!start_background("vfx.changed", "", [list] { for (Changed& c : *list) (void)vfx::bind_asset_file(c.id, c.file, c.path, c.error); },
                          [list](Session& s) {
                              for (const Changed& c : *list) if (!c.error.empty()) s.log(core::Severity::Warning, "vfx", c.error);
                              ++s.particle_asset_change_serial_;
                          }, refused)) return;  // the next frame asks again
    effects_changed_.clear();
}

void Session::poll_assets() {
    const auto hold = asset_lock();
    if (assets_ == nullptr || !files_title_.empty()) return;  // files on their way would be followed by their content: two alike would exchange their ids
    asset_poll_requested_ = false;
    (void)assets_->hold_owner();
    assets_->wait_for_sets(in_window() || walk_in_background);
    const std::uint64_t folders = assets_->folders_revision();
    take_asset_pass(folders, assets_->poll());
}

bool Session::client_beside() const noexcept { return frame_loop && unattended() && at_once_ == 0 && jobs::started(); }
bool Session::rescans_beside() const noexcept { return client_beside() || (in_window() && !replaying() && at_once_ == 0 && jobs::started()); }

struct Session::AssetScanning {
    const assets::Database* database = nullptr;
    std::vector<AskedScan> answers;
    std::string key;
    std::shared_ptr<std::atomic<bool>> stop = std::make_shared<std::atomic<bool>>(false);
    assets::Database::Walk walk;
    AssetScan result;
    bool walk_wanted = false, importing = false, saved = false;
    bool failed = false;  // the failed imports run again: held until a pass has taken a walk that looked for them
    std::int64_t looked_ns = 0;
    core::Work work{"Rescan Assets"};
    CallerMarks caller;
};

struct Session::AssetWalk {
    const assets::Database* database = nullptr;
    std::shared_ptr<std::atomic<bool>> stop = std::make_shared<std::atomic<bool>>(false);
    assets::Database::Walk walk;
    std::atomic<bool> ended{false};
};

void Session::scan_beside(std::function<void(Session&, const AssetScan&)> then, bool failed) {
    scans_asked_.push_back({std::move(then), CallerMarks::current(), failed});
    if (asset_scan_ == nullptr) begin_asset_scan();
}

void Session::begin_asset_scan() {
    const auto scan = std::make_shared<AssetScanning>();
    if (!scans_asked_.empty()) {
        scan->caller = scans_asked_.front().caller;
        std::vector<AskedScan> rest;
        for (AskedScan& a : scans_asked_) {
            if (a.caller.same_call(scan->caller)) {
                scan->failed = scan->failed || a.failed;
                scan->answers.push_back(std::move(a));
            } else {
                rest.push_back(std::move(a));
            }
        }
        scans_asked_ = std::move(rest);
    } else {
        scan->caller = CallerMarks::current();
    }
    scan->database = assets_.get();
    asset_scan_ = scan;
    scan->work.step("Reading");
    if (assets_ == nullptr) { end_asset_scan("no asset database"); return; }
    scan->result.before = assets_->manifest_snapshot()->entries().size();
    walk_for_scan();
}

// The scan's walk, once no pass is open. The watcher makes none meanwhile: its pass would leave this one stale.
void Session::walk_for_scan() {
    const std::shared_ptr<AssetScanning> scan = asset_scan_;
    scan->walk_wanted = assets_->pass_open();
    if (scan->walk_wanted) return;
    if (asset_walk_ != nullptr) asset_walk_->stop->store(true, std::memory_order_release);
    asset_walk_.reset();
    scan->key = "asset-scan-" + std::to_string(++openings().jobs);  // one of a closed project may still end
    std::string error;
    bool started = false;
    {
        const CallerMarksScope as_caller(scan->caller);
        started = start_background(scan->key, "Rescan Assets", [scan, walk = assets_->walker(assets::ScanMode::Unsure, {.stop = scan->stop, .failed = scan->failed})] { scan->walk = walk(); }, [scan](Session& s) {
            if (s.asset_scan_ != scan || scan->stop->load(std::memory_order_acquire) || s.assets_.get() != scan->database) return;
            const auto hold = s.asset_lock();
            (void)s.assets_->hold_owner();
            if (!s.assets_->begin_scan(std::move(scan->walk), assets::ScanMode::Unsure, kPassBudget)) { scan->walk_wanted = true; return; }
            scan->failed = false;
            scan->work.step("Importing");
            scan->importing = true;
        }, error);
    }
    if (!started) end_asset_scan(error);
}

void Session::step_asset_scan() {
    const std::shared_ptr<AssetScanning> scan = asset_scan_;
    if (scan != nullptr && scan->walk_wanted && files_title_.empty()) {
        if (!walks_beside() && assets_->pass_open()) take_open_turn();  // no watcher goes on with it here
        walk_for_scan();
    }
    if (scan == nullptr || !scan->importing) return;
    constexpr std::int64_t kBetweenLooks = 100'000'000;
    const std::int64_t now = platform::monotonic_ns();
    if (assets_->pass_open() ? walks_beside() : now - scan->looked_ns < kBetweenLooks) return;  // the window's step_asset_pass goes on with an open pass
    scan->looked_ns = now;
    std::string error;
    std::shared_ptr<std::atomic<bool>> used;
    bool started = false;
    {
        const CallerMarksScope as_caller(scan->caller);
        std::function<bool()> save;
        {
            const auto hold = asset_lock();
            if (!assets_->scan_ended(kPassBudget)) return;
            take_asset_events();
            scan->importing = false;
            scan->result.after = assets_->manifest_snapshot()->entries().size();
            scan->result.records = assets_->records().size();
            save = assets_->saver();
        }
        scan->work.step("Writing");
        const std::uint64_t revision = assets_revision_;
        used = note_database_job();
        started = start_background(scan->key, "Rescan Assets", [scan, used, save = std::move(save), db = assets_.get()] {
            for (const assets::StaleReference& r : assets::stale_references(*db)) scan->result.stale.push_back(assets::stale_reference_text(r));
            scan->result.unreadable = db->unlisted_sources();
            scan->saved = save();
            used->store(true, std::memory_order_release);
        }, [scan, revision](Session& s) {
            if (s.asset_scan_ != scan) return;
            const bool all = scan->saved && s.assets_revision_ == revision;
            s.touch("assets");
            if (all) s.assets_written_ = s.assets_revision_;
            s.end_asset_scan(scan->saved ? std::string() : "cannot write the asset manifest");
        }, error);
    }
    if (!started) { used->store(true, std::memory_order_release); end_asset_scan(error); }
}

// A job that uses the open project's database says so before it starts, and stores true at its end: a close waits for it on its own job.
std::shared_ptr<std::atomic<bool>> Session::note_database_job() {
    std::vector<std::shared_ptr<std::atomic<bool>>>& users = openings().users;
    std::erase_if(users, [](const auto& ended) { return ended->load(std::memory_order_acquire); });
    return users.emplace_back(std::make_shared<std::atomic<bool>>(false));
}

void Session::note_closing_pack(std::shared_ptr<streaming::PendingBakes> pack) {
    std::erase_if(closing_packs_, [](const auto& p) { return p->closed(); });
    closing_packs_.push_back(std::move(pack));
}

void Session::end_asset_scan(std::string error, bool closing) {
    const std::shared_ptr<AssetScanning> scan = std::exchange(asset_scan_, nullptr);
    if (scan == nullptr && !closing) return;
    std::vector<AskedScan> waiting = closing ? std::exchange(scans_asked_, {}) : std::vector<AskedScan>{};
    if (scan != nullptr) {
        scan->result.error = closing ? error : std::move(error);
        for (const AskedScan& a : scan->answers) { const CallerMarksScope as_caller(a.caller); a.then(*this, scan->result); }
    }
    if (closing) {
        AssetScan cancelled;
        cancelled.error = std::move(error);
        for (const AskedScan& a : waiting) { const CallerMarksScope as_caller(a.caller); a.then(*this, cancelled); }
        while (!scans_asked_.empty()) {
            for (const AskedScan& a : std::exchange(scans_asked_, {})) { const CallerMarksScope as_caller(a.caller); a.then(*this, cancelled); }
        }
        return;
    }
    if (!scans_asked_.empty() && asset_scan_ == nullptr) begin_asset_scan();
}

void Session::take_imports() { if (assets_ != nullptr && assets_->imports_ended() != 0) take_open_turn(); }

void Session::run_steps(bool closing) {
    // one after the other: a step that closes the project runs all the others for the last time
    const std::uint64_t round = ++steps_round_;
    std::ptrdiff_t at = 0;
    for (std::size_t left = steps_.size(); left > 0; --left) {
        DeferredStep step = std::move(steps_[static_cast<std::size_t>(at)]);
        steps_.erase(steps_.begin() + at);
        bool over = false;
        {
            const CallerMarksScope as_caller(step.caller);
            over = step.run(*this, closing) || closing;
        }
        const bool here = steps_round_ == round;
        if (!over) steps_.insert(steps_.begin() + (here ? at++ : 0), std::move(step));
        if (!here) return;
    }
}

// The passes and a rescan that read the folder now: their database closes, or the editor does.
void Session::stop_asset_walks() {
    if (asset_walk_ != nullptr) asset_walk_->stop->store(true, std::memory_order_release);
    asset_walk_.reset();
    set_look_.reset();
    written_sets_.clear();
    rebases_asked_.clear();
    open_rebases_.reset();
    asset_turns_raised_ = false;
    if (asset_scan_ == nullptr) return;
    asset_scan_->stop->store(true, std::memory_order_release);
    if (!in_window()) finish_background_job(std::string(asset_scan_->key));
}
bool Session::asset_walk_ended() const { return asset_walk_ != nullptr && asset_walk_->ended.load(std::memory_order_acquire); }

void Session::poll_assets_in_background() {
    if (!jobs::started()) { poll_assets(); return; }
    if (!files_title_.empty() || (asset_walk_ != nullptr && !asset_walk_ended())) return;
    const auto hold = asset_lock();
    const std::shared_ptr<AssetWalk> done = std::exchange(asset_walk_, nullptr);
    if (assets_ == nullptr || (asset_scan_ != nullptr && !asset_scan_->importing)) return;
    if (done != nullptr && done->database == assets_.get()) {
        (void)assets_->hold_owner();
        const std::uint64_t folders = assets_->folders_revision();
        take_asset_turn(folders, assets_->poll(std::move(done->walk), !in_window() && !walk_in_background, kPassBudget));
        return;
    }
    // the pass that is open goes first, and a walk beside a whole share of waiting imports would read nothing
    if (assets_->pass_open() || assets_->imports_full(kPassShare)) return;
    asset_poll_requested_ = false;
    auto next = std::make_shared<AssetWalk>();
    next->database = assets_.get();
    jobs::JobDesc job;
    job.name = "asset-walk";
    job.subsystem = "assets";
    job.background = true;
    assets_->wait_for_sets(in_window() || walk_in_background);  // a run that looks once waits for nothing
    assets::Database::WalkShare share = kPassShare;
    share.only = std::exchange(written_sets_, {});
    share.stop = next->stop;
    job.fn = [next, wakes = frame_loop, walk = assets_->walker(assets::ScanMode::Stamps, share)]() mutable {
        if (!next->stop->load(std::memory_order_acquire)) next->walk = walk();
        walk = nullptr;  // the state it looked at is freed here
        next->ended.store(true, std::memory_order_release);
        if (wakes) platform::wake_events();
    };
    asset_walk_ = next;
    jobs::run(std::move(job));
}

void Session::take_asset_pass(std::uint64_t folders, std::size_t polled, bool turns) {
    take_asset_events();
    asset_turns_raised_ = asset_turns_raised_ || polled > 0 || assets_->folders_revision() != folders;
    if ((!turns || !assets_->pass_open()) && std::exchange(asset_turns_raised_, false)) touch("assets");  // once a pass: every panel follows it
}

// From the database's records; a session whose passes run beside its frames waits for the one that lists every file.
void Session::say_missing_tools() {
    const bool listed = assets_ != nullptr && assets_->listed();
    tools_unsaid_ = assets_ != nullptr && !listed && walks_beside();
    if (tools_unsaid_) return;
    for (const std::string& line : listed ? assets::missing_tools_lines(*assets_) : assets::missing_tools_lines(project_->folder())) log(core::Severity::Info, "packages", line);
}

void Session::take_asset_turn(std::uint64_t folders, std::size_t raised) {
    asset_turn_ns_ = platform::monotonic_ns();
    take_asset_pass(folders, raised, true);
    if (assets_->pass_open()) return;
    if (tools_unsaid_ && assets_->listed()) say_missing_tools();
    if (assets_->reads_on(kPassShare)) request_asset_poll();
    // no frame writes the index: a window's publish_assets() does it beside them
    if (in_window()) { if (assets_->take_index_due()) touch("assets"); }
    else if (walk_in_background && !writing_assets() && asset_turn_ns_ >= index_retry_ns_ && assets_->take_index_due()) write_index_beside();
}

void Session::write_index_beside() {
    const auto written = std::make_shared<bool>(false);
    const auto ended = [written, of = assets_.get()](Session& s) {
        if (s.assets_.get() != of) return;  // its project closed, which wrote it
        const bool failed = !*written;
        if (failed) of->index_unwritten();
        const bool told = s.index_pause_ns_ != 0;
        s.index_pause_ns_ = failed ? next_index_pause(s.index_pause_ns_) : 0;
        s.index_retry_ns_ = platform::monotonic_ns() + s.index_pause_ns_;
        if (failed && !told) s.log(core::Severity::Warning, "assets", "the asset index was not written: it is tried again");
    };
    const auto gone = note_database_job();
    std::string error;
    const std::function<bool()> save = assets_->saver(assets::Database::Written::Index);
    if (start_background(kAssetIndexJob, "Writing the asset index", [save, written, gone] { *written = save(); gone->store(true, std::memory_order_release); }, ended, error)) return;
    *written = save();
    gone->store(true, std::memory_order_release);
    ended(*this);
}

// A frame's part of a pass that is open, and of the imports that ended since the last one.
void Session::step_asset_pass() {
    if (!step_open_rebases(platform::monotonic_ns() + kPassBudget)) return;
    if (!walks_beside() || assets_ == nullptr || !files_title_.empty()) return;
    look_at_written_sets();
    const std::size_t running = assets_->in_flight(), ended = assets_->imports_ended();
    const bool due = running != 0 && (ended >= running || platform::monotonic_ns() - asset_turn_ns_ >= kBetweenTurns);
    if (assets_->pass_open() || due) take_open_turn();
}

struct Session::SetLook {
    const assets::Database* database = nullptr;
    std::vector<std::string> files;
    std::atomic<bool> ended{false};
};

// A texture set that another program writes: its few files are looked at between the walks, so it shows soon after the last byte.
void Session::look_at_written_sets() {
    if (set_look_ != nullptr) {
        if (!set_look_->ended.load(std::memory_order_acquire)) return;
        const std::shared_ptr<SetLook> done = std::exchange(set_look_, nullptr);
        if (done->database == assets_.get() && !done->files.empty()) { written_sets_ = std::move(done->files); request_asset_poll(); }
        return;
    }
    const std::int64_t now = platform::monotonic_ns();
    if (!jobs::started() || !assets_->sets_written() || asset_walk_ != nullptr || !written_sets_.empty() || now - set_looked_ns_ < kBetweenSetLooks) return;
    set_looked_ns_ = now;
    set_look_ = std::make_shared<SetLook>();
    set_look_->database = assets_.get();
    jobs::JobDesc job;
    job.name = "texture-set-look";
    job.subsystem = "assets";
    job.background = true;
    job.fn = [to = set_look_, wakes = frame_loop, look = assets_->set_look()] {
        to->files = look();
        to->ended.store(true, std::memory_order_release);
        if (wakes) platform::wake_events();
    };
    jobs::run(std::move(job));
}

void Session::take_open_turn() {
    const auto hold = asset_lock();
    const std::uint64_t folders = assets_->folders_revision();
    take_asset_turn(folders, assets_->poll_on(kPassBudget));
}

double Session::asset_pass_wait() const {
    if (open_rebases_ != nullptr || !rebases_asked_.empty()) return 0;
    if (!walks_beside() || assets_ == nullptr || !files_title_.empty()) return 1e9;
    if (assets_->pass_open() || asset_poll_requested_ || asset_walk_ended() || (asset_scan_ != nullptr && asset_scan_->walk_wanted)) return 0;
    return assets_->in_flight() != 0 ? 0.05 : assets_->sets_written() ? static_cast<double>(kBetweenSetLooks) / 1e9 : 1e9;
}

namespace {
// each entity whose Transform the rebase changed, with its new Transform
void transform_changes(const core::json::Value& before, const core::json::Value& after, std::vector<scene::Command>& out) {
    const core::json::Value* id = after.find("id");
    const core::json::Value* bc = before.find("components");
    const core::json::Value* ac = after.find("components");
    const core::json::Value* bt = bc != nullptr ? bc->find("Transform") : nullptr;
    const core::json::Value* at = ac != nullptr ? ac->find("Transform") : nullptr;
    if (id != nullptr && id->type() == core::json::Type::String && bt != nullptr && at != nullptr && core::json::write(*bt) != core::json::write(*at))
        out.push_back(scene::cmd_set_component(scene::LocalId::parse(id->as_string()), "Transform", *at));
    const core::json::Value* bk = before.find("children");
    const core::json::Value* ak = after.find("children");
    if (bk == nullptr || ak == nullptr || bk->type() != core::json::Type::Array || ak->type() != core::json::Type::Array || bk->as_array().size() != ak->as_array().size()) return;
    for (std::size_t i = 0; i < ak->as_array().size(); ++i) transform_changes(bk->as_array()[i], ak->as_array()[i], out);
}
}  // namespace

struct Session::OpenRebases {
    std::vector<assets::AssetId> models;
    std::unordered_map<std::string, std::uint32_t> ids;  // a sub-asset's id as a component writes it, and its model
    std::vector<std::string> documents;
    std::vector<scene::LocalId> entities;                // of the document it is at
    std::map<std::uint32_t, std::vector<scene::LocalId>> placed;  // there: a model and the roots that hold copies of it
    std::size_t at_model = 0, at_document = 0, at_entity = 0;
    void find_in(const core::json::Value& v, std::vector<std::uint32_t>& out) const {
        if (v.type() == core::json::Type::String) { if (const auto at = ids.find(v.as_string()); at != ids.end()) out.push_back(at->second); }
        else if (v.type() == core::json::Type::Array) { for (const core::json::Value& x : v.as_array()) find_in(x, out); }
        else if (v.type() == core::json::Type::Object) { for (const auto& [key, x] : v.as_object()) find_in(x, out); }
    }
};

bool Session::step_open_rebases(std::int64_t until) {
    const auto over = [&] { return platform::monotonic_ns() >= until; };
    while (open_rebases_ != nullptr || !rebases_asked_.empty()) {
        if (assets_ == nullptr) { open_rebases_.reset(); rebases_asked_.clear(); return true; }
        if (open_rebases_ == nullptr) {
            open_rebases_ = std::make_shared<OpenRebases>();
            open_rebases_->models = std::exchange(rebases_asked_, {});
            for (const std::unique_ptr<OpenDocument>& d : documents_) open_rebases_->documents.push_back(d->name);
        }
        OpenRebases& run = *open_rebases_;
        while (!run.documents.empty() && run.at_model < run.models.size()) {
            const auto at = static_cast<std::uint32_t>(run.at_model++);
            if (const std::shared_ptr<const assets::AssetRecord> r = assets_->find(run.models[at]); r != nullptr) for (const assets::SubAsset& sub : r->subassets) run.ids.emplace(sub.id.str(), at);
            if (over()) return false;
        }
        for (; run.at_document < run.documents.size(); ++run.at_document) {
            const auto open = std::ranges::find(documents_, run.documents[run.at_document], [](const std::unique_ptr<OpenDocument>& d) { return d->name; });
            if (open == documents_.end()) { run.entities.clear(); run.placed.clear(); run.at_entity = 0; continue; }
            scene::Document& doc = *(*open)->doc;
            if (run.entities.empty()) run.entities = doc.all();
            std::vector<std::uint32_t> found;
            while (run.at_entity < run.entities.size()) {
                const scene::Entity* e = doc.find(run.entities[run.at_entity++]);
                if (e == nullptr) continue;
                found.clear();
                for (const auto& [type, value] : e->components) run.find_in(value, found);
                if (!found.empty()) {
                    while (e->parent.valid()) e = doc.find(e->parent);
                    for (const std::uint32_t m : found) if (std::vector<scene::LocalId>& roots = run.placed[m]; std::ranges::find(roots, e->id) == roots.end()) roots.push_back(e->id);
                }
                if ((run.at_entity & 31u) == 0 && over()) return false;
            }
            while (!run.placed.empty()) {
                const auto next = run.placed.extract(run.placed.begin());
                rebase_open_document(**open, run.models[next.key()], next.mapped());
                if (over()) return false;
            }
            run.entities.clear();
            run.at_entity = 0;
        }
        open_rebases_.reset();
    }
    return true;
}

void Session::rebase_open_document(OpenDocument& d, assets::AssetId model, std::span<const scene::LocalId> roots) {
    const std::shared_ptr<const assets::AssetRecord> r = assets_->find(model);
    const core::json::Value* rebased = r != nullptr && r->kind == assets::Kind::Model ? r->metadata.find("rebased") : nullptr;
    if (rebased == nullptr || rebased->type() != core::json::Type::Object) return;
    std::vector<std::string> ids;
    for (const assets::SubAsset& sub : r->subassets) ids.push_back(sub.id.str());
    std::vector<scene::Command> commands;
    int nodes = 0;
    for (const scene::LocalId root : roots) {
        if (d.doc->find(root) == nullptr) continue;
        const core::json::Value before = d.doc->entity_json(root);
        core::json::Value after = before;
        const assets::PlacedRebase done = assets::rebase_placed_model(after, *rebased, ids);
        nodes += done.nodes;
        if (done.nodes > 0) transform_changes(before, after, commands);
    }
    if (commands.empty()) return;
    finish_open_edit();
    const std::size_t steps = d.undo->steps_made();
    const scene::Result res = d.undo->apply(scene::cmd_batch(std::move(commands)));
    // what stands of it is a step of the world; no edit of the person's, so a waiting re-home stays
    if (world_editing_ != nullptr && in_edited_world(d.name) && d.undo->steps_made() != steps) {
        world_editing_->undo.push_back({d.name});
        world_editing_->undo_ids.push_back(++world_editing_->next_step_id);
        join_merges_ = false;
        end_world_redo(d);
    }
    if (res.partial) { mark_unsaved(d); ++d.revision; ++edits_; touch("edit"); }
    if (!res.ok) { log(core::Severity::Warning, "assets", r->path + ": the placed copy in " + d.name + " was not rebased: " + res.reason); return; }
    mark_unsaved(d);
    ++d.revision;
    ++edits_;
    log(core::Severity::Info, "assets", r->path + ": " + std::to_string(nodes) + " placed nodes in the open document " + d.name + " rebased onto the import that bakes the file's axes; save it to keep them");
}

std::vector<std::uint64_t> Session::take_asset_changes() {
    const auto hold = asset_lock();
    std::vector<std::uint64_t> out;
    if (asset_changes_overflowed_) out.assign(1, 0);
    else out.swap(asset_changes_);
    asset_changes_.clear();
    asset_changes_overflowed_ = false;
    return out;
}

bool Session::start_language_server(std::string& error) {
    if (project_ == nullptr) { error = "no project"; return false; }
    lsp_ = std::make_unique<LanguageServer>();
    std::vector<std::string_view> args;
    if (language_server_command == "clangd") { args.push_back("--background-index=false"); args.push_back("--log=error"); }
    if (!lsp_->start(language_server_command, args, project_->folder(), error)) { lsp_.reset(); return false; }
    log(core::Severity::Info, "script", "language server started: " + language_server_command);
    return true;
}
void Session::stop_language_server() { lsp_.reset(); }

bool Session::cache_file(std::string_view relative, std::string& full, std::string& error) {
    full.clear();
    if (project_ == nullptr) { error = "no project"; return false; }
    // below cache/ the cache root decides, which may be a link to another disk
    std::string folder;
    const std::string_view parent = platform::parent_path(relative);
    if (!parent.empty() && (!project_->cache_file(parent, folder, error) || !platform::create_directories(folder))) {
        if (error.empty()) error = "cannot create " + folder;
        return false;
    }
    return project_->cache_file(relative, full, error);
}

bool Session::journal_file(std::string name, std::string& path, std::string& error) {
    std::replace(name.begin(), name.end(), '/', '_');
    return cache_file("journal-" + name + ".log", path, error);
}

void Session::load_scene_into(OpenDocument& d) {
    d.undo = std::make_unique<scene::UndoStack>(*d.doc);
    d.undo->set_side(&side_);
    d.undo->leave_drops_to_owner();
    d.undo->on_step([this] { if (!project_turning_ && project_steps(true) != 0) project_stack().clear_redo(); });
    if (in_window()) {
        std::vector<std::string> named;
        for (const scene::LocalId id : d.doc->all()) if (const scene::Entity* const e = d.doc->find(id); e->prefab != nullptr) named.push_back(e->prefab->path);
        read_prefabs_ahead(named);
    }
    std::string journal, error;
    if (!journal_file(d.name, journal, error)) { log(core::Severity::Warning, "scene", "no undo journal for " + d.name + ": " + error); return; }
    (void)platform::remove_file(journal);
    d.undo->set_journal(journal);
}

void OpenDocument::note_loaded() {
    known = doc->files();
    for (const scene::DocumentFile& f : doc->files_read())
        if (const auto it = known.find(f.name); it != known.end()) seen[f.name] = SeenFile{f.size, it->second, f.modified_ns};
}

bool Session::clearing_cache() const {
    const Openings& o = const_cast<Session*>(this)->openings();
    return background_running(kCacheClearJob) && project_ != nullptr && o.clearing == platform::normalize(project_->folder());
}

bool Session::start_cache_clear(std::function<void()> clear, std::function<void(Session&)> finish, std::string& error) {
    const auto cleared = std::make_shared<std::atomic<bool>>(false);
    const auto work = [clear = std::move(clear), cleared] { clear(); cleared->store(true, std::memory_order_release); };
    if (!start_background(kCacheClearJob, "Clearing the project cache", work, std::move(finish), error)) return false;
    openings().clearing = platform::normalize(project_->folder());
    openings().cleared = cleared;
    return true;
}

void Session::stop_material_check() {
    if (openings().stop_check != nullptr) openings().stop_check->store(true, std::memory_order_release);
}

// Colliders the load ladder gave a material that exists only in memory: the project migration writes them (manual 35). Once a project,
// and beside a window's frames, since it reads every object file.
void Session::check_material_migration() {
    if (std::exchange(material_migration_offered, true)) return;
    const auto offer = [](Session& s) {
        s.log(core::Severity::Warning, "physics", "this project's colliders name physics materials the scene format 4 step made in memory from their friction and restitution: run physics.material.migrate (jage physics materials migrate) to write them as documents; jage build refuses the project until then");
    };
    if (in_window()) {
        const auto needs = std::make_shared<bool>(false);
        const auto stop = std::make_shared<std::atomic<bool>>(false);
        std::string error;
        const auto look = [needs, stop, folder = std::string(project_->folder())] {
            scene::Project own;
            std::string why;
            *needs = own.open(folder, why) && physics::project_needs_material_migration(own, stop.get());
        };
        if (start_background("material-migration-" + std::to_string(++openings().jobs), {}, look, [needs, stop, offer](Session& s) { if (*needs && !stop->load(std::memory_order_acquire)) offer(s); }, error, JobPanels::Leave)) {
            openings().stop_check = stop;
            return;
        }
    }
    if (physics::project_needs_material_migration(*project_)) offer(*this);
}

OpenDocument* Session::open_scene(std::string_view name, std::string& error) JAGE_LIFETIMEBOUND {
    if (project_ == nullptr) { error = "no project"; return nullptr; }
    openings().refused = false;
    if (OpenDocument* existing = document(name)) { existing->by_name = true; if (active_ != existing->name) { activate(existing->name); touch("scene"); } return existing; }
    auto d = std::make_unique<OpenDocument>();
    d->name = std::string(name);
    d->by_name = true;
    d->doc = std::make_unique<scene::Document>();
    std::vector<scene::Issue> issues;
    std::string why;
    bool loaded = false;
    if (const std::shared_ptr<SceneRead> read = take_scene_read(name); read != nullptr && (read->ok || platform::monotonic_ns() - read->ended_ns < kReadKeptNs)) {
        loaded = read->ok;
        issues = std::move(read->issues);
        why = read->why;
        if (loaded) d->doc = std::move(read->doc);
    } else {
        JAGE_PROFILE_ZONE("read-scene-on-the-frame", "editor");
        const auto from_disk = [&] {
            d->doc = std::make_unique<scene::Document>();
            issues.clear();
            why.clear();
            loaded = project_->load_document(name, *d->doc, issues, why);
        };
        if (!read_between_steps(from_disk, error)) return nullptr;
    }
    if (const auto it = scene_reads_.find(name); it != scene_reads_.end() && it->second->ended.load(std::memory_order_acquire)) scene_reads_.erase(it);  // the next open reads the file again
    if (!loaded) {
        error = "cannot load scene " + std::string(name);
        for (const scene::Issue& i : issues) error += "; " + i.text();
        if (issues.empty() && !why.empty()) error += ": " + why;
        return nullptr;
    }
    report_issues(name, issues);
    d->note_loaded();
    d->older = d->doc->older_forms();
    d->unread = d->doc->unread();
    check_material_migration();
    load_scene_into(*d);
    if (!d->doc->is_prefab() && project_view_is_2d(*this)) {
        d->camera = default_2d_camera(d->doc.get());
        if (first_open_) tool = "rect";
    }
    documents_.push_back(std::move(d));
    activate(name);
    touch("scene");
    return documents_.back().get();
}

OpenDocument* Session::create_scene(std::string_view name, bool prefab, std::string& error, bool camera_and_light) JAGE_LIFETIMEBOUND {
    if (project_ == nullptr) { error = "no project"; return nullptr; }
    if (!take_project_from_disk(error)) return nullptr;  // before the scene's file is written
    if (project_->document(name) != nullptr) { error = "document exists: " + std::string(name); return nullptr; }
    if (!project_->add_document(name, prefab ? "prefab" : "scene", false, false, &error)) return nullptr;
    std::string rel, dir;
    if (!project_->scene_relative(name, rel, error) || !project_->scene_path(name, "", dir, error)) {
        (void)project_->remove_document(name);
        error = "cannot create " + std::string(name) + ": " + error;
        return nullptr;
    }
    auto d = std::make_unique<OpenDocument>();
    d->name = std::string(name);
    d->doc = std::make_unique<scene::Document>();
    d->doc->set_name(name);
    d->doc->set_prefab(prefab);
    const bool is_2d = !prefab && project_view_is_2d(*this);
    if (!prefab && camera_and_light) {
        if (is_2d) populate_default_2d_scene(*d->doc);
        else populate_default_scene(*d->doc);
    }
    std::vector<scene::FileChange> changes;
    std::vector<scene::Issue> issues;
    if (!d->doc->changed_files(dir, {}, {}, changes, issues)) {
        (void)project_->remove_document(name);
        error = "cannot create " + std::string(name) + ": " + (issues.empty() ? std::string("cannot write scene files") : issues.back().text());
        return nullptr;
    }
    std::vector<GuardedWrite> writes;
    for (scene::FileChange& f : changes) {
        if (f.removed) continue;
        d->known[f.name] = scene::file_hash(f.text);
        writes.push_back(GuardedWrite{rel + "/" + f.name, std::move(f.text), std::nullopt, false});
    }
    std::shared_ptr<FileTransaction> tx;
    GuardedOptions opts;
    opts.passing = false;
    opts.allow_play = true;
    opts.new_folder = rel;
    opts.transaction = &tx;
    if (!write_guarded_files(*this, "Create " + std::string(name), std::move(writes), error, opts)) {
        (void)project_->remove_document(name);
        error = "cannot create " + std::string(name) + ": " + error;
        return nullptr;
    }
    if (!save_project(error)) {
        if (tx != nullptr) (void)tx->undo();
        (void)project_->remove_document(name);
        error = "cannot create " + std::string(name) + ": " + error;
        return nullptr;
    }
    load_scene_into(*d);
    if (is_2d) {
        d->camera = default_2d_camera(d->doc.get());
        tool = "rect";
    }
    documents_.push_back(std::move(d));
    activate(name);
    touch("scene");
    if (is_2d) touch("tool");
    return documents_.back().get();
}

std::shared_ptr<Session::SceneRead> Session::take_scene_read(std::string_view name) {
    const auto it = scene_reads_.find(name);
    if (it == scene_reads_.end()) return nullptr;
    // one that failed stays: its document is not asked for a second time beside the frame
    std::shared_ptr<SceneRead> read;
    if (it->second->ended.load(std::memory_order_acquire)) read = it->second;
    if (read == nullptr || read->ok || read->mixed) scene_reads_.erase(it);
    if (read != nullptr && in_window()) held_prefabs().take_new(read->prefabs);
    return read != nullptr && read->mixed ? nullptr : read;
}

void Session::keep_read(const std::string& name, std::unique_ptr<scene::Document> doc, std::vector<scene::Issue> issues) {
    if (project_ == nullptr || document(name) != nullptr) return;
    auto read = std::make_shared<SceneRead>();
    read->folder = project_folder();
    read->name = name;
    read->doc = std::move(doc);
    read->issues = std::move(issues);
    read->ok = true;
    read->ended_ns = platform::monotonic_ns();
    read->ended.store(true, std::memory_order_release);
    scene_reads_.insert_or_assign(name, std::move(read));
}

void Session::drop_unused_reads() {
    std::erase_if(scene_reads_, [now = platform::monotonic_ns()](const auto& r) { return r.second->ended.load(std::memory_order_acquire) && r.second->ok && now - r.second->ended_ns > kReadKeptNs; });
}

bool Session::read_scene_beside(const std::string& name) {
    if (project_ == nullptr || document(name) != nullptr || !jobs::started()) return true;
    if (const auto it = scene_reads_.find(name); it != scene_reads_.end()) {
        if (!it->second->ended.load(std::memory_order_acquire)) return false;
        if (!it->second->mixed) return true;
        scene_reads_.erase(it);
    }
    if (restoring() || !files_held_elsewhere().empty()) return false;
    auto r = std::make_shared<SceneRead>();
    r->folder = project_folder();
    r->name = name;
    scene_reads_.emplace(name, r);
    jobs::run(jobs::JobDesc{.name = "editor.scene-read", .subsystem = "editor", .fn = [r] { r->run(); }, .top_level = true, .background = true, .ahead = true});
    return false;
}

bool Session::reading_scenes() const {
    return std::any_of(scene_reads_.begin(), scene_reads_.end(), [](const auto& r) { return !r.second->ended.load(std::memory_order_acquire); });
}

OpenDocument* Session::load_scene(std::string_view name, bool create, std::string& error) JAGE_LIFETIMEBOUND {
    if (project_ == nullptr) { error = "no project"; return nullptr; }
    if (OpenDocument* existing = document(name)) return existing;
    if (!files_free(error)) return nullptr;
    settle_open_steps();
    auto d = std::make_unique<OpenDocument>();
    d->name = std::string(name);
    d->doc = std::make_unique<scene::Document>();
    std::string dir;
    if (!project_->scene_path(name, "", dir, error)) return nullptr;
    std::vector<scene::Issue> issues;
    std::string why;
    const std::shared_ptr<SceneRead> read = take_scene_read(name);
    std::optional<core::LoadWait> here;
    if (read == nullptr) here.emplace("a scene's document", name);
    if (read != nullptr && read->ok) {
        d->doc = std::move(read->doc);
        issues = std::move(read->issues);
    } else if (create && in_edited_world(name) && name != world_editing_->world && !platform::exists(dir)) {
        d->doc->set_kind(scene::DocumentKind::Chunk);
        d->doc->set_name(name);
        if (const std::size_t at = name.find('@'); at != std::string_view::npos) d->doc->set_layer(name.substr(at + 1));
        d->dirty = true;
    } else {
        bool loaded = false;
        const auto from_disk = [&] {
            d->doc = std::make_unique<scene::Document>();
            issues.clear();
            loaded = project_->load_document(name, *d->doc, issues, why);
        };
        if (!read_between_steps(from_disk, error)) return nullptr;
        if (!loaded) {
            error = "cannot load scene " + std::string(name);
            for (const scene::Issue& i : issues) error += "; " + i.text();
            return nullptr;
        }
    }
    report_issues(name, issues);
    d->note_loaded();
    d->older = d->doc->older_forms();
    d->unread = d->doc->unread();
    load_scene_into(*d);
    documents_.push_back(std::move(d));
    touch("scene");
    return documents_.back().get();
}

bool Session::save_work(std::string_view scope, std::string& error, bool overwrite) {
    if (!files_title_.empty()) { error = files_title_ + " still changes its files: save when it is done"; return false; }
    for (const auto& work : unsaved_work_) {
        bool replace = overwrite;
        const std::vector<std::string> outside = work->pending_outside(scope);
        if (!outside.empty() && !replace) {
            std::string names;
            for (std::size_t i = 0; i < outside.size() && i < 4; ++i) names += (i == 0 ? "" : ", ") + outside[i];
            if (outside.size() > 4) names += ", ... (" + std::to_string(outside.size()) + " files)";
            if (!ask_overwrite || asks_nobody()) {
                error = "cannot save the " + std::string(work->kind()) + ": another program changed " + names + " since the last stroke (overwrite=true keeps the foreign files and writes your strokes over them)";
                return false;
            }
            if (!ask_overwrite("Another program changed " + names + " since the last stroke. Keep the foreign files and write your strokes over them?")) {
                error = std::string(kUnsavedCancelled);
                return false;
            }
            replace = true;
        }
        std::string why;
        const bool ok = replace ? work->save_over_outside(scope, why) : work->save(scope, why);
        if (!ok) { error = "cannot save the " + std::string(work->kind()) + ": " + why; return false; }
    }
    return true;
}

bool Session::settle_work(std::string& error, std::string_view scope, bool retry_failed) {
    corridor_follow_finish(*this);
    bool ok = true;
    for (const auto& work : unsaved_work_) {
        std::string why;
        if (!work->settle(scope, why, retry_failed)) { if (error.empty()) error = why; ok = false; }
    }
    return ok;
}

void Session::add_unsaved_work(std::unique_ptr<UnsavedWork> work) {
    std::erase_if(unsaved_work_, [&](const auto& w) { return w->kind() == work->kind(); });
    unsaved_work_.push_back(std::move(work));
}

namespace {
bool save_journal(const scene::Project& project, std::string_view world, std::string& path, std::string& error) { return streaming::streaming_cache_path(project, world, "save.journal", path, error); }
// the world's lock, its folder made first
bool lock_world(const scene::Project& project, std::string_view world, platform::FileLock& lock, bool& busy, std::string& error) {
    std::string path;
    if (!streaming::world_lock_path(project, world, path, error)) return false;
    if (!platform::create_directories(std::string(platform::parent_path(path))) || !lock.acquire(path, &busy)) { error = "cannot lock world " + std::string(world); return false; }
    return true;
}
}  // namespace

bool Session::repair_world_save(std::string_view world, std::vector<std::string>& notes, std::string& error) {
    if (project_ == nullptr) { error = "no project"; return false; }
    settle_open_steps();  // a save cut short since this project opened, of an editor that was killed or of this one
    std::string journal;  // of an engine that wrote the documents of a save one after another
    if (!save_journal(*project_, world, journal, error)) return false;
    if (!platform::exists(journal)) return true;
    // a conversion or a save of the world in another process: it finishes its own journal
    platform::FileLock lock;
    bool busy = false;
    if (!lock_world(*project_, world, lock, busy, error)) { if (busy) error.clear(); return busy; }
    std::string text;
    if (!platform::read_text(journal, text)) return true;
    core::json::Value v;
    core::json::ParseError pe;
    const core::json::Value* moves = core::json::parse(text, v, pe) ? v.find("moves") : nullptr;
    const auto holds = [](const scene::Document& doc, std::uint64_t stable) {
        for (const scene::LocalId id : doc.all()) if (doc.find(id)->stable == stable) return id;
        return scene::LocalId{};
    };
    const auto inside = [&](const std::string& doc) { return doc == world || doc.rfind(std::string(world) + "/", 0) == 0; };
    // a missing document is empty; one that is there and does not load is unknown, and a save of it would remove every object it holds
    const auto read = [&](const std::string& name, scene::Document& doc, std::vector<scene::Issue>& issues, std::string& unread) {
        std::string dir, why;
        if (!project_->scene_path(name, "", dir, why)) { unread = why; return false; }
        if (platform::detail::entry_kind(dir) == platform::detail::EntryKind::Missing || project_->load_document(name, doc, issues, why)) return true;
        unread = "an interrupted save of " + std::string(world) + " waits for " + dir + ", which does not load: " + why;
        return false;
    };
    const auto save_repaired = [&](const std::string& doc_name, const scene::Document& doc, const std::string& dir, const scene::FileHashes& loaded_files,
                                   const scene::OlderForms& older, std::string& kept_id, std::string& why) -> bool {
        kept_id.clear();
        std::string doc_rel;
        if (!project_->scene_relative(doc_name, doc_rel, why)) return false;
        std::vector<scene::FileChange> changes;
        std::vector<scene::Issue> issues;
        if (!doc.changed_files(dir, loaded_files, older, changes, issues)) {
            why = issues.empty() ? std::string("cannot write document files") : issues.back().text();
            return false;
        }
        const auto root = resolved_root();
        std::erase_if(changes, [&](const scene::FileChange& f) { std::string full, leaves; return f.removed && (root == nullptr || !resolve_project_file(*root, doc_rel + "/" + f.name, full, leaves, true)); });
        std::vector<GuardedWrite> writes;
        for (scene::FileChange& f : changes) {
            const std::string rel_path = doc_rel + "/" + f.name;
            std::string current;
            std::optional<core::ContentHash> read_as;
            if (!read_guarded_file(*this, rel_path, current, read_as, why)) return false;
            if (f.before != 0) {
                if (!read_as || scene::file_hash(current) != f.before) { why = "another program changed " + rel_path + " during repair"; return false; }
            } else if (f.removed) {
                if (!read_as) continue;
            } else if (read_as) {
                why = "another program created " + rel_path + " during repair";
                return false;
            }
            writes.push_back(GuardedWrite{rel_path, f.removed ? std::string() : std::move(f.text), read_as, f.removed});
        }
        if (writes.empty()) return true;
        GuardedOptions opts;
        opts.passing = false;
        opts.replaces = true;
        opts.allow_play = true;
        opts.kept_id = &kept_id;
        return write_guarded_files(*this, "Repair interrupted save of " + doc_name, std::move(writes), why, opts);
    };
    struct Move { std::uint64_t stable = 0; std::string id, from, to; const core::json::Value* payload = nullptr; };
    std::vector<Move> valid;
    if (moves != nullptr && moves->type() == core::json::Type::Array)
        for (const core::json::Value& m : moves->as_array()) {
            const core::json::Value *id = m.find("stable"), *from = m.find("from"), *to = m.find("to");
            std::uint64_t stable = 0;
            if (id == nullptr || from == nullptr || to == nullptr || !scene::parse_stable_ref(id->as_string(), stable) || !inside(from->as_string()) || !inside(to->as_string())) continue;
            valid.push_back({stable, id->as_string(), from->as_string(), to->as_string(), m.find("payload")});
        }
    // every document is read before the first one changes
    {
        std::set<std::string> names;
        for (const Move& m : valid) names.insert({m.from, m.to});
        std::vector<scene::Issue> issues;
        std::string unread;
        for (const std::string& name : names) { scene::Document doc; (void)read(name, doc, issues, unread); }
        // the engine that wrote it finishes this journal: no document is touched and the journal stays
        if (const auto newer = std::find_if(issues.begin(), issues.end(), [](const scene::Issue& i) { return i.newer; }); newer != issues.end()) {
            notes.push_back("an interrupted save of " + std::string(world) + " stays as it is: " + newer->text());
            return true;
        }
        if (!unread.empty()) { error = unread; return false; }
    }
    for (const Move& m : valid) {
        scene::Document there, here;
        std::vector<scene::Issue> ignored;
        std::string from_dir, to_dir, why;
        if (!read(m.to, there, ignored, error) || !read(m.from, here, ignored, error)) return false;
        if (!project_->scene_path(m.from, "", from_dir, why) || !project_->scene_path(m.to, "", to_dir, why)) { error = why; return false; }
        const scene::FileHashes from_files = here.files(), to_files = there.files();
        const scene::OlderForms from_older = here.older_forms(), to_older = there.older_forms();
        const scene::LocalId arrived = holds(there, m.stable), left = holds(here, m.stable);
        if (arrived.valid() && left.valid()) {
            (void)here.destroy(left);
            std::string kept_id;
            if (!save_repaired(m.from, here, from_dir, from_files, from_older, kept_id, why)) { error = "cannot save " + m.from + ": " + why; return false; }
            notes.push_back(m.id + " was saved in " + m.to + " and still in " + m.from + " by an interrupted save: removed there" + (kept_id.empty() ? std::string() : " (kept in " + kept_id + ")"));
        } else if (!arrived.valid() && !left.valid() && m.payload != nullptr && m.payload->type() == core::json::Type::Object) {
            // written in neither: the journal's copy goes where it was moved
            core::json::Value subtree = *m.payload;
            const std::map<scene::LocalId, scene::LocalId> fresh = fresh_subtree_ids(there, subtree);
            if (!fresh.empty()) rewrite_subtree_ids(subtree, fresh);
            scene::Command create;
            create.type = scene::CommandType::CreateEntity;
            create.payload = std::move(subtree);
            create.index = 0xFFFFFFFFu;
            std::string kept_id;
            if (!scene::apply(there, create).ok || !save_repaired(m.to, there, to_dir, to_files, to_older, kept_id, why)) { error = "cannot restore " + m.id + " into " + m.to + (why.empty() ? std::string() : ": " + why); return false; }
            notes.push_back(m.id + " was in neither " + m.from + " nor " + m.to + " after an interrupted save: restored in " + m.to + (kept_id.empty() ? std::string() : " (kept in " + kept_id + ")"));
        }
    }
    if (!platform::remove_file(journal)) { error = "cannot remove " + journal; return false; }
    return true;
}


void Session::close_scene(std::string_view name) {
    finish_files_step();
    if (saving(name)) finish_save();
    if (in_edited_world(name)) { log(core::Severity::Warning, "editor", std::string(name) + " belongs to the open streamed world: world.close closes it"); return; }
    const OpenDocument* closing = document(name);
    const bool was_prefab = closing != nullptr && closing->doc->is_prefab(), was_dirty_prefab = was_prefab && (closing->dirty || closing->given_up);
    std::string prefab_path;
    if (was_prefab && project_ != nullptr) {
        if (const scene::DocumentEntry* entry = project_->document(name)) prefab_path = entry->path;
    }
    const bool was_active = active_ == name;
    for (const auto& held : seats_away_) if (const auto at = held.lock(); at != nullptr && *at == name) at->clear();
    std::erase_if(deferred_rehomes_, [&](const auto& kv) { return kv.second.document == name; });
    std::erase_if(redo_rehomes_, [&](const auto& kv) { return kv.second.document == name; });
    if (was_active) activate({});
    const bool held = in_window() && !prefab_path.empty();  // its instances show it as it was open until its files are read
    std::unique_ptr<scene::Document> left = held ? std::move(document(name)->doc) : nullptr;
    documents_.erase(std::remove_if(documents_.begin(), documents_.end(), [&](const auto& d) { return d->name == name; }), documents_.end());
    if (was_active && !documents_.empty()) activate(documents_.back()->name);
    if (held) hold_prefab(prefab_path, std::move(left));
    if (was_dirty_prefab && held) { held_->edited.insert(prefab_path); check_prefab_files(); }
    else if (was_dirty_prefab) touch_prefabs(prefab_path);
    touch("scene");
}

void Session::rename_document(std::string_view from, std::string_view to) {
    const std::string was(from), now(to);
    const auto follow = [&](std::string& name) { if (name == was) name = now; };
    scene_reads_.clear();  // what was read ahead is from before the files changed
    for (NextSave& n : next_saves_) for (std::vector<std::string>* names : {&n.request.scenes, &n.request.without}) for (std::string& name : *names) follow(name);
    for (SelectionMark& m : prefab_returns_) follow(m.document);
    follow(play_return_.document);
    follow(window_.at.document);
    if (seat_ != nullptr) if (const auto held = seat_->cameras.extract(was); !held.empty()) seat_->cameras.insert_or_assign(now, held.mapped());
    for (const auto& held : seats_away_) if (const auto at = held.lock(); at != nullptr) follow(*at);
    for (const auto& other : documents_) if (other->moved_with.erase(was) != 0) other->moved_with.insert(now);
    if (inspector_lock_ != nullptr && inspector_lock_->document == was) {
        auto subject = std::make_shared<InspectorSubject>(*inspector_lock_);
        subject->document = now;
        inspector_lock_ = std::move(subject);
    }
    if (SceneTools* tools = find_scene_tools(*this)) tools->document_renamed(was, now);
    note_document_renamed(*this, was, now);
    if (ObjectBrush* brush = find_object_brush(*this)) brush->document_renamed(was, now);
    OpenDocument* d = document(was);
    if (d == nullptr) return;
    d->name = now;
    d->doc->set_name(now);
    follow(active_);
    if (std::string journal, error; d->undo != nullptr && !d->undo->journal().empty() && journal_file(now, journal, error)) d->undo->move_journal(journal);
    if (d->dirty) mark_unsaved(*d);  // the recovery copy so far goes by the old name
    touch("scene");
}

scene::PrefabLoader Session::prefab_loader(scene::PrefabCache& cache) const {
    return [this, &cache](std::string_view path) -> const scene::Document* {
        if (project_ == nullptr) return nullptr;
        if (const scene::DocumentEntry* entry = project_->document_by_path(path); entry != nullptr && entry->kind == "prefab") {
            for (const auto& d : documents_) if (d->name == entry->name) return d->doc.get();
        }
        return cache.get(*project_, path);
    };
}

OpenDocument* Session::active() noexcept JAGE_LIFETIMEBOUND { return document(active_); }
const OpenDocument* Session::active() const noexcept JAGE_LIFETIMEBOUND { return document(active_); }
OpenDocument* Session::document(std::string_view name) noexcept JAGE_LIFETIMEBOUND { for (auto& d : documents_) if (d->name == name) return d.get(); return nullptr; }
const OpenDocument* Session::document(std::string_view name) const noexcept JAGE_LIFETIMEBOUND { for (const auto& d : documents_) if (d->name == name) return d.get(); return nullptr; }
void Session::set_active(std::string_view name) { if (document(name) != nullptr && active_ != name) { activate(name); touch("scene"); } }
void Session::activate(std::string_view name) {
    const bool shared = world_editing_ != nullptr && in_edited_world(active_) && in_edited_world(name);
    if (OpenDocument* old = active()) (seat_ != nullptr ? seat_->cameras[old->name] : old->camera) = camera;
    active_ = std::string(name);
    selected_terrain_ = 0;
    if (OpenDocument* now = active(); now != nullptr && !shared) {
        const auto own = seat_ != nullptr ? seat_->cameras.find(now->name) : std::map<std::string, Camera>::iterator{};
        camera = seat_ != nullptr && own != seat_->cameras.end() ? own->second : now->camera;
    }
    selection_.clear();
    primary_ = {};
    ++camera_revision_;
}

void Session::select(std::vector<scene::LocalId> ids, scene::LocalId primary) {
    OpenDocument* d = active();
    std::vector<scene::LocalId> kept;
    for (const scene::LocalId id : ids) if (d != nullptr && d->doc->find(id) != nullptr) kept.push_back(id);
    const bool asset = !kept.empty() && (!inspected_material.empty() || !inspected_materials.empty() || !inspected_volume.empty() || !inspected_texture.empty() || graph_choice.shown || !inspected_content.empty());
    if (!kept.empty()) { inspected_material.clear(); inspected_materials.clear(); inspected_volume.clear(); inspected_texture.clear(); graph_choice.shown = false; inspected_content.clear(); }  // an entity selected takes the Inspector from an asset
    if (play_doc_) for (const auto id : kept) refresh_play_transform(id);
    const scene::LocalId next = std::find(kept.begin(), kept.end(), primary) != kept.end() ? primary : (kept.empty() ? scene::LocalId{} : kept.back());
    if (selected_terrain_ == 0 && !asset && !play_doc_ && kept == selection_ && next == primary_) return;  // the same selection: no panel is built again; Play moved it, so there it is
    selected_terrain_ = 0;
    selection_ = std::move(kept);
    primary_ = next;
    touch("selection");
}
void Session::clear_selection() {
    if (selection_.empty() && !primary_.valid() && selected_terrain_ == 0) return;
    selected_terrain_ = 0;
    selection_.clear();
    primary_ = {};
    touch("selection");
}

bool Session::terrain_selected() const noexcept {
    const OpenDocument* d = active();
    return selected_terrain_ != 0 && d && d->opened == selected_terrain_ && d->doc->terrain().set && selection_.empty();
}

void Session::select_terrain() {
    const OpenDocument* d = active();
    if (!d || !d->doc->terrain().set) return;
    inspected_material.clear();
    inspected_materials.clear();
    inspected_volume.clear();
    inspected_texture.clear();
    graph_choice.shown = false;
    selection_.clear();
    primary_ = {};
    selected_terrain_ = d->opened;
    touch("selection");
}

void Session::survey_imported(OpenDocument& world, bool unlit) {
    drop_scene_read(world.name);
    ++world.revision;
    const bool streamed = world_editing_ && world_editing_->world == world.name;
    if (streamed || opens_world(world.name)) stop_world_check();
    if (streamed) scene_view(*this).reload_terrain();
    if (active() != &world && !(streamed && active() && in_edited_chunk(active()->name))) return;
    set_active(world.name);
    if (unlit && frame_loop) view_neutral = true;
    select_terrain();
    camera.yaw = 0.28f;
    camera.pitch = -0.75f;
    camera.orthographic = false;
    const CommandResult focus = run("view.focus");
    if (!focus.ok) log(core::Severity::Warning, "editor", focus.error);
    world.camera = camera;
    if (!streamed && frame_loop && !world_editing_) open_world_here(world.name);
}

// A selection change on the undo stack: an empty scene command carries it, so it orders with the edits and leaves the scene clean.
class SelectionStep final : public scene::UndoEffect {
public:
    SelectionStep(Session& s, SelectionMark before, SelectionMark after) : s_(s), before_(std::move(before)), after_(std::move(after)), before_opened_(opened(before_)), after_opened_(opened(after_)) {}
    bool undo(std::string&) override { restore(before_, before_opened_); return true; }
    bool redo(std::string&) override { restore(after_, after_opened_); return true; }
    bool writes_outside() const noexcept override { return false; }
    std::size_t bytes() const noexcept override { return before_.document.size() + after_.document.size() + (before_.ids.capacity() + after_.ids.capacity()) * sizeof(scene::LocalId); }
private:
    std::uint64_t opened(const SelectionMark& m) const { const OpenDocument* d = s_.document(m.document); return d != nullptr ? d->opened : 0; }
    void restore(SelectionMark& m, std::uint64_t opened) {
        for (const auto& d : s_.documents()) if (d->opened == opened) m.document = d->name;  // it may have another name since
        if (m.document != s_.active_ && s_.document(m.document) != nullptr) s_.activate(m.document);
        // its document closed since: its ids name nothing in the active one
        if (m.document != s_.active_) { s_.select({}, {}); return; }
        s_.select(m.ids, m.primary);
    }
    Session& s_;
    SelectionMark before_, after_;
    std::uint64_t before_opened_, after_opened_;
};

// A create's selection: undo gives back the selection it replaced, redo selects what it made again.
class CreateSelection final : public scene::UndoEffect {
public:
    CreateSelection(Session& s, std::vector<scene::LocalId> before, scene::LocalId before_primary) : s_(s), before_(std::move(before)), before_primary_(before_primary) {}
    bool undo(std::string&) override { s_.select(before_, before_primary_); return true; }
    bool redo(std::string&) override { s_.select(created, created.empty() ? scene::LocalId{} : created[0]); return true; }
    bool writes_outside() const noexcept override { return false; }
    std::size_t bytes() const noexcept override { return (before_.capacity() + created.capacity()) * sizeof(scene::LocalId); }
    std::vector<scene::LocalId> created;
private:
    Session& s_;
    std::vector<scene::LocalId> before_;
    scene::LocalId before_primary_;
};

scene::Result Session::apply_selecting(const scene::Command& command, std::vector<LandedEntity>* made) {
    const SelectionMark before = selection_mark();
    auto effect = std::make_shared<CreateSelection>(*this, selection_, primary_);
    scene::Result r = apply(command, false, playing() ? nullptr : effect);
    if (!r.ok) return r;
    // a batch of creates selects every entity it made, in its order
    if (command.type == scene::CommandType::Batch) { for (const scene::Command& c : r.resolved.batch) if (c.type == scene::CommandType::CreateEntity) effect->created.push_back(c.target); }
    else if (r.created.valid()) effect->created.push_back(r.resolved.target.valid() ? r.resolved.target : r.created);
    const std::map<scene::LocalId, LandedEntity> none;
    const auto& landed = world_editing_ != nullptr ? world_editing_->landed : none;
    std::vector<LandedEntity> at;
    for (const scene::LocalId id : effect->created) { const auto it = landed.find(id); at.push_back(it != landed.end() ? it->second : LandedEntity{before.document, id}); }
    std::vector<scene::LocalId> chosen;
    for (const LandedEntity& e : at) if (e.document == at.front().document) chosen.push_back(e.id);
    if (!at.empty()) {
        r.created = at.front().id;
        set_active(at.front().document);
    }
    select(chosen, chosen.empty() ? scene::LocalId{} : chosen.front());
    // the redo of the document they came from runs before they are here again: this one selects them then
    if (OpenDocument* d = active(); !at.empty() && d != nullptr && d->name != before.document && !world_editing_->undo.empty()) {
        (void)d->undo->apply(scene::cmd_batch({}), false, std::make_shared<SelectionStep>(*this, before, selection_mark()));
        world_editing_->undo.back().push_back(d->name);
    }
    if (made != nullptr) *made = std::move(at);
    return r;
}

LandedEntity Session::landed(scene::LocalId id) const {
    if (world_editing_ == nullptr) return LandedEntity{active_, id};
    const auto it = world_editing_->landed.find(id);
    return it != world_editing_->landed.end() ? it->second : LandedEntity{world_editing_->landed_from.empty() ? active_ : world_editing_->landed_from, id};
}

core::json::Value Session::entity_as_made(const scene::Document& home, scene::LocalId id) {
    core::json::Value entity = home.entity_json(id);
    std::map<scene::LocalId, scene::LocalId> first;
    if (world_editing_ != nullptr) for (const auto& [was, at] : world_editing_->landed) if (const OpenDocument* d = document(at.document); d != nullptr && d->doc.get() == &home) first.emplace(at.id, was);
    if (!first.empty()) rewrite_subtree_ids(entity, first);
    return entity;
}

std::vector<scene::LocalId> Session::select_created(const std::vector<scene::LocalId>& ids) {
    std::vector<LandedEntity> at;
    for (const scene::LocalId id : ids) at.push_back(landed(id));
    std::vector<scene::LocalId> there, chosen;
    for (const LandedEntity& e : at) { there.push_back(e.id); if (e.document == at.front().document) chosen.push_back(e.id); }
    if (at.empty()) return there;
    set_active(at.front().document);
    select(chosen, chosen.front());
    return there;
}

scene::LocalId Session::select_created(scene::LocalId id) { return select_created(std::vector<scene::LocalId>{id}).front(); }

SelectionMark Session::selection_mark() const { return SelectionMark{active_, selection_, primary_}; }

void Session::select_undoable(std::vector<scene::LocalId> ids, scene::LocalId primary, const SelectionMark* before) {
    finish_open_edit();
    flush_world_rehome(false);
    const SelectionMark was = before != nullptr ? *before : inspector_scope_ != nullptr ? inspector_scope_->window() : selection_mark();
    select(std::move(ids), primary);
    OpenDocument* d = active();
    if (d == nullptr || playing() || files_turning_ || (was.document == active_ && was.ids == selection_ && was.primary == primary_)) return;
    const std::size_t steps = d->undo->steps_made();
    (void)d->undo->apply(scene::cmd_batch({}), false, std::make_shared<SelectionStep>(*this, was, selection_mark()));
    note_world_edit(*d, steps, false, scene::cmd_batch({}), {});
}

std::string Session::add_view_step(std::shared_ptr<scene::UndoEffect> effect) {
    if (files_turning_) return files_refusal(": go on when it is done");
    finish_open_edit();
    flush_world_rehome(false);
    OpenDocument* d = active();
    if (d == nullptr) return "no active scene";
    if (playing() && !effect->writes_outside()) {  // the scene's own steps rest until Stop
        note_play_step(scene::cmd_batch({}), scene::cmd_batch({}), false);
        play_undo_.back().view.push_back(std::move(effect));
        return {};
    }
    const std::size_t steps = d->undo->steps_made();
    (void)d->undo->apply(scene::cmd_batch({}), false, std::move(effect));
    note_world_edit(*d, steps, false, scene::cmd_batch({}), {});
    return {};
}

std::string Session::add_outside_step(std::shared_ptr<scene::UndoEffect> effect) {
    if (active() != nullptr) return add_view_step(std::move(effect));
    if (std::string refused = outside_step_refusal(); !refused.empty()) return refused;
    (void)project_stack().apply(scene::cmd_batch({}), false, std::move(effect));
    return {};
}

std::shared_ptr<scene::UndoEffect> Session::newest_step_effect() {
    if (playing()) return !play_redo_.empty() || play_undo_.empty() || play_undo_.back().view.empty() ? nullptr : play_undo_.back().view.back();
    const OpenDocument* d = active();
    if (d == nullptr) return nullptr;
    if (!in_edited_world(d->name)) return d->undo->redo_count() != 0 ? nullptr : d->undo->newest_effect();
    const WorldEditing& w = *world_editing_;
    if (!w.redo.empty() || w.undo.empty() || w.undo.back().size() != 1) return nullptr;
    d = document(w.undo.back().front());
    return d != nullptr ? d->undo->newest_effect() : nullptr;
}

std::string Session::own_step_title(bool redo) {
    if (playing()) {
        const std::vector<PlayStep>& steps = redo ? play_redo_ : play_undo_;
        const auto own = std::find_if(steps.rbegin(), steps.rend(), [&](const PlayStep& p) { return p.side == side_; });
        return own != steps.rend() && own->view.size() == 1 ? std::string(own->view.front()->title()) : std::string();
    }
    OpenDocument* d = active();
    if (d == nullptr || project_stack(redo) != nullptr) return {};
    if (!in_edited_world(d->name)) {
        const std::size_t n = redo ? d->undo->redo_count() : d->undo->undo_count();
        for (std::size_t k = 0; k < n; ++k) if (d->undo->step_side(redo, k) == side_) return std::string(d->undo->step_title(redo, k));
        return {};
    }
    const std::vector<std::vector<std::string>>& steps = redo ? world_editing_->redo : world_editing_->undo;
    std::map<const OpenDocument*, std::size_t> passed;
    for (std::size_t k = steps.size(); k-- > 0;) {
        const OpenDocument* first = nullptr;
        std::size_t at = 0;
        for (const std::string& name : steps[k]) if (const OpenDocument* x = document(name)) { const std::size_t place = passed[x]++; if (first == nullptr) { first = x; at = place; } }
        if (first != nullptr && first->undo->step_side(redo, at) == side_) return std::string(first->undo->step_title(redo, at));
    }
    return {};
}

std::size_t Session::undo_mark() {
    if (playing()) return play_undo_.size();
    const OpenDocument* d = active();
    return d == nullptr ? project_steps_dropped() + project_steps(false) : in_edited_world(d->name) ? world_editing_->dropped + world_editing_->undo.size() : d->undo->dropped() + d->undo->undo_count();
}

void Session::drop_old_steps() {
    if (files_turning_) return;
    WorldEditing* const world = world_editing_.get();
    // a world's documents have one history: its oldest step goes in every document it changed
    const auto drop_world_front = [&] {
        for (const std::string& name : world->undo.front()) if (OpenDocument* d = document(name)) d->undo->drop_oldest();
        world->undo.erase(world->undo.begin());
        if (!world->undo_ids.empty()) world->undo_ids.erase(world->undo_ids.begin());
        ++world->dropped;
    };
    while (world != nullptr && world->undo.size() > scene::UndoStack::kMostSteps) drop_world_front();
    for (const std::unique_ptr<OpenDocument>& d : documents_) while (!in_edited_world(d->name) && d->undo->undo_count() > scene::UndoStack::kMostSteps) d->undo->drop_oldest();
    const auto held = [&] { std::size_t bytes = 0; for (const std::unique_ptr<OpenDocument>& d : documents_) bytes += d->undo->undo_bytes(); return bytes; };
    std::size_t gone = 0;
    while (held() > undo_megabytes << 20) {
        // the oldest step of the histories that have more than the steps that stay
        OpenDocument* from = nullptr;
        std::uint64_t oldest = ~std::uint64_t{0};
        const auto look = [&](OpenDocument& d) {
            const std::size_t n = d.undo->undo_count();
            if (n != 0 && d.undo->step_id(false, n - 1) < oldest) { oldest = d.undo->step_id(false, n - 1); from = &d; }
        };
        if (world != nullptr && world->undo.size() > kUndoStepsKept) {
            for (const std::string& name : world->undo.front()) if (OpenDocument* d = document(name)) { look(*d); break; }
            if (from == nullptr) { drop_world_front(); continue; }  // its documents closed and took their steps along
        }
        for (const std::unique_ptr<OpenDocument>& d : documents_) if (!in_edited_world(d->name) && d->undo->undo_count() > kUndoStepsKept) look(*d);
        if (from == nullptr) break;
        if (in_edited_world(from->name)) drop_world_front(); else from->undo->drop_oldest();
        ++gone;
    }
    if (gone == 0) return;
    log(core::Severity::Info, "editor", "Undo: the " + (gone == 1 ? std::string("oldest step is") : std::to_string(gone) + " oldest steps are") + " gone, the steps held more than " + std::to_string(undo_megabytes) + " MB (Settings, Undo memory)");
}

Session::EditMark Session::edit_mark() {
    EditMark mark;
    mark.document = active_;
    mark.side = side_;
    mark.playing = playing();
    mark.play = play_turn_;
    mark.play_step = play_step_ids_;
    for (const std::unique_ptr<OpenDocument>& d : documents_) mark.places.push_back({d->name, scene::UndoStack::last_step_id(), d->undo->dropped() + d->undo->undo_count(), d->saves, !d->dirty});
    return mark;
}

// A step its side made since the press. A change of files that ended meanwhile (a move in the Project window) is no part of a drag, the ground of the drag's own edit is.
bool Session::made_since(const EditMark& mark, const OpenDocument& d, std::size_t from_top) const {
    if (d.undo->step_side(false, from_top) != mark.side) return false;
    const auto place = std::find_if(mark.places.begin(), mark.places.end(), [&](const EditMark::Place& p) { return p.document == d.name; });
    if (d.undo->step_id(false, from_top) <= (place != mark.places.end() ? place->step : 0)) return false;
    scene::StepTouch touch;
    d.undo->step_touch(false, from_top, touch);
    return !touch.apart;
}

std::size_t Session::steps_since(const EditMark& mark) {
    if (active_ != mark.document || side_ != mark.side || playing() != mark.playing || (mark.playing && play_turn_ != mark.play)) return 0;
    if (mark.playing) {
        std::size_t n = 0;
        for (const PlayStep& p : play_undo_) n += p.id > mark.play_step && p.side == side_ ? 1u : 0u;
        return n;
    }
    const OpenDocument* d = active();
    if (d == nullptr) return 0;
    std::size_t n = 0;
    if (!in_edited_world(d->name)) {
        for (std::size_t k = 0; k < d->undo->undo_count(); ++k) n += made_since(mark, *d, k) ? 1u : 0u;
        return n;
    }
    std::map<const OpenDocument*, std::size_t> passed;
    for (std::size_t k = world_editing_->undo.size(); k-- > 0;) {
        bool own = false;
        for (const std::string& name : world_editing_->undo[k]) if (const OpenDocument* x = document(name)) own = made_since(mark, *x, passed[x]++) || own;
        n += own ? 1u : 0u;
    }
    return n;
}

std::size_t Session::steps_after(std::uint64_t step, bool any) {
    const OpenDocument* d = active();
    if (d == nullptr || playing()) return 0;
    const auto newer = [&](const OpenDocument& o, std::size_t from_top) { return o.undo->step_id(false, from_top) > step && (any || o.undo->step_side(false, from_top) == side_); };
    std::size_t n = 0;
    if (!in_edited_world(d->name)) {
        for (std::size_t k = 0; k < d->undo->undo_count(); ++k) n += newer(*d, k) ? 1u : 0u;
        return n;
    }
    std::map<const OpenDocument*, std::size_t> passed;
    for (std::size_t k = world_editing_->undo.size(); k-- > 0;) {
        bool one = false;
        for (const std::string& name : world_editing_->undo[k]) if (const OpenDocument* x = document(name)) one = newer(*x, passed[x]++) || one;
        n += one ? 1u : 0u;
    }
    return n;
}

void Session::take_back(const EditMark& mark) {
    const std::size_t steps = steps_since(mark);
    if (steps == 0) return;
    for (std::size_t i = 0; i < steps; ++i) {
        std::string refusal;
        const bool raised = playing() ? raise_play_step(false, refusal) : raise_own_step(false, refusal, &mark);
        scene::Result r;
        taking_back_ = true;
        if (raised) r = undo(); else r.reason = refusal;
        taking_back_ = false;
        if (r.running) { r.ok = false; r.reason = "its files go back first"; }
        if (!r.ok) {
            log(core::Severity::Warning, "editor", "the drag could not be taken back: " + r.reason);
            note_in_view("The drag was not taken back: " + r.reason.substr(0, r.reason.find('\n')));
            return;
        }
        // what was just taken back is not there to redo; another side's stays
        if (playing()) { play_redo_.pop_back(); continue; }
        if (!in_edited_world(active_)) { active()->undo->drop_newest_redo(); continue; }
        WorldEditing& w = *world_editing_;
        for (const std::string& name : w.redo.back()) if (OpenDocument* d = document(name)) d->undo->drop_newest_redo();
        w.redo.pop_back();
        if (!w.redo_ids.empty()) { redo_rehomes_.erase(w.redo_ids.back()); w.redo_ids.pop_back(); }
    }
    if (playing()) return;
    clean_again(mark, active_);
    touch("edit");
}

void Session::clean_again(const EditMark& mark, std::string_view of) {
    for (const EditMark::Place& p : mark.places) {
        OpenDocument* d = document(p.document);
        // the file of one that is being saved will hold what was just taken back
        if (!p.saved || d == nullptr || d->saves != p.saves || saving(d->name) || d->undo->dropped() + d->undo->undo_count() != p.steps) continue;
        bool same = d->name == of || in_edited_world(d->name);
        for (std::size_t k = 0; same && k < d->undo->undo_count(); ++k) same = d->undo->step_changed(false, k) <= p.step;
        if (same) d->dirty = false;
    }
}

scene::StepTouch Session::PlayStep::touch() const {
    scene::StepTouch out;
    out.add(forward);
    for (const auto& effect : view) effect->touches(out);
    return out;
}

// The side's newest change of this Play becomes the newest of all, past others' that touch nothing it touches.
bool Session::raise_play_step(bool redo, std::string& refusal) {
    std::vector<PlayStep>& steps = redo ? play_redo_ : play_undo_;
    std::size_t at = steps.size();
    while (at > 0 && steps[at - 1].side != side_) --at;
    if (at == 0) { refusal = "no change of this Play is yours"; return false; }
    const scene::StepTouch own = steps[at - 1].touch();
    for (std::size_t i = at; i < steps.size(); ++i) {
        const scene::StepTouch later = steps[i].touch();
        std::string shared;
        const bool view = std::any_of(own.view.begin(), own.view.end(), [&](std::uint64_t mark) { return std::find(later.view.begin(), later.view.end(), mark) != later.view.end(); });
        if (view || !own.independent_of(later, shared)) { refusal = (steps[i].side.empty() ? "the window" : steps[i].side) + " changed the same object since"; return false; }
    }
    std::rotate(steps.begin() + static_cast<std::ptrdiff_t>(at) - 1, steps.begin() + static_cast<std::ptrdiff_t>(at), steps.end());
    return true;
}

scene::Result Session::apply_beside(std::string_view name, const scene::Command& command, std::shared_ptr<scene::UndoEffect> effect) {
    finish_open_edit();
    scene::Result r;
    OpenDocument* d = document(name);
    if (d == nullptr) { r.reason = "the scene " + std::string(name) + " is not open: open it first"; return r; }
    r = d->undo->apply_beside(command, std::move(effect));
    if (r.ok) changed_beside(*d);
    return r;
}

void Session::in_scene(std::string_view name, const std::function<void()>& work) {
    const SelectionMark shown = selection_mark();
    active_ = std::string(name);
    work();
    if (active_ != name || shown.document == name || document(shown.document) == nullptr) return;
    active_ = shown.document;
    select(shown.ids, shown.primary);
}

scene::Result Session::apply_in(std::string_view name, const scene::Command& command, std::shared_ptr<scene::UndoEffect> effect) {
    scene::Result r;
    if (document(name) == nullptr) { r.reason = "the scene " + std::string(name) + " is not open: open it first"; return r; }
    const std::string shown = std::exchange(active_, std::string(name));
    r = apply(command, false, std::move(effect));
    if (active_ == name && document(shown) != nullptr) active_ = shown;
    return r;
}

scene::Result Session::turn_beside(std::string_view name, std::uint64_t step, bool redo, bool& found) {
    finish_open_edit();
    scene::Result r;
    found = false;
    OpenDocument* d = document(name);
    if (d == nullptr) { r.reason = "the scene " + std::string(name) + " is not open: open it first"; return r; }
    const std::size_t count = redo ? d->undo->redo_count() : d->undo->undo_count();
    std::size_t at = 0;
    while (at < count && d->undo->step_id(redo, at) != step) ++at;
    if (at == count) return r;
    found = true;
    scene::StepTouch own;
    d->undo->step_touch(redo, at, own);
    for (std::size_t k = 0; k < at; ++k) {
        scene::StepTouch later;
        d->undo->step_touch(redo, k, later);
        std::string shared;
        if (own.independent_of(later, shared)) continue;
        const scene::Entity* e = d->doc->find(scene::LocalId::parse(shared));
        r.reason = (e != nullptr ? e->name : shared) + " was changed in " + d->name + " after it moved: take that back there first";
        return r;
    }
    d->undo->raise(redo, {at});
    r = redo ? d->undo->redo() : d->undo->undo();
    if (r.ok) changed_beside(*d);
    return r;
}

void Session::changed_beside(OpenDocument& d) {
    mark_unsaved(d);
    ++d.revision;
    ++edits_;
    touch("edit");
}

void Session::note_moved_between(std::string_view a, std::string_view b) {
    if (OpenDocument* d = document(a); d != nullptr) d->moved_with.emplace(b);
    if (OpenDocument* d = document(b); d != nullptr) d->moved_with.emplace(a);
}

void Session::join_undo(std::size_t mark) {
    if (playing()) {
        while (play_undo_.size() >= mark + 2) {
            PlayStep last = std::move(play_undo_.back());
            play_undo_.pop_back();
            PlayStep& first = play_undo_.back();
            first.forward = scene::cmd_batch({first.forward, last.forward});
            first.back = scene::cmd_batch({last.back, first.back});
            first.view.insert(first.view.end(), std::make_move_iterator(last.view.begin()), std::make_move_iterator(last.view.end()));
            first.values.merge(last.values);
        }
        return;
    }
    // another side's drag over a border goes on, and its step is no part of this one
    corridor_follow_finish(*this);
    flush_world_rehome(false);
    const OpenDocument* d = active();
    if (d == nullptr && undo_mark() >= mark + 2) {  // the project's own steps
        const std::size_t count = std::min(undo_mark() - mark, project_steps(false));
        join_files(project_stack(), count);
        project_stack().join(count);
    }
    if (d == nullptr || undo_mark() < mark + 2) return;
    if (!in_edited_world(d->name)) {
        const std::size_t count = std::min(undo_mark() - mark, d->undo->undo_count());
        join_files(*d->undo, count);
        d->undo->join(count);
        return;
    }
    mark = mark > world_editing_->dropped ? mark - world_editing_->dropped : 0;  // its index
    std::vector<std::vector<std::string>>& steps = world_editing_->undo;
    if (steps.size() < mark + 2) return;
    // each scene's parts of these steps are the newest of its own history
    std::map<std::string_view, std::size_t> parts;
    for (std::size_t i = mark; i < steps.size(); ++i) for (const std::string& name : steps[i]) ++parts[name];
    for (const auto& [name, count] : parts) if (const OpenDocument* part = document(name); part != nullptr && count <= part->undo->undo_count()) join_files(*part->undo, count);
    for (std::size_t i = mark + 1; i < steps.size(); ++i) steps[mark].insert(steps[mark].end(), steps[i].begin(), steps[i].end());
    steps.resize(mark + 1);
    world_editing_->undo_ids.resize(mark + 1);
}

void Session::join_own(const EditMark& since) {
    if (playing() != since.playing || (playing() && play_turn_ != since.play)) return;
    if (playing()) {
        std::size_t first = play_undo_.size();
        while (first > 0 && play_undo_[first - 1].id > since.play_step && play_undo_[first - 1].side == since.side) --first;
        join_undo(first);
        return;
    }
    corridor_follow_finish(*this);
    flush_world_rehome(false);
    if (active() == nullptr || since.places.empty()) return;
    struct Place { OpenDocument* d; std::size_t from_top; };
    struct Later { const OpenDocument* d; scene::StepTouch touch; };
    const bool world = in_edited_world(active_);
    const std::size_t count = world ? world_editing_->undo.size() : active()->undo->undo_count();
    const auto newer = [&](const Place& p) {
        const auto at = std::find_if(since.places.begin(), since.places.end(), [&](const EditMark::Place& x) { return x.document == p.d->name; });
        return p.d->undo->step_id(false, p.from_top) > (at != since.places.end() ? at->step : 0);
    };
    const auto mine = [&](const Place& p) { return p.d->undo->step_side(false, p.from_top) == since.side; };
    std::map<const OpenDocument*, std::size_t> passed;
    std::map<OpenDocument*, std::vector<std::size_t>> raised;
    std::vector<Later> others;
    std::vector<std::size_t> own;  // counted from the newest
    for (std::size_t k = 0; k < count; ++k) {
        std::vector<Place> places;
        bool whole = true;
        if (!world) places.push_back({active(), k});
        else for (const std::string& name : world_editing_->undo[count - 1 - k]) { if (OpenDocument* d = document(name)) places.push_back({d, passed[d]++}); else whole = false; }
        if (!whole || places.empty() || !std::all_of(places.begin(), places.end(), newer)) break;
        if (!std::all_of(places.begin(), places.end(), mine)) {
            for (const Place& p : places) { others.push_back({p.d, {}}); p.d->undo->step_touch(false, p.from_top, others.back().touch); }
            continue;
        }
        const bool passes = others.empty() || std::all_of(places.begin(), places.end(), [&](const Place& p) {
            scene::StepTouch touch;
            p.d->undo->step_touch(false, p.from_top, touch);
            std::string shared;
            return std::all_of(others.begin(), others.end(), [&](const Later& l) {
                return (l.d != p.d || touch.independent_of(l.touch, shared)) && std::none_of(l.touch.view.begin(), l.touch.view.end(), [&](std::uint64_t x) { return std::find(touch.view.begin(), touch.view.end(), x) != touch.view.end(); });
            });
        });
        if (!passes) break;
        own.push_back(k);
        for (const Place& p : places) raised[p.d].push_back(p.from_top);
    }
    if (own.size() < 2) return;
    if (own.back() != own.size() - 1) {
        for (auto& [d, at] : raised) d->undo->raise(false, std::move(at));
        if (world) {
            WorldEditing& w = *world_editing_;
            std::vector<std::vector<std::string>> steps;
            std::vector<std::uint64_t> ids;
            for (auto k = own.rbegin(); k != own.rend(); ++k) { steps.push_back(std::move(w.undo[count - 1 - *k])); ids.push_back(w.undo_ids[count - 1 - *k]); }
            for (auto k = own.rbegin(); k != own.rend(); ++k) { const auto at = static_cast<std::ptrdiff_t>(*k) + 1; w.undo.erase(w.undo.end() - at); w.undo_ids.erase(w.undo_ids.end() - at); }  // the oldest first
            for (std::size_t i = 0; i < steps.size(); ++i) { w.undo.push_back(std::move(steps[i])); w.undo_ids.push_back(ids[i]); }
        }
        join_merges_ = false;
    }
    join_undo(undo_mark() - own.size());
}

void Session::mark_newest(EditMark& mark) {
    if (playing() || active() == nullptr || (in_edited_world(active_) ? world_editing_->undo.empty() : active()->undo->undo_count() == 0)) return;
    std::map<const OpenDocument*, std::size_t> passed;
    const auto below = [&](const OpenDocument* d) {
        if (d == nullptr) return;
        const std::uint64_t id = d->undo->step_id(false, passed[d]++);
        for (EditMark::Place& p : mark.places) if (p.document == d->name && id != 0) p.step = std::min(p.step, id - 1);
    };
    if (!in_edited_world(active_)) below(active());
    else for (const std::string& name : world_editing_->undo.back()) below(document(name));
}

WorldEditing& Session::begin_world_editing(std::string_view world) {
    world_editing_ = std::make_unique<WorldEditing>();
    world_editing_->world = std::string(world);
    join_merges_ = false;
    // a world document edited before its stream opened: its steps stay undoable
    if (const OpenDocument* d = document(world); d != nullptr) {
        const std::size_t n = d->undo->undo_count();
        world_editing_->undo.assign(n, {d->name});
        world_editing_->undo_ids.clear();
        for (std::size_t i = 0; i < n; ++i) world_editing_->undo_ids.push_back(++world_editing_->next_step_id);
    }
    return *world_editing_;
}

void Session::stream_active_world(bool at_start) {
    OpenDocument* d = active();
    if (!reopen_world || d == nullptr || world_editing_ != nullptr || d->doc->kind() != scene::DocumentKind::World) return;
    if (at_start && world_start_view(*d->doc, camera)) { d->camera = camera; camera_moved(); }
    open_world_here(d->name);
}

struct Session::WorldCheck {
    std::string world;
    std::atomic<bool> stop{false};
    bool ok = false, keep_camera = false;
    bool held = false;   // until the script types are loaded: a chunk is read without components it does not know
    bool again = false;  // the components changed under it
    bool mixed = false;  // another program's step changed files under it
    std::unique_ptr<player::PreparedWorld> result = std::make_unique<player::PreparedWorld>();
    std::shared_ptr<SceneRead> document;  // the world's own, unless it is open
    core::json::Value args;
    CallerMarks caller = CallerMarks::current();  // who named `args`: the open is that caller's
    std::string error;
    core::Work work;
    explicit WorldCheck(std::string name) : world(std::move(name)), work("Open " + world, true) { work.step("Checking the world's files"); }
};

std::unique_ptr<player::PreparedWorld> Session::take_prepared_world(std::string_view world) {
    if (!world_prepared(world)) return nullptr;
    std::unique_ptr<player::PreparedWorld> out = std::move(checked_world_->result);
    checked_world_.reset();
    return out;
}

bool Session::world_prepared(std::string_view world) const { return checked_world_ != nullptr && checked_world_->world == world; }

bool Session::world_checking() const { return world_check_ != nullptr; }

void Session::stop_world_check() {
    if (world_check_ != nullptr) world_check_->stop.store(true, std::memory_order_release);
    world_check_.reset();
    checked_world_.reset();
}

void Session::mark_files(player::PreparedWorld& prepared) const {
    constexpr std::uint64_t kUnsaved = ~std::uint64_t{0};
    prepared.index_mark = assets_written_;
    prepared.prefab_mark = prefab_revision_;
    for (const auto& d : documents_) {
        prepared.document_marks[d->name] = d->dirty ? kUnsaved : d->revision;
        if (d->dirty && d->doc->is_prefab()) prepared.prefab_mark = kUnsaved;
    }
}

// The check that was running; stopped ones still read until their threads have ended.
std::shared_ptr<Session::WorldCheck> Session::end_world_checks() {
    if (world_check_ != nullptr && world_check_->held) return nullptr;  // it waits for this load
    std::shared_ptr<WorldCheck> ended = std::exchange(world_check_, nullptr);
    if (ended != nullptr) ended->stop.store(true, std::memory_order_release);
    std::vector<std::string> keys;
    for (const auto& job : background_) if (job->key.starts_with(kWorldCheckJob)) keys.push_back(job->key);
    for (const std::string& key : keys) finish_background_job(key);
    return ended;
}

void Session::restart_world_check(const std::shared_ptr<WorldCheck>& ended) {
    if (ended == nullptr || world_check_ != nullptr) return;
    auto next = std::make_shared<WorldCheck>(ended->world);
    next->args = std::move(ended->args);
    next->keep_camera = ended->keep_camera;
    next->caller = ended->caller;
    if (std::string why; !start_world_check(std::move(next), why)) log(core::Severity::Warning, "editor", why);
}

// It runs on its own project instance: the session's may change while it reads.
bool Session::prepare_world_open(const std::string& world, core::json::Value args, std::string& error) {
    if (world_check_ != nullptr && world_check_->world == world) {
        if (args.type() == core::json::Type::Object) {
            // a caller that names a place gets it; the stored camera is for the world that opens by itself
            if (args.find("x") != nullptr || args.find("y") != nullptr || args.find("z") != nullptr) world_check_->keep_camera = false;
            world_check_->args = std::move(args);
            world_check_->caller = CallerMarks::current();
        }
        return true;
    }
    stop_world_check();
    if (std::string late; !settle_work(late, world)) { error = "world " + world + " is not open: " + late; return false; }
    // what an interrupted conversion or save left is repaired before the job reads the world, which would refuse it or index what the repair changes
    if (world_editing_ == nullptr || world_editing_->world != world) {
        std::vector<std::string> notes;
        if (!streaming::recover_world_swap(*project_, world, notes, error) || !repair_world_save(world, notes, error)) return false;
        for (const std::string& n : notes) log(core::Severity::Info, "editor", n);
    }
    auto check = std::make_shared<WorldCheck>(world);
    check->args = std::move(args);
    if (script_types_loading()) {
        check->held = true;
        check->work.step("Waiting for the project's script types");
        world_check_ = std::move(check);
        return true;
    }
    return start_world_check(std::move(check), error);
}

bool Session::start_world_check(std::shared_ptr<WorldCheck> check, std::string& error) {
    if (const std::string held = files_held_elsewhere(); !held.empty()) {
        check->held = true;
        check->work.step("Waiting for " + held);
        world_check_ = std::move(check);
        return true;
    }
    const CallerMarksScope as_asked(check->caller);
    mark_files(*check->result);
    const std::string folder(project_->folder());
    // a stopped check may still end its directory: the next one runs beside it under its own key
    static std::uint64_t checks = 0;
    const std::string key = std::string(kWorldCheckJob) + "-" + std::to_string(++checks);
    check->document = document(check->world) == nullptr ? std::make_shared<SceneRead>() : nullptr;
    const bool started = start_background(key, "Checking world " + check->world, [check, folder, beside = in_window() && !platform::batch_mode()] {
        const jobs::BackgroundScope off_frame;
        scene::Project p;
        if (!p.open(folder, check->error)) return;
        const player::WorldStartDesc desc{.project = &p, .world = check->world, .pack_wait_seconds = 0, .stop = &check->stop, .work = &check->work, .levels_beside = beside, .bake_beside = beside, .leave_out_newer = true};
        const std::string before = scene::file_step_now(folder).last_elsewhere;
        check->ok = player::prepare_world(desc, *check->result, check->error);
        const scene::FileStepNow after = scene::file_step_now(folder);
        check->mixed = after.elsewhere() || after.last_elsewhere != before;
        if (check->document == nullptr || !check->ok || check->mixed) return;
        check->document->folder = folder;
        check->document->name = check->world;
        check->document->run();
    }, [check](Session& s) {
        if (s.world_check_ != check || check->stop.load(std::memory_order_acquire)) return;
        const CallerMarksScope as_asker(check->caller);
        s.world_check_.reset();
        if (check->again || check->mixed || !s.files_held_elsewhere().empty()) { s.restart_world_check(check); return; }
        if (!check->ok) {
            s.world_busy = check->result->pack.busy;
            if (s.world_busy) s.wait_for_world(check->world);
            else { s.refused_world_ = check->world; s.refused_world_caller_ = check->caller; }
            s.log(core::Severity::Warning, "editor", "world " + check->world + " is not open: " + check->error + (s.world_busy ? "; it opens by itself then" : s.schema_build_ != 0 ? "; it is tried again when the running compile brings its script types" : ""));
            if (check->args.type() != core::json::Type::Object && s.world_editing_ != nullptr) (void)s.run("world.close");
            return;
        }
        s.checked_world_ = check;
        const Camera kept = s.world_camera_.value_or(s.camera);
        if (const auto& bakes = check->result->pack.pending; bakes != nullptr) {  // the view may still wait for its shaders
            bakes->look_from(static_cast<double>(kept.x), static_cast<double>(kept.z));
            bakes->start();
        }
        if (check->args.type() != core::json::Type::Object) return;
        if (check->document != nullptr && check->document->ok && !check->document->mixed) s.scene_reads_.insert_or_assign(check->world, check->document);
        const CommandResult opened = s.run("world.open", check->args);
        if (opened.ok) { if (check->keep_camera) { s.camera = kept; s.camera_moved(); } s.world_camera_.reset(); s.reopen_options = {}; return; }
        s.checked_world_.reset();
        s.log(core::Severity::Warning, "editor", "world " + check->world + " is not open: " + opened.error);
    }, error);
    if (started) world_check_ = std::move(check);
    return started;
}

void Session::end_cancelled_world() {
    if (world_check_ != nullptr && world_check_->work.cancelled()) {
        log(core::Severity::Info, "editor", "opening world " + world_check_->world + " was cancelled");
        stop_world_check();
        if (world_editing_ != nullptr) (void)run("world.close");
        return;
    }
    if (world_editing_ == nullptr) return;
    StreamedWorld* w = scene_view(*this).streamed();
    if (w == nullptr || (w->failed.empty() && (w->work == nullptr || !w->work->cancelled()))) return;
    const std::string why = w->failed.empty() ? "opening it was cancelled" : w->failed, name = w->name;
    w->work.reset();
    w->failed.clear();
    const CommandResult closed = run("world.close");
    log(core::Severity::Warning, "editor", "world " + name + (closed.later ? " closes once its edits are saved: " : closed.ok ? " is closed: " : " stays open with unsaved edits: ") + why);
}

void Session::wait_for_world(const std::string& world) {
    waiting_world_ = world;
    waiting_world_caller_ = CallerMarks::current();
}

std::string_view Session::opening_world() const {
    if (world_check_ != nullptr) return world_check_->world;
    if (checked_world_ != nullptr) return checked_world_->world;
    if (world_editing_ != nullptr && scene_view(const_cast<Session&>(*this)).reopens_world()) return world_editing_->world;
    return waiting_world_;
}

bool Session::opens_world(std::string_view world) const noexcept {
    return waiting_world_ == world || (world_check_ != nullptr && world_check_->world == world) || (checked_world_ != nullptr && checked_world_->world == world);
}

// At the camera, which stays; a world another process packs opens once that pack has ended (tick), so the window never waits for it.
void Session::open_world_here(const std::string& world) {
    if (world_check_ != nullptr && world_check_->world == world) return;  // the running check opens it
    const Camera kept = world_camera_.value_or(camera);
    world_busy = false;
    waiting_world_.clear();
    refused_world_.clear();
    core::json::Object open{{"world", core::json::Value(world)}, {"x", core::json::Value(static_cast<double>(kept.x))}, {"y", core::json::Value(static_cast<double>(kept.y))},
                            {"z", core::json::Value(static_cast<double>(kept.z))}, {"hold_seconds", core::json::Value(0.0)}};
    if (const core::json::Value* of = reopen_options.find("world"); of != nullptr && of->as_string() == world)
        for (const auto& [key, value] : reopen_options.as_object()) if (key != "world") open.emplace_back(key, value);
    const core::json::Value args(std::move(open));
    if (open_world_in_background && project_ != nullptr && !world_prepared(world)) {
        std::string error;
        if (!prepare_world_open(world, args, error)) log(core::Severity::Warning, "editor", error);
        else if (world_check_ != nullptr) world_check_->keep_camera = true;
        return;
    }
    const CommandResult opened = run("world.open", args);
    if (opened.ok) { camera = kept; camera_moved(); world_camera_.reset(); reopen_options = {}; return; }
    if (world_busy) wait_for_world(world);
    else { refused_world_ = world; refused_world_caller_ = CallerMarks::current(); }
    log(core::Severity::Warning, "editor", "world " + world + " is not open: " + opened.error + (world_busy ? "; it opens by itself then" : ""));
}

void Session::end_world_editing() { deferred_rehomes_.clear(); redo_rehomes_.clear(); world_editing_.reset(); join_merges_ = false; }

bool Session::in_edited_world(std::string_view document) const noexcept {
    if (world_editing_ == nullptr) return false;
    const std::string& w = world_editing_->world;
    return document == w || in_edited_chunk(document);
}
bool Session::in_edited_chunk(std::string_view document) const noexcept {
    if (world_editing_ == nullptr) return false;
    const std::string& w = world_editing_->world;
    return document.size() > w.size() + 1 && document.starts_with(w) && document[w.size()] == '/';
}

namespace {
// Every step of the stack is a selection alone: an empty command, no title, nothing written outside.
bool selections_alone(const scene::UndoStack& stack) {
    for (const bool redo : {false, true}) {
        const std::size_t n = redo ? stack.redo_count() : stack.undo_count();
        for (std::size_t k = 0; k < n; ++k) {
            scene::StepTouch touch;
            stack.step_touch(redo, k, touch);
            if (!stack.step_title(redo, k).empty() || touch.outside || !touch.changed.empty() || !touch.destroyed.empty() || !touch.used.empty() || !touch.view.empty()) return false;
        }
    }
    return true;
}
}  // namespace

bool Session::close_idle_chunk(std::string_view name) {
    if (!in_edited_chunk(name) || playing() || files_turning_ || pointer_drag_active_ || saving(name)) return false;
    const OpenDocument* d = document(name);
    if (d == nullptr || d->undo == nullptr || d->dirty || d->overwrites.has_value() || !d->tried.empty() || !d->moved_with.empty() || !d->terrain_changes->chunks.empty()) return false;
    if (name == active_ || name == play_return_.document || (seat_ != nullptr && name == window_.at.document)) return false;
    if (inspector_lock_ != nullptr && inspector_lock_->document == name) return false;
    for (const auto& held : seats_away_) if (const auto at = held.lock(); at != nullptr && *at == name && (seat_ == nullptr || at != seat_->away)) return false;
    const auto rehomes = [&](const auto& list) { return std::ranges::any_of(list, [&](const auto& r) { return r.second.document == name; }); };
    if (rehomes(deferred_rehomes_) || rehomes(redo_rehomes_)) return false;
    WorldEditing& w = *world_editing_;
    if (w.landed_from == name || std::ranges::any_of(w.landed, [&](const auto& l) { return l.second.document == name; })) return false;
    if (!selections_alone(*d->undo)) return false;
    // its selection steps leave the world's history with it, and a step that held nothing else goes whole
    const auto forget = [&](std::vector<std::vector<std::string>>& steps, std::vector<std::uint64_t>& ids) {
        std::size_t whole = 0;
        for (std::size_t k = steps.size(); k-- > 0;) {
            if (std::erase(steps[k], name) == 0 || !steps[k].empty()) continue;
            steps.erase(steps.begin() + static_cast<std::ptrdiff_t>(k));
            if (k < ids.size()) ids.erase(ids.begin() + static_cast<std::ptrdiff_t>(k));
            ++whole;
        }
        return whole;
    };
    w.dropped += forget(w.undo, w.undo_ids);  // a mark taken before stays the place it was
    (void)forget(w.redo, w.redo_ids);
    std::erase_if(w.redo_parts, [&](const auto& part) { return part.first == name; });
    join_merges_ = false;
    std::vector<streaming::WorldNames::Part> now;
    now.push_back(streaming::names_in(std::string(name), *d->doc));
    w.names.take(std::move(now));  // saved, so its files hold the same
    w.names_closed.insert_or_assign(std::string(name), ++w.names_closes);
    documents_.erase(std::remove_if(documents_.begin(), documents_.end(), [&](const auto& x) { return x->name == name; }), documents_.end());
    touch("scene");
    return true;
}

std::string Session::read_only_reason(std::string_view document) const {
    return in_edited_world(document) && !world_editing_->read_only.empty() ? "the world is open read only: " + world_editing_->read_only : std::string();
}

namespace {
constexpr std::string_view kOriginEcef = "WorldOrigin/ecef", kOriginFrame = "WorldOrigin/frame_ecef";

// The prefix of a path that ends in a WorldOrigin's ecef or an axis of it: "" on the entity, "<prefab id>/" inside an instance.
bool ecef_path(std::string_view path, std::string& prefix) {
    const std::size_t at = path.find(kOriginEcef);
    if (at == std::string_view::npos || (at > 0 && path[at - 1] != '/')) return false;
    const std::string_view rest = path.substr(at + kOriginEcef.size());
    if (!rest.empty() && rest.front() != '.') return false;
    prefix = std::string(path.substr(0, at));
    return true;
}

struct EcefEdit { scene::LocalId target; bool override_path = false; std::string prefix; };

// What a command edits of the ecef of WorldOrigins; a set component gets its frame in the payload, as schema defaults fill the rest.
void collect_ecef_edits(scene::Command& c, std::vector<EcefEdit>& out) {
    for (scene::Command& x : c.batch) collect_ecef_edits(x, out);
    if (c.type == scene::CommandType::SetComponent && c.name == "WorldOrigin" && c.payload.type() == core::json::Type::Object) {
        const core::json::Value* ecef = c.payload.find("ecef");
        const geo::WorldOrigin defaults;
        const core::json::Value frame = ecef != nullptr ? *ecef : core::json::Value(core::json::Array{core::json::Value(defaults.ecef.x), core::json::Value(defaults.ecef.y), core::json::Value(defaults.ecef.z)});
        c.payload.set("frame_ecef", frame);
        return;
    }
    const bool over = c.type == scene::CommandType::SetOverride || c.type == scene::CommandType::ClearOverride;
    std::string prefix;
    if ((!over && c.type != scene::CommandType::SetProperty) || !ecef_path(c.name, prefix)) return;
    if (std::none_of(out.begin(), out.end(), [&](const EcefEdit& e) { return e.target == c.target && e.override_path == over && e.prefix == prefix; })) out.push_back({c.target, over, prefix});
}

// The edits that write the frame an ecef edit leaves behind, read from the document with the edit applied.
void frame_edits(scene::Document& doc, const scene::PrefabLoader& load, const EcefEdit& edit, std::vector<scene::Command>& out) {
    const scene::Entity* e = doc.find(edit.target);
    if (e == nullptr) return;
    if (!edit.override_path) {
        const auto it = e->components.find("WorldOrigin");
        const core::json::Value* ecef = it != e->components.end() ? it->second.find("ecef") : nullptr;
        if (ecef == nullptr) return;
        if (it->second.find("frame_ecef") != nullptr) { out.push_back(scene::cmd_set_property(edit.target, "WorldOrigin", "frame_ecef", *ecef)); return; }
        core::json::Value whole = it->second;
        whole.set("frame_ecef", *ecef);
        out.push_back(scene::cmd_set_component(edit.target, "WorldOrigin", std::move(whole)));
        return;
    }
    if (e->prefab == nullptr) return;
    const std::string frame_path = edit.prefix + std::string(kOriginFrame);
    std::vector<scene::Command> clears;
    bool edited = false, framed = false;
    std::string prefix;
    for (const scene::Override& ov : e->prefab->overrides) {
        edited = edited || (ecef_path(ov.path, prefix) && prefix == edit.prefix);
        framed = framed || ov.path == frame_path;
        if (ov.path.starts_with(frame_path + ".")) clears.push_back(scene::cmd_clear_override(edit.target, ov.path));
    }
    if (!edited) {  // the prefab's own ecef again, and its frame with it
        out.insert(out.end(), clears.begin(), clears.end());
        if (framed) out.push_back(scene::cmd_clear_override(edit.target, frame_path));
        return;
    }
    // a mark in the frame's place finds the entity the path names in the expanded instance
    const core::json::Value mark(core::json::Array{core::json::Value(1.0), core::json::Value(2.0), core::json::Value(3.0)});
    std::vector<scene::Command> marked = clears;
    marked.push_back(scene::cmd_set_override(edit.target, frame_path, mark));
    const scene::Result tried = scene::apply(doc, scene::cmd_batch(std::move(marked)));
    if (!tried.ok) return;
    scene::Document expanded;
    std::vector<scene::Issue> issues;
    (void)scene::expand_entity(doc, edit.target, load, expanded, issues);
    (void)scene::apply(doc, tried.inverse);
    for (const scene::LocalId id : expanded.all()) {
        const auto& components = expanded.find(id)->components;
        const auto it = components.find("WorldOrigin");
        if (it == components.end()) continue;
        const core::json::Value *frame = it->second.find("frame_ecef"), *ecef = it->second.find("ecef");
        if (frame == nullptr || ecef == nullptr || core::json::write(*frame) != core::json::write(mark)) continue;
        out.insert(out.end(), clears.begin(), clears.end());
        out.push_back(scene::cmd_set_override(edit.target, frame_path, *ecef));
        return;
    }
}

// An edit of a WorldOrigin's ecef also writes its frame_ecef: the frame the document's scene coordinates are authored in.
scene::Command with_authored_frame(scene::Document& doc, const scene::PrefabLoader& load, const scene::Command& c) {
    scene::Command out = c;
    std::vector<EcefEdit> edits;
    collect_ecef_edits(out, edits);
    if (edits.empty()) return out;
    const scene::Result tried = scene::apply(doc, out);
    if (!tried.ok) return out;
    std::vector<scene::Command> frames;
    for (const EcefEdit& e : edits) frame_edits(doc, load, e, frames);
    (void)scene::apply(doc, tried.inverse);
    if (frames.empty()) return out;
    out = tried.resolved;  // the ids the try assigned
    if (out.type != scene::CommandType::Batch) out = scene::cmd_batch({std::move(out)});
    out.batch.insert(out.batch.end(), std::make_move_iterator(frames.begin()), std::make_move_iterator(frames.end()));
    return out;
}

bool same_fields(const scene::Command& a, const scene::Command& b) {
    if (a.type != b.type || !(a.target == b.target) || a.name != b.name || a.batch.size() != b.batch.size()) return false;
    for (std::size_t i = 0; i < a.batch.size(); ++i) if (!same_fields(a.batch[i], b.batch[i])) return false;
    return true;
}
bool continues_fields(const scene::Command& before, const scene::Command& now) { return same_fields(before, now) || scene::covers(now, before); }
void collect_targets(const scene::Command& c, std::vector<scene::LocalId>& out) {
    if (c.target.valid() && std::find(out.begin(), out.end(), c.target) == out.end()) out.push_back(c.target);
    for (const scene::Command& x : c.batch) collect_targets(x, out);
}
std::string describe_targets(const OpenDocument* d, const scene::Command& c) {
    std::vector<scene::LocalId> ids;
    collect_targets(c, ids);
    std::string out;
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = d != nullptr && d->doc != nullptr ? d->doc->find(id) : nullptr;
        out += (out.empty() ? "" : ", ") + (e != nullptr ? e->name : id.str());
    }
    return out.empty() ? std::string("entity") : out;
}
struct SideGuard {
    std::string& slot;
    std::string saved;
    SideGuard(std::string& s, const std::string& next) : slot(s), saved(std::move(s)) { slot = next; }
    ~SideGuard() { slot = std::move(saved); }
};
}  // namespace

void Session::end_world_redo(const OpenDocument& edited) {
    WorldEditing& w = *world_editing_;
    // nobody can redo them any more
    for (const auto& [name, step] : w.redo_parts) if (OpenDocument* other = name != edited.name ? document(name) : nullptr) (void)other->undo->drop_redo(step);
    w.redo_parts.clear();
    w.redo.clear();
    w.redo_ids.clear();
    redo_rehomes_.clear();
}

scene::LocalId Session::note_world_edit(OpenDocument& d, std::size_t steps_before, bool merge, const scene::Command& command, scene::LocalId created) {
    if (world_editing_ == nullptr || !in_edited_world(d.name)) return created;
    WorldEditing& w = *world_editing_;
    const bool joins = merge && join_merges_ && !w.undo.empty() && join_side_ == side_ && continues_fields(join_fields_, command);
    if (d.undo->steps_made() != steps_before) {
        if (joins) w.undo.back().push_back(d.name);
        else { w.undo.push_back({d.name}); w.undo_ids.push_back(++w.next_step_id); join_merges_ = false; }
    } else if (!joins) {
        join_merges_ = false;
    }
    end_world_redo(d);
    last_edit_ = command;
    if (defer_world_rehome_) {
        const std::uint64_t step_id = w.undo_ids.empty() ? 0 : w.undo_ids.back();
        const bool pointer = pointer_drag_active_ && side_.empty();
        if (const auto it = deferred_rehomes_.find(side_); it != deferred_rehomes_.end() && it->second.document == d.name && it->second.step_id == step_id) {
            // the next edit of a drag is compared as it was asked for, without what the place on the Earth added to it
            const scene::Command& raw = raw_edit_ != nullptr ? *raw_edit_ : command;
            if (continues_fields(it->second.raw, raw)) { it->second.command = command; it->second.raw = raw; }
            else { it->second.command = scene::cmd_batch({std::move(it->second.command), command}); it->second.raw = scene::cmd_batch({std::move(it->second.raw), raw}); }
            it->second.pointer_gesture = it->second.pointer_gesture || pointer;
        } else {
            deferred_rehomes_[side_] = DeferredRehome{d.name, side_, command, step_id, pointer, raw_edit_ != nullptr ? *raw_edit_ : command};
        }
        return created;
    }
    deferred_rehomes_.erase(side_);
    return w.edited ? w.edited(d, command, created, true) : created;
}

void Session::flush_one_rehome(DeferredRehome dr, bool follow_selection) {
    if (world_editing_ == nullptr || !world_editing_->edited) {
        log(core::Severity::Warning, "editor", "pending re-home of " + describe_targets(document(dr.document), dr.command) + " from " + dr.document + " was dropped: no streamed world is open");
        return;
    }
    OpenDocument* d = document(dr.document);
    if (d == nullptr || !in_edited_world(d->name)) {
        log(core::Severity::Warning, "editor", "pending re-home of " + describe_targets(d, dr.command) + " from " + dr.document + " was dropped: document is not open in world " + world_editing_->world);
        return;
    }
    WorldEditing& w = *world_editing_;
    if (std::find(w.undo_ids.begin(), w.undo_ids.end(), dr.step_id) == w.undo_ids.end()) {
        log(core::Severity::Warning, "editor", "pending re-home of " + describe_targets(d, dr.command) + " from " + dr.document + " was dropped: its undo step is no longer in world " + w.world);
        return;
    }
    const bool buried = w.undo_ids.empty() || w.undo_ids.back() != dr.step_id;
    if (buried) {
        w.undo.push_back({});
        w.undo_ids.push_back(++w.next_step_id);
    }
    const DeferWorldRehomeScope scope(*this, false);
    const SideGuard side_guard(side_, dr.side);
    last_edit_ = dr.command;
    (void)w.edited(*d, dr.command, {}, follow_selection);
    if (buried && !w.undo.empty() && w.undo.back().empty()) {
        w.undo.pop_back();
        w.undo_ids.pop_back();
    }
}

void Session::flush_world_rehome(bool follow_selection) {
    const auto it = deferred_rehomes_.find(side_);
    if (it == deferred_rehomes_.end()) return;
    DeferredRehome dr = std::move(it->second);
    deferred_rehomes_.erase(it);
    flush_one_rehome(std::move(dr), follow_selection);
}

void Session::flush_all_world_rehomes(bool follow_selection) {
    corridor_follow_finish(*this);
    while (!deferred_rehomes_.empty()) {
        const auto it = deferred_rehomes_.begin();
        DeferredRehome dr = std::move(it->second);
        deferred_rehomes_.erase(it);
        flush_one_rehome(std::move(dr), follow_selection);
    }
}

void Session::flush_non_pointer_world_rehomes() {
    std::vector<std::string> keys;
    for (const auto& [k, dr] : deferred_rehomes_) if (!dr.pointer_gesture) keys.push_back(k);
    for (const std::string& k : keys) {
        const auto it = deferred_rehomes_.find(k);
        if (it == deferred_rehomes_.end() || it->second.pointer_gesture) continue;
        DeferredRehome dr = std::move(it->second);
        deferred_rehomes_.erase(it);
        flush_one_rehome(std::move(dr), false);
    }
}

void Session::flush_recovered_world_rehomes() {
    if (recovered_rehomes_.empty() || world_editing_ == nullptr || !world_editing_->edited || !world_editing_->ready) return;
    std::vector<RecoveredRehome> pending = std::exchange(recovered_rehomes_, {});
    WorldEditing& w = *world_editing_;
    const DeferWorldRehomeScope scope(*this, false);
    for (RecoveredRehome& r : pending) {
        if (!in_edited_world(r.document)) { recovered_rehomes_.push_back(std::move(r)); continue; }
        OpenDocument* d = document(r.document);
        if (d == nullptr) {
            log(core::Severity::Warning, "editor", "recovered pending re-home from " + r.document + " was dropped: document is not open in world " + w.world);
            continue;
        }
        std::vector<scene::Command> parts;
        for (const scene::LocalId id : r.roots) if (id.valid()) parts.push_back(scene::cmd_set_component(id, "Transform", core::json::Value()));
        if (parts.empty()) continue;
        const scene::Command cmd = parts.size() == 1 ? std::move(parts.front()) : scene::cmd_batch(std::move(parts));
        const bool fresh = w.undo.empty() || !w.undo.back().empty();
        if (fresh) { w.undo.push_back({}); w.undo_ids.push_back(++w.next_step_id); }
        last_edit_ = cmd;
        (void)w.edited(*d, cmd, {}, false);
        if (fresh && !w.undo.empty() && w.undo.back().empty()) { w.undo.pop_back(); w.undo_ids.pop_back(); }
    }
}

namespace {
void remap_targets(scene::Command& c, const std::map<scene::LocalId, scene::LocalId>& ids) {
    if (const auto it = ids.find(c.target); it != ids.end()) c.target = it->second;
    for (scene::Command& x : c.batch) remap_targets(x, ids);
}
}  // namespace

void Session::note_terrain_edit(std::span<const TerrainTileEdit> tiles, bool files_only) {
    // one entry a chunk: without a view nothing takes them
    for (const TerrainTileEdit& t : tiles) {
        const auto held = std::find_if(terrain_edits_.begin(), terrain_edits_.end(), [&](const TerrainTileEdit& e) { return e.chunk == t.chunk; });
        if (held == terrain_edits_.end()) { terrain_edits_.push_back(t); continue; }
        held->x0 = std::min(held->x0, t.x0); held->z0 = std::min(held->z0, t.z0);
        held->x1 = std::max(held->x1, t.x1); held->z1 = std::max(held->z1, t.z1);
        held->layers = static_cast<std::uint8_t>(held->layers | t.layers);
    }
    files_step_ = files_only;
}

std::vector<TerrainTileEdit> Session::take_terrain_edits() { return std::exchange(terrain_edits_, {}); }

void Session::join_moved(const std::map<scene::LocalId, scene::LocalId>& ids) { remap_targets(join_fields_, ids); }

namespace {
// The entities a command gives other values; false when it changes more than values. A component it adds or takes off shows at the entity.
bool value_targets(const scene::Command& c, std::vector<scene::LocalId>& out) {
    using T = scene::CommandType;
    switch (c.type) {
        case T::Batch: return std::all_of(c.batch.begin(), c.batch.end(), [&](const scene::Command& b) { return value_targets(b, out); });
        case T::SetComponent: case T::RemoveComponent: case T::SetProperty: case T::SetOverride: case T::ClearOverride:
            if (c.name.find("Enabled") != std::string::npos) return false;  // hides the subtree
            if (std::find(out.begin(), out.end(), c.target) == out.end()) out.push_back(c.target);
            return true;
        case T::Rename: case T::SetBounds: return true;
        default: return false;
    }
}
// Neither a name nor a component's coming or going nor a greybox's mark in the Hierarchy; asked for a command and its inverse.
bool values_alone(const scene::Command& c) {
    using T = scene::CommandType;
    if (c.type == T::Batch) return std::all_of(c.batch.begin(), c.batch.end(), &values_alone);
    return c.type == T::SetBounds || ((c.type == T::SetComponent || c.type == T::SetProperty || c.type == T::SetOverride) && !c.name.starts_with("Csg"));
}
}  // namespace

bool OpenDocument::note_values(const scene::Command& applied, const scene::Command& inverse) {
    constexpr std::size_t kMostEdits = 256;
    ValueEdit e{revision, {}};
    e.environment = applied.type == scene::CommandType::SetSingleton && applied.name == "Environment" && inverse.type == scene::CommandType::SetSingleton;
    if (!e.environment && !value_targets(applied, e.entities)) return false;
    value_edits.push_back(std::move(e));
    if (value_edits.size() > kMostEdits) value_edits.pop_front();
    return values_alone(applied) && values_alone(inverse);
}

void Session::renew_earth_prefabs() {
    if ((earth_prefabs_ == nullptr) == in_window() && earth_prefabs_at_ == prefab_revision_ && earth_project_ == project_revision_) return;
    earth_prefabs_ = in_window() ? nullptr : std::make_unique<scene::PrefabCache>();
    earth_prefabs_at_ = prefab_revision_;
    earth_project_ = project_revision_;
    earth_frame_.reset();
}

bool Session::same_earth_frame(std::string_view a, std::string_view b) {
    if (project_ == nullptr || document(a) == nullptr || document(b) == nullptr) return false;
    renew_earth_prefabs();
    streaming::PrefabSource sources(*project_, prefab_loader(earth_prefabs_ != nullptr ? *earth_prefabs_ : held_prefabs()));
    const auto of = [&](std::string_view name) {
        streaming::EarthFrame out;
        const OpenDocument* at = document(in_edited_world(name) ? std::string_view(world_editing_->world) : name);
        if (at != nullptr) (void)streaming::earth_frame_of(sources, *at->doc, out);
        return out;
    };
    const streaming::EarthFrame x = of(a), y = of(b);
    return x.set && y.set && x.flat == y.flat && x.frame.origin.x == y.frame.origin.x && x.frame.origin.y == y.frame.origin.y && x.frame.origin.z == y.frame.origin.z;
}

// The command with what keeps a root's place on the Earth and its Transform one; a merged edit of the same document takes the frame of the one before.
scene::Command Session::on_earth(OpenDocument& d, const scene::Command& command, bool merge, std::span<const scene::LocalId> kept) {
    if (project_ == nullptr) return command;
    renew_earth_prefabs();
    streaming::PrefabSource sources(*project_, prefab_loader(earth_prefabs_ != nullptr ? *earth_prefabs_ : held_prefabs()));
    if (!merge || earth_frame_of_ != d.name || earth_frame_side_ != side_) earth_frame_.reset();
    earth_frame_of_ = d.name;
    earth_frame_side_ = side_;
    // a chunk's roots stand in the frame of its world's origin
    const auto earth = [&] {
        if (earth_frame_.has_value()) return *earth_frame_;
        streaming::EarthFrame out;
        const OpenDocument* world = in_edited_world(d.name) ? document(world_editing_->world) : nullptr;
        (void)streaming::earth_frame_of(sources, world != nullptr ? *world->doc : *d.doc, out);
        earth_frame_ = out;
        return out;
    };
    const auto whole = [&](scene::LocalId id, std::string_view component) { return merge && d.undo->newest_sets_whole(id, component); };
    return with_earth_place(*d.doc, sources, earth, command, kept, whole);
}

scene::Result Session::apply_joined(OpenDocument& d, const scene::Command& command, bool as_written) {
    if (std::string why = read_only_reason(d.name); !why.empty()) { scene::Result r; r.reason = std::move(why); return r; }
    const PrefabsNow prefabs(*this);
    scene::Result r = d.undo->apply(as_written ? with_authored_frame(*d.doc, prefabs.load, command) : on_earth(d, with_authored_frame(*d.doc, prefabs.load, command), false));
    if (!r.ok && !r.partial) return r;  // what stands of a refused one is a step of the document's history, so it is one of the world's
    mark_unsaved(d);
    ++d.revision;
    ++edits_;
    if (world_editing_ != nullptr && in_edited_world(d.name)) {
        if (world_editing_->undo.empty()) {
            world_editing_->undo.push_back({});
            world_editing_->undo_ids.push_back(++world_editing_->next_step_id);
        }
        world_editing_->undo.back().push_back(d.name);
        end_world_redo(d);
        join_merges_ = true;
        join_side_ = side_;
        join_fields_ = last_edit_;
    }
    touch("edit");
    return r;
}

scene::Result Session::apply_in_world(OpenDocument& d, const scene::Command& command) {
    if (world_editing_ == nullptr || !in_edited_world(d.name)) { scene::Result r; r.reason = d.name + " is no document of an open streamed world"; return r; }
    WorldEditing& w = *world_editing_;
    w.undo.push_back({});
    w.undo_ids.push_back(++w.next_step_id);
    last_edit_ = command;
    scene::Result r = apply_joined(d, command);
    if (!r.ok && !r.partial) { w.undo.pop_back(); w.undo_ids.pop_back(); }
    join_merges_ = false;
    return r;
}

std::vector<std::string> Session::edited_places() const {
    std::vector<std::string> out;
    if (!active_.empty()) out.push_back(active_);
    if (seat_ != nullptr && !window_.at.document.empty()) out.push_back(window_.at.document);
    for (const auto& held : seats_away_) if (const auto at = held.lock(); at != nullptr && !at->empty() && (seat_ == nullptr || at != seat_->away)) out.push_back(*at);
    return out;
}

bool Session::begin_open_edit(const std::string& of, const std::string& side, std::function<void()> finish, std::string& error) {
    finish_open_edit();
    if (document(of) == nullptr || playing()) { error = playing() ? std::string("stop play mode first") : of + " is not open"; return false; }
    if (files_turning_) { error = files_title_ + " still changes its files: edit when it is done"; return false; }
    flush_all_world_rehomes(false);
    open_edit_ = std::make_unique<OpenEdit>();
    open_edit_->finish = std::move(finish);
    open_edit_->world = world_editing_ != nullptr && in_edited_world(of);
    open_edit_->document = of;
    open_edit_->side = side;
    open_edit_->before = edit_mark();
    return true;
}
scene::Result Session::apply_open(OpenDocument& d, const scene::Command& command) {
    scene::Result r;
    if (open_edit_ == nullptr || (open_edit_->world ? !in_edited_world(d.name) : d.name != open_edit_->document)) { r.reason = d.name + " is no scene of this edit"; return r; }
    const SideGuard as_made(side_, open_edit_->side);
    const bool begins = open_edit_->world && (open_edit_->made == 0 || world_editing_->undo_ids.empty() || world_editing_->undo_ids.back() != open_edit_->step);
    if (begins) {
        world_editing_->undo.push_back({});
        world_editing_->undo_ids.push_back(++world_editing_->next_step_id);
        open_edit_->step = world_editing_->undo_ids.back();
    }
    r = apply_joined(d, command, true);
    if (r.ok || r.partial) ++open_edit_->made;
    else if (begins) { world_editing_->undo.pop_back(); world_editing_->undo_ids.pop_back(); }
    return r;
}
void Session::end_open_edit() {
    if (open_edit_ == nullptr) return;
    const std::unique_ptr<OpenEdit> edit = std::move(open_edit_);
    join_merges_ = false;
    if (OpenDocument* d = document(edit->document); d != nullptr && !edit->world && edit->made > 1) d->undo->join(std::min(edit->made, d->undo->undo_count()));
}
void Session::drop_open_edit() {
    if (open_edit_ == nullptr) return;
    const bool world = open_edit_->world, some = open_edit_->made != 0;
    const std::uint64_t step = open_edit_->step;
    const EditMark before = std::move(open_edit_->before);
    const std::string of = open_edit_->document;
    end_open_edit();
    if (!some || (world && (world_editing_ == nullptr || world_editing_->undo_ids.empty() || world_editing_->undo_ids.back() != step))) return;
    const SelectionMark was = selection_mark();
    scene::Result r;
    if (world) {
        r = step_world(false);
        WorldEditing& w = *world_editing_;
        if (r.ok) {
            for (const std::string& name : w.redo.back()) if (OpenDocument* d = document(name)) d->undo->drop_newest_redo();
            w.redo.pop_back();
            if (!w.redo_ids.empty()) { redo_rehomes_.erase(w.redo_ids.back()); w.redo_ids.pop_back(); }
        }
        if (active_ != was.document && document(was.document) != nullptr) activate(was.document);
    } else if (OpenDocument* d = document(of); d != nullptr) {
        r = d->undo->undo();
        if (r.ok) d->undo->drop_newest_redo();
        mark_unsaved(*d);
        ++d->revision;
        ++edits_;
    }
    if (!r.ok) log(core::Severity::Warning, "editor", "an edit that did not end could not be taken back: " + r.reason);
    else clean_again(before, of);
    select(was.ids, was.primary);
    touch("edit");
}
void Session::finish_open_edit() {
    if (open_edit_ == nullptr || open_edit_->finish == nullptr) return;
    const std::function<void()> finish = std::exchange(open_edit_->finish, nullptr);
    finish();
    end_open_edit();
}

// A world step: its documents undone last first, or redone first first; the first document becomes the active one.
scene::Result Session::step_world(bool redo) {
    WorldEditing& w = *world_editing_;
    std::vector<std::vector<std::string>>& from = redo ? w.redo : w.undo;
    std::vector<std::vector<std::string>>& to = redo ? w.undo : w.redo;
    std::vector<std::uint64_t>& from_ids = redo ? w.redo_ids : w.undo_ids;
    std::vector<std::uint64_t>& to_ids = redo ? w.undo_ids : w.redo_ids;
    scene::Result r;
    if (from.empty()) { r.reason = redo ? "redo: nothing to redo" : "undo: nothing to undo"; return r; }
    std::vector<std::string> step = std::move(from.back());
    from.pop_back();
    const std::uint64_t step_id = from_ids.empty() ? 0 : from_ids.back();
    if (!from_ids.empty()) from_ids.pop_back();
    join_merges_ = false;
    // a part that left a document's stack: the history ends here, in the list and in every document of the world
    std::map<const OpenDocument*, std::size_t> parts;
    for (const std::string& name : step) {
        const OpenDocument* d = document(name);
        if (d != nullptr && ++parts[d] <= (redo ? d->undo->redo_count() : d->undo->undo_count())) continue;
        r.reason = std::string(redo ? "Redo" : "Undo") + " ends here: " + name + " no longer holds its part of the step, so this step and every " + (redo ? "later" : "older") + " one left the history";
        for (const std::unique_ptr<OpenDocument>& x : documents_) {
            if (!in_edited_world(x->name)) continue;
            if (redo) x->undo->clear_redo();
            else while (x->undo->undo_count() != 0) x->undo->drop_oldest();
        }
        if (redo) { w.redo_parts.clear(); redo_rehomes_.clear(); } else w.dropped += from.size() + 1;
        from.clear();
        from_ids.clear();
        if (run_depth_ == 0) log(core::Severity::Warning, "editor", r.reason);  // a command's refusal is in the console already
        return r;
    }
    if (!step.empty() && step.front() != active_)
        if (const OpenDocument* first = document(step.front()); first != nullptr && (first->undo->next_changes_document(redo) || first->undo->step_title(redo, 0).empty())) activate(step.front());  // a step of the view alone leaves the active scene
    r.ok = true;
    bool content = false, values = true;
    const std::size_t n = step.size();
    std::vector<OpenDocument*> done;
    std::vector<std::pair<std::string, std::uint64_t>> turned;
    for (std::size_t i = 0; i < n && r.ok; ++i) {
        OpenDocument* d = document(step[redo ? i : n - 1 - i]);
        if (d == nullptr) { r.ok = false; r.reason = "the step's scene " + step[redo ? i : n - 1 - i] + " is not open"; break; }
        files_step_ = false;
        const bool changes = d->undo->next_changes_document(redo);
        const std::uint64_t part = d->undo->step_id(redo, 0);
        scene::Result one = redo ? d->undo->redo() : d->undo->undo();
        if (!one.warning.empty()) log(core::Severity::Warning, "editor", one.warning);
        if (one.partial) { mark_unsaved(*d); ++d->revision; ++edits_; touch("edit"); }
        if (!one.ok) { r = one; break; }
        done.push_back(d);
        if (part != 0) turned.emplace_back(d->name, part);
        if (changes || files_step_) {
            values = values && d->dirty && changes && !files_step_;
            mark_unsaved(*d);
            if (changes) { ++d->revision; if (!files_step_) values = d->note_values(one.resolved, one.inverse) && values; }
            content = true;
        }
    }
    if (r.ok) {
        to.push_back(std::move(step));
        to_ids.push_back(step_id);
        for (auto& part : turned) {
            if (!redo) { w.redo_parts.push_back(std::move(part)); continue; }
            if (const auto at = std::find(w.redo_parts.rbegin(), w.redo_parts.rend(), part); at != w.redo_parts.rend()) w.redo_parts.erase(std::next(at).base());
        }
    } else if (r.kept) {
        // files refused after documents of the step had gone ahead: those come back, and the step is the next one as before
        bool whole = true;
        while (!done.empty()) { OpenDocument* d = done.back(); done.pop_back(); whole = (redo ? d->undo->undo() : d->undo->redo()).ok && whole; ++d->revision; }
        if (whole) { from.push_back(std::move(step)); from_ids.push_back(step_id); content = false; }
    } else if (step_id != 0) {
        redo_rehomes_.erase(step_id);
    }
    // a step that failed otherwise is dropped: its documents' own stacks no longer line up with it
    if (r.ok && content) { ++edits_; if (values) touch_values(); else touch("edit"); }
    return r;
}

scene::Result Session::apply(const scene::Command& command, bool merge, std::shared_ptr<scene::UndoEffect> effect, std::span<const scene::LocalId> as_written) {
    finish_open_edit();
    run_waiting_edit(*this);
    OpenDocument* d = active();
    if (d == nullptr) { scene::Result r; r.reason = "no active scene"; return r; }
    if (std::string why = edit_refusal(); !why.empty()) { scene::Result r; r.reason = std::move(why); return r; }
    if (world_editing_ != nullptr) { world_editing_->landed.clear(); world_editing_->landed_from.clear(); }
    if (playing()) {
        if (replay_ != nullptr || play_doc_ == nullptr) { scene::Result r; r.reason = "a replay plays the recording back: stop it to edit"; return r; }
        emptied_.clear();
        unreached_ = {};
        PlayTouched values;
        scene::Result r = apply_play_edit(command, &values);
        if (r.ok) {
            note_play_edit(std::string(scene::command_name(command.type)));
            note_play_step(r.resolved, r.inverse, merge, std::move(values));
        }
        touch("play-edit");
        return r;
    }
    if (std::string why = read_only_reason(d->name); !why.empty()) { scene::Result r; r.reason = std::move(why); return r; }
    if (const auto it = deferred_rehomes_.find(side_); it != deferred_rehomes_.end()) {
        const bool continues = world_editing_ != nullptr && merge && effect == nullptr && d->name == it->second.document &&
                               !world_editing_->undo_ids.empty() && world_editing_->undo_ids.back() == it->second.step_id && continues_fields(it->second.raw, command);
        if (!continues) {
            flush_world_rehome(false);
            d = active();
            if (d == nullptr) { scene::Result r; r.reason = "no active scene"; return r; }
        }
    }
    if (world_editing_ != nullptr) { world_editing_->landed.clear(); world_editing_->landed_from = d->name; }
    const std::size_t steps = d->undo->steps_made();
    // an empty batch after note_terrain_edit: files changed, the document did not
    const bool files_only = std::exchange(files_step_, false) && command.type == scene::CommandType::Batch && command.batch.empty();
    const PrefabsNow prefabs(*this);
    scene::Command kept;  // with the places painted objects are taken from by hand kept free
    const bool keeps = !merge && ObjectBrush::keep_free(*this, *d->doc, command, kept);
    const scene::Command authored = on_earth(*d, with_authored_frame(*d->doc, prefabs.load, keeps ? kept : command), merge, as_written);
    const std::string edited = d->name;
    std::map<scene::LocalId, TakenObject> taken = taken_by(*d->doc, authored, prefabs.load);
    if (!taken.empty()) { emptied_.clear(); unreached_ = {}; }
    std::set<std::uint64_t> gone;
    scene::Result r = d->undo->apply(authored, merge, std::move(effect));
    if (r.partial) { mark_unsaved(*d); ++d->revision; ++edits_; touch("edit"); raw_edit_ = &command; (void)note_world_edit(*d, steps, false, authored, {}); raw_edit_ = nullptr; }
    if (r.ok) {
        if (!taken.empty()) gone = empty_names_of(*d, taken);
        bool values = d->dirty;  // the first edit marks the scene
        mark_unsaved(*d);
        if (!files_only) { ++d->revision; values = d->note_values(r.resolved, r.inverse) && values; }
        ++edits_;
        if (d->doc->is_prefab()) { const scene::DocumentEntry* pe = project_ != nullptr ? project_->document(d->name) : nullptr; touch_prefabs(pe != nullptr ? std::string_view(pe->path) : std::string_view{}); }
        if (values) touch_values(); else touch("edit");
        raw_edit_ = &command;
        r.created = note_world_edit(*d, steps, merge, authored, r.created);
        raw_edit_ = nullptr;
        if (!taken.empty()) {
            empty_names_elsewhere(edited, gone);
            say_emptied(taken);
            note_deleted(*this, edited, world_of(edited), taken, gone);
            if (run_depth_ == 0) look_for_noted_names(*this);
        }
    }
    return r;
}
void Session::enter_seat(Seat& seat, bool back) {
    window_.at = selection_mark();
    window_.camera = camera;
    seat_ = &seat;
    side_ = seat.name;
    selection_.clear();
    primary_ = {};
    // a play shows one scene to both sides
    if (!seat.away->empty()) seat.at.document = *seat.away;  // it may have another name since
    if (!seat.taken || (playing() && !back) || document(seat.at.document) == nullptr) {
        if (!seat.taken) seat.camera = camera;
        seat.taken = true;
        camera = seat.camera;
        return;
    }
    active_ = seat.at.document;
    camera = seat.camera;
    const OpenDocument* d = active();
    for (const scene::LocalId id : seat.at.ids) if (d->doc->find(id) != nullptr) selection_.push_back(id);
    primary_ = std::find(selection_.begin(), selection_.end(), seat.at.primary) != selection_.end() ? seat.at.primary : (selection_.empty() ? scene::LocalId{} : selection_.back());
}

void Session::leave_seat() {
    Seat& seat = *seat_;
    seat.at = selection_mark();
    seat.camera = camera;
    // a seat that is gone leaves the list here; this one is in it once
    std::erase_if(seats_away_, [&](const auto& held) { const auto at = held.lock(); return at == nullptr || at == seat.away; });
    *seat.away = seat.at.document;
    seats_away_.push_back(seat.away);
    seat_ = nullptr;
    side_.clear();
    selection_.clear();
    primary_ = {};
    camera = window_.camera;
    const OpenDocument* d = document(window_.at.document);
    if (d == nullptr) {
        // the window had no scene, or the client closed it: it shows the client's
        if (OpenDocument* now = active(); now != nullptr) camera = now->camera = seat.camera;
        touch("scene");
        return;
    }
    active_ = window_.at.document;
    for (const scene::LocalId id : window_.at.ids) if (d->doc->find(id) != nullptr) selection_.push_back(id);
    primary_ = std::find(selection_.begin(), selection_.end(), window_.at.primary) != selection_.end() ? window_.at.primary : (selection_.empty() ? scene::LocalId{} : selection_.back());
}

bool Session::raise_own_step(bool redo, std::string& refusal, const EditMark* since) {
    const char* const verb = redo ? "redo" : "undo";
    OpenDocument* d = active();
    const auto side_name = [](std::string_view side) { return side.empty() ? std::string("the window") : std::string(side); };
    if (playing()) {
        const std::vector<PlayStep>& steps = redo ? play_redo_ : play_undo_;
        std::string why;
        if (steps.empty() || raise_play_step(redo, why)) return true;
        refusal = std::string(verb) + ": " + why + "; edit." + verb + " with any true takes the newest, " + side_name(steps.back().side) + "'s";
        return false;
    }
    if (const scene::UndoStack* const own = project_stack(redo)) {
        // file steps never pass each other: the newest of the project's is the caller's own or stays
        if (own->step_side(redo, 0) == side_) return true;
        refusal = std::string(verb) + ": the newest step is " + side_name(own->step_side(redo, 0)) + "'s, a change of the project's files made with no scene open; edit." + verb + " with any: true takes it back";
        return false;
    }
    if (d == nullptr || playing()) return true;
    struct Place { OpenDocument* d = nullptr; std::size_t from_top = 0; };
    const bool world = in_edited_world(d->name);
    std::vector<std::vector<std::string>>* steps = !world ? nullptr : redo ? &world_editing_->redo : &world_editing_->undo;
    const std::size_t count = steps != nullptr ? steps->size() : redo ? d->undo->redo_count() : d->undo->undo_count();
    std::map<OpenDocument*, std::size_t> passed;
    struct Later { Place at; scene::StepTouch touch; };
    std::vector<Later> later;
    for (std::size_t k = 0; k < count; ++k) {
        std::vector<Place> places;
        if (steps == nullptr) places.push_back({d, k});
        else for (const std::string& name : (*steps)[count - 1 - k]) if (OpenDocument* x = document(name)) places.push_back({x, passed[x]++});
        if (places.empty()) continue;
        const bool own_step = since != nullptr ? std::any_of(places.begin(), places.end(), [&](const Place& p) { return made_since(*since, *p.d, p.from_top); })
                                               : places.front().d->undo->step_side(redo, places.front().from_top) == side_;
        if (!own_step) {
            for (const Place& p : places) { later.push_back({p, {}}); p.d->undo->step_touch(redo, p.from_top, later.back().touch); }
            continue;
        }
        if (later.empty()) return true;
        for (const Place& p : places) {
            scene::StepTouch own;
            p.d->undo->step_touch(redo, p.from_top, own);
            const std::unordered_set<std::uint64_t> marks(own.view.begin(), own.view.end());
            for (const Later& l : later) {
                std::string shared;
                const bool view = !marks.empty() && std::any_of(l.touch.view.begin(), l.touch.view.end(), [&](std::uint64_t x) { return marks.contains(x); });
                if (!view && (l.at.d != p.d || own.independent_of(l.touch, shared))) continue;
                if (view) shared = "what is hidden or locked";
                const scene::Entity* e = p.d->doc->find(scene::LocalId::parse(shared));
                refusal = std::string(verb) + ": " + side_name(l.at.d->undo->step_side(redo, l.at.from_top)) + " touched " + (e != nullptr ? e->name : shared) + " after your last step (" +
                          std::string(l.at.d->undo->step_name(redo, l.at.from_top)) + "); take that one back first, or run edit." + verb + " with any: true, which takes the newest step whoever made it";
                return false;
            }
        }
        std::map<OpenDocument*, std::vector<std::size_t>> raised;
        for (const Place& p : places) raised[p.d].push_back(p.from_top);
        for (auto& [x, at] : raised) x->undo->raise(redo, std::move(at));
        if (steps != nullptr) {
            std::rotate(steps->end() - 1 - static_cast<std::ptrdiff_t>(k), steps->end() - static_cast<std::ptrdiff_t>(k), steps->end());
            std::vector<std::uint64_t>& ids = redo ? world_editing_->redo_ids : world_editing_->undo_ids;
            if (ids.size() == steps->size())
                std::rotate(ids.end() - 1 - static_cast<std::ptrdiff_t>(k), ids.end() - static_cast<std::ptrdiff_t>(k), ids.end());
        }
        join_merges_ = false;
        return true;
    }
    if (later.empty()) return true;  // nothing at all: the stack says so
    refusal = std::string(verb) + ": no step of yours is left; the newest is " + side_name(later.front().at.d->undo->step_side(redo, later.front().at.from_top)) + "'s (" +
              std::string(later.front().at.d->undo->step_name(redo, later.front().at.from_top)) + "), which edit." + verb + " with any: true takes back";
    return false;
}

void Session::note_play_step(scene::Command forward, scene::Command back, bool merge, PlayTouched values) {
    play_redo_.clear();
    if (merge && !play_undo_.empty() && play_undo_.back().view.empty() && play_undo_.back().side == side_ && same_fields(play_undo_.back().forward, forward)) {
        play_undo_.back().forward = std::move(forward);
        play_undo_.back().values.merge(values);
        return;
    }
    play_undo_.push_back(PlayStep{std::move(forward), std::move(back), side_, ++play_step_ids_, {}, std::move(values)});
}

scene::Result Session::step_play(bool redo) {
    scene::Result r;
    std::vector<PlayStep>& from = redo ? play_redo_ : play_undo_;
    if (from.empty()) { r.reason = redo ? "redo: nothing of this Play was taken back" : "undo: nothing was changed in this Play, and the scene's own steps wait for Stop"; return r; }
    if (play_doc_ == nullptr) r.ok = true;  // a replay takes no edit, so its steps are of the view alone
    else r = apply_play_edit(redo ? from.back().forward : from.back().back);
    if (!r.ok) return r;
    swap_play_changes(from.back().values);
    const std::vector<std::shared_ptr<scene::UndoEffect>>& view = from.back().view;
    std::string none;
    for (std::size_t i = 0; i < view.size(); ++i) (void)(redo ? view[i]->redo(none) : view[view.size() - 1 - i]->undo(none));
    (redo ? play_undo_ : play_redo_).push_back(std::move(from.back()));
    from.pop_back();
    select(selection_, primary_);
    touch("play-edit");
    return r;
}

scene::Result Session::step(bool redo) {
    scene::Result r;
    finish_open_edit();
    if (playing()) return step_play(redo);
    if (scene::UndoStack* const own = project_stack(redo)) {
        if (begin_files_step(redo, r)) return r;
        project_turning_ = true;
        r = redo ? own->redo() : own->undo();
        project_turning_ = false;
        if (!r.warning.empty()) log(core::Severity::Warning, "editor", r.warning);
        return r;
    }
    OpenDocument* d = active();
    if (d == nullptr) { r.reason = project_ == nullptr ? "no active scene" : redo ? "redo: nothing to redo" : "undo: nothing to undo"; return r; }
    const bool in_world = world_editing_ != nullptr && in_edited_world(d->name);
    if (redo && deferred_rehomes_.contains(side_)) {
        flush_world_rehome(false);
        d = active();
        if (d == nullptr) { r.reason = "no active scene"; return r; }
    }
    if (begin_files_step(redo, r)) return r;
    if (in_world) {
        WorldEditing& w = *world_editing_;
        if (!redo) {
            std::optional<std::pair<std::string, DeferredRehome>> held;
            if (!w.undo_ids.empty()) {
                const std::uint64_t top_id = w.undo_ids.back();
                for (auto it = deferred_rehomes_.begin(); it != deferred_rehomes_.end(); ++it) {
                    if (it->second.step_id != top_id) continue;
                    held.emplace(it->first, std::move(it->second));
                    deferred_rehomes_.erase(it);
                    break;
                }
            }
            r = step_world(false);
            if (held) {
                if (r.ok) redo_rehomes_[held->second.step_id] = std::move(held->second);
                else deferred_rehomes_[held->first] = std::move(held->second);
            }
            select(selection_, primary_);
            return r;
        }
        const std::uint64_t top_id = w.redo_ids.empty() ? 0 : w.redo_ids.back();
        r = step_world(true);
        if (r.ok && top_id != 0) {
            if (const auto it = redo_rehomes_.find(top_id); it != redo_rehomes_.end()) {
                DeferredRehome dr = std::move(it->second);
                redo_rehomes_.erase(it);
                flush_one_rehome(std::move(dr), true);
            }
        }
        select(selection_, primary_);
        return r;
    }
    files_step_ = false;
    const bool changes = d->undo->next_changes_document(redo);
    r = redo ? d->undo->redo() : d->undo->undo();
    if (!r.warning.empty()) log(core::Severity::Warning, "editor", r.warning);
    if (r.partial) { mark_unsaved(*d); ++d->revision; ++edits_; touch("edit"); }
    if (r.ok && !changes && !files_step_) return r;  // a selection, or files alone: the scene stays as saved as it was
    select(selection_, primary_);
    if (r.ok) { mark_unsaved(*d); if (changes) ++d->revision; ++edits_; if (d->doc->is_prefab()) { const scene::DocumentEntry* pe = project_ != nullptr ? project_->document(d->name) : nullptr; touch_prefabs(pe != nullptr ? std::string_view(pe->path) : std::string_view{}); } touch("edit"); }
    return r;
}
void Session::note_unmoved(bool redo, std::string_view reason) {
    for (const std::string_view prefix : {redo ? "edit.redo: " : "edit.undo: ", redo ? "redo: " : "undo: "}) if (reason.starts_with(prefix)) reason.remove_prefix(prefix.size());
    note_in_view(std::string(redo ? "Redo" : "Undo") + " did nothing: " + std::string(reason.substr(0, reason.find('\n'))));
}
void Session::note_in_view(std::string text) {
    unmoved = std::move(text);
    ++unmoved_count;
}

namespace {
// a step taken without the command: the hooks hear of it as they do of edit.undo and edit.redo
scene::Result stepped(Session& s, scene::Result r, std::string_view command) {
    if (r.ok) for (const SessionHook& h : session_hook_registry.all()) if (h.after_edit != nullptr) h.after_edit(s, command, {});
    return r;
}
}  // namespace
scene::Result Session::undo() {
    const DeletesTurn turn(*this, false);
    return stepped(*this, step(false), "edit.undo");
}
scene::Result Session::redo() {
    const DeletesTurn turn(*this, true);
    return stepped(*this, step(true), "edit.redo");
}

void Session::record_command(std::string_view name, const core::json::Value& params) {
    if (recording_.file == nullptr) return;
    core::json::Object entry;
    entry.emplace_back("command", core::json::Value(std::string(name)));
    entry.emplace_back("params", params);
    if (!side_.empty()) entry.emplace_back("side", core::json::Value(side_));
    if (inspector_scope_ != nullptr && inspector_scope_->elsewhere()) entry.emplace_back("scene", core::json::Value(inspector_scope_->document()));
    std::string line = core::json::write(core::json::Value(std::move(entry)));
    line.erase(std::remove(line.begin(), line.end(), '\n'), line.end());
    line += '\n';
    if (!log_holds_.empty()) { held_log_lines_.push_back(std::move(line)); return; }
    if (!recording_.file->write(line)) log(core::Severity::Error, "editor", "cannot append to the command log " + recording_.path);
}

CommandResult Session::run(std::string_view name, const core::json::Value& params) {
    const auto refuse = [this](std::string why) { log(core::Severity::Warning, "editor", why); return CommandResult::refusal(std::move(why)); };
    if (name.starts_with("cli.")) {
        const core::Command* cli = core::find_command(name.substr(4));
        if (cli == nullptr) return CommandResult::fail("unknown command " + std::string(name));
        if (std::string why = undeclared_params(name, kCliParams, params); !why.empty()) return refuse(std::move(why));
        CliRun ran = run_cli_tool(*this, *cli, split_cli_args(params));
        if (ran.refused) return CommandResult::refusal(std::move(ran.error));
        const int code = ran.code;
        core::json::Object o = std::move(ran.value);
        if (code != 0) {
            CommandResult r = CommandResult::fail(std::string(name) + " exited with code " + std::to_string(code));
            r.value = core::json::Value(std::move(o));
            log(core::Severity::Warning, "editor", std::string(name) + ": " + r.error);
            return r;
        }
        return CommandResult::success(core::json::Value(std::move(o)));
    }
    // the one check of an MCP call: a direct tool call, an entry of a replayed log and a command run by another command pass here
    if (std::string why = mcp_code_refusal(name); !why.empty()) return CommandResult::refusal(std::move(why));
    const EditorCommand* c = find_editor_command(*this, name);
    if (c && c->extension) if (std::string why = mcp_code_refusal(name, "runs project code"); !why.empty()) return CommandResult::refusal(std::move(why));
    if (c != nullptr) if (std::string why = undeclared_params(*c, params); !why.empty()) return refuse(std::move(why));
    if (!name.starts_with("view.") && !name.starts_with("window.") && !name.starts_with("tool.")) run_waiting_edit(*this);  // those change nothing it could change
    // the one check of an MCP call's arguments: a direct tool call, an entry of a replayed log and a command run by another command pass here
    if (std::string why = mcp_argument_refusal(*this, name, params); !why.empty()) return CommandResult::refusal(std::move(why));
    if (c == nullptr) return CommandResult::fail("unknown command " + std::string(name));
    if (c->needs_project && project_ == nullptr) {
        const scene::Project* const opening = project_opening();
        return CommandResult::fail(std::string(name) + (opening != nullptr ? ": " + opening->title() + " is still opening; ask again when it is there" : std::string(": no project open")));
    }
    if (c->needs_scene && active() == nullptr) return CommandResult::fail(std::string(name) + ": no active scene");
    if (c->records)
        for (const SessionHook& h : session_hook_registry.all()) if (h.before_edit != nullptr) h.before_edit(*this);
    if (!defer_world_rehome_ && !deferred_rehomes_.empty() && name != "gizmo.drag" && name != "edit.undo" && name != "edit.redo" && name != "world.close") {
        if (name == "world.save" || name == "scene.save" || name == "scene.save_all" || name == "play.start" || name == "play.scene" || name == "play.from_view") {
            flush_all_world_rehomes(false);
        } else if (deferred_rehomes_.contains(side_) && (c->records || name == "selection.set" || name == "viewport.pick")) {
            flush_world_rehome(false);
        }
    }
    CommandArgs args;
    args.params = params.type() == core::json::Type::Object ? params : core::json::Value(core::json::Object{});
    args.command = c->name;
    // Only commands that may read project files wait for background writes; interactive drags and scoped commands handle their own chunks.
    static constexpr std::string_view kQuick[] = {"view.", "window.", "selection.", "tool.", "viewport."};
    static constexpr std::string_view kQuickNames[] = {
        "terrain.brush", "terrain.outline", "terrain.outline.apply", "terrain.copy", "terrain.copy.apply", "terrain.copy.mode", "terrain.cursor", "terrain.layer.pick",
        "terrain.writes.retry", "terrain.writes.save_copies", "gizmo.drag", "edit.undo", "edit.redo",
        "scene.save", "world.save", "file.save_all", "scene.close", "world.close", "project.close", "game.pick", "extension.list",
    };
    const TerrainUnsaved* tu = terrain_unsaved(*this);
    const bool behind_now = tu != nullptr && tu->behind;
    const bool quick = behind_now || std::ranges::any_of(kQuick, [&](std::string_view p) { return name.starts_with(p); }) ||
                       std::ranges::find(kQuickNames, name) != std::end(kQuickNames);
    if (std::string late; !quick) {
        if (!settle_work(late, {}, false)) {
            if (late != last_late_warning_) {
                last_late_warning_ = late;
                log(core::Severity::Warning, "editor", std::string(name) + " runs without a change that is not on the disk: " + late);
            }
        } else {
            last_late_warning_.clear();
        }
    }
    if (c->records) finish_open_edit();
    const RefusalWatch refusals;
    EditMark began = c->records ? edit_mark() : EditMark{};
    const std::size_t steps = c->records ? undo_mark() : 0;
    const std::uint64_t edits = edits_;
    if (run_depth_++ == 0) files_refused_ = false;
    CommandResult r = c->fn(*this, args);
    if (--run_depth_ == 0) { look_for_noted_names(*this); drop_old_steps(); }
    // refused only because another step's files change: in a window it waits for them and runs then
    if (!r.ok && files_refused_ && run_depth_ == 0 && saves_beside() && !files_running().empty()) return in_turn(*this, name, args);
    if (r.ok && c->records && !r.no_step && (!r.later || r.made)) record_command(name, r.resolved.type() == core::json::Type::Object ? r.resolved : args.params);
    if (r.ok && c->records && !r.no_step) {
        if (edits_ != edits && active_ == began.document && undo_mark() == steps) mark_newest(began);
        for (const SessionHook& h : session_hook_registry.all()) if (h.after_edit != nullptr) h.after_edit(*this, name, began);
    }
    // one console line per failure: a multi-line error (a compiler's lines) stays whole in the command's result
    if (!r.ok && !r.refused && !refusals.shown(r.error)) log(core::Severity::Warning, "editor", std::string(name) + ": " + r.error.substr(0, r.error.find('\n')) + (r.error.find('\n') != std::string::npos ? " (more lines in the command's error)" : ""));
    return r;
}

void Session::note_recent(std::string_view command, const core::json::Value& params) {
    core::json::Value entry(core::json::Object{{"command", core::json::Value(std::string(command))}, {"params", params.type() == core::json::Type::Object ? params : core::json::Value(core::json::Object{})}});
    const std::string text = core::json::write(entry);
    std::erase_if(recent_commands, [&](const core::json::Value& v) { return core::json::write(v) == text; });
    recent_commands.insert(recent_commands.begin(), std::move(entry));
    if (recent_commands.size() > 8) recent_commands.resize(8);
}

namespace {
constexpr std::size_t kCommandLogHead = 64 * 1024;

// A log session.log wrote: its first line, whole within the head, is a JSON object with a string "command".
bool command_log_head(std::string_view head) {
    const std::size_t end = head.find('\n');
    if (end == std::string_view::npos && head.size() >= kCommandLogHead) return false;
    std::string_view line = head.substr(0, end == std::string_view::npos ? head.size() : end);
    if (line.ends_with('\r')) line.remove_suffix(1);
    core::json::Value v;
    core::json::ParseError perr;
    if (line.empty() || !core::json::parse(line, v, perr) || v.type() != core::json::Type::Object) return false;
    const core::json::Value* command = v.find("command");
    return command != nullptr && command->type() == core::json::Type::String;
}


// The log at `path`, or `folded` below `root` through folder handles when one is given: made new, or an empty file or a log of its own opened to append.
bool open_command_log(platform::AppendFile& next, const std::string& path, const platform::ResolvedRoot* root, const std::string& folded, std::string& error) {
    bool exists = false;
    std::string why;
    if (root != nullptr ? next.create_new_below(root->resolved(), folded, why, &exists) : next.create_new(path, &exists)) return true;
    if (!why.empty()) { error = "the command log " + why; return false; }
    if (!exists) { error = "cannot create the command log " + path + ": its folder must exist and be writable"; return false; }
    if (platform::is_link(path)) { error = path + " is a link: session.log never writes through a link; name a new file"; return false; }
    std::string head;
    if (!(root != nullptr ? next.open_existing_below(root->resolved(), folded, head, kCommandLogHead, why) : next.open_existing(path, head, kCommandLogHead))) {
        error = !why.empty() ? "the command log " + why : "cannot open " + path + " for appending (not a regular file, or not writable): make it writable or name a new file";
        return false;
    }
    if (!head.empty() && !command_log_head(head)) {
        error = path + " exists and is no command log of session.log: it is left unchanged; name a new file or remove this one";
        return false;
    }
    char last = '\n';
    if (!head.empty() && (!next.last_byte(last) || (last != '\n' && !next.write("\n")))) { error = "cannot append to the command log " + path; return false; }
    return true;
}
}  // namespace

bool Session::set_command_log(std::string_view file, std::string& error) {
    if (file.empty()) { recording_ = {}; return true; }
    const std::string path(file);
    // a name that cannot exist here (on Windows "a.txt:s", a stream of a.txt) is refused before any open
    std::string name;
    if (!platform::fold_relative(platform::file_name(path), name, error)) { error = "the command log " + path + ": " + error; return false; }
    auto next = std::make_unique<platform::AppendFile>();
    if (!open_command_log(*next, path, nullptr, {}, error)) return false;
    recording_ = {std::move(next), path, resolved_log(path)};
    return true;
}

bool Session::set_command_log(const platform::ResolvedRoot& root, std::string_view relative, std::string& error) {
    std::string full, folded;
    if (!root.inside(relative, full, error) || !platform::fold_relative(relative, folded, error)) return false;
    auto next = std::make_unique<platform::AppendFile>();
    if (!open_command_log(*next, full, &root, folded, error)) return false;
    recording_ = {std::move(next), full, resolved_log(full)};
    return true;
}

bool Session::set_command_log(std::string_view file) {
    std::string error;
    if (set_command_log(file, error)) return true;
    log(core::Severity::Warning, "editor", "session.log: " + error);
    return false;
}

std::string Session::command_log_text() const {
    std::string text;
    if (recording_.file == nullptr) return text;
    (void)platform::read_text(recording_.path, text);
    for (const std::string& line : held_log_lines_) text += line;
    return text;
}

CommandLogHold::CommandLogHold(Session& session) : session_(session), depth_(session.log_holds_.size()) { session_.log_holds_.push_back(session_.held_log_lines_.size()); }

void CommandLogHold::drop() noexcept {
    if (session_.log_holds_.size() > depth_) session_.held_log_lines_.resize(session_.log_holds_[depth_]);
}

CommandLogHold::~CommandLogHold() {
    if (session_.log_holds_.size() <= depth_) return;
    session_.log_holds_.resize(depth_);
    if (!session_.log_holds_.empty()) return;  // an outer hold still waits
    std::vector<std::string> lines = std::move(session_.held_log_lines_);
    session_.held_log_lines_.clear();
    if (session_.recording_.file == nullptr) return;
    for (const std::string& line : lines)
        if (!session_.recording_.file->write(line)) { session_.log(core::Severity::Error, "editor", "cannot append to the command log " + session_.recording_.path); return; }
}

bool Session::replay(std::string_view log_file, std::size_t& applied, std::string& error) {
    applied = 0;
    constexpr std::size_t kDeepest = 8;
    if (paused_logs_.size() >= kDeepest) { error = "a log replays another more than " + std::to_string(kDeepest) + " deep, or itself: " + std::string(log_file); return false; }
    std::string text;
    if (!platform::read_text(log_file, text)) { error = "cannot read " + std::string(log_file); return false; }
    // a replay records nothing, and a recording a replayed session.log starts ends with it
    paused_logs_.push_back(std::exchange(recording_, {}));
    struct Paused {
        Session& s;
        ~Paused() { s.recording_ = std::move(s.paused_logs_.back()); s.paused_logs_.pop_back(); }
    } paused{*this};
    std::map<std::string, Seat> seats;  // a step an attached client made runs at a seat of its own again
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string_view line(text.data() + pos, end - pos);
        pos = end + 1;
        if (line.find_first_not_of(" \t\r") == std::string_view::npos) continue;
        core::json::Value v;
        core::json::ParseError perr;
        if (!core::json::parse(line, v, perr)) { error = "log entry " + std::to_string(applied + 1) + ": " + perr.message; return false; }
        const core::json::Value* name = v.find("command");
        const core::json::Value* params = v.find("params");
        if (name == nullptr) { error = "log entry " + std::to_string(applied + 1) + ": no command"; return false; }
        const core::json::Value* side = v.find("side");
        Seat* seat = nullptr;
        if (side != nullptr && side->type() == core::json::Type::String) { seat = &seats[side->as_string()]; seat->name = side->as_string(); }
        const SeatScope scope(*this, seat);
        std::shared_ptr<InspectorSubject> place;  // a locked Inspector's step in a scene beside the active one
        if (const core::json::Value* scene = v.find("scene"); scene != nullptr && scene->type() == core::json::Type::String) { place = std::make_shared<InspectorSubject>(); place->document = scene->as_string(); }
        const InspectorScope in(*this, place);
        if (!in.holds()) { error = "log entry " + std::to_string(applied + 1) + " (" + name->as_string() + "): scene " + place->document + " is not open"; return false; }
        core::json::Value given = params != nullptr ? *params : core::json::Value(core::json::Object{});
        // the engine that wrote the log ignored such a name, so the entry runs without it
        if (const EditorCommand* c = find_editor_command(*this, name->as_string()); c != nullptr)
            if (const std::string why = undeclared_params(*c, given); !why.empty()) {
                log(core::Severity::Warning, "editor", "log entry " + std::to_string(applied + 1) + ": " + why + "; it runs without what it does not take");
                std::erase_if(given.as_object(), [c](const auto& kv) { return std::ranges::none_of(c->params, [&kv](const CommandParam& p) { return p.name == kv.first; }); });
            }
        const CommandResult r = run(name->as_string(), given);
        if (!r.ok) { error = "log entry " + std::to_string(applied + 1) + " (" + name->as_string() + "): " + r.error; return false; }
        ++applied;
    }
    return true;
}

void Session::install_console_sink() {
    main_thread_ = platform::current_thread_id();
    core::set_diagnostic_sink(&console_sink, this);
    sink_installed_ = true;
}

bool Session::gpu_hold_line(std::string_view message) {
    const bool hold = rhi::names_gpu_recovery(message);
    // a wait the backend gave up belongs to the hold when no other buffer failed
    const bool wait = message.starts_with("wait") && message.find(" abandoned: ") != std::string_view::npos;
    if (!hold && !wait) { if (message.starts_with("command buffer ")) gpu_faults_.fetch_add(1, std::memory_order_relaxed); return false; }
    if (!hold && (gpu_holds_.load(std::memory_order_relaxed) == 0 || gpu_faults_.load(std::memory_order_relaxed) != 0)) return false;
    if (hold) gpu_holds_.fetch_add(1, std::memory_order_relaxed);
    const std::lock_guard lock(pending_mutex_);
    pending_.push_back(Pending{core::Severity::Error, "rhi", std::string(message), true});
    platform::wake_events();
    return true;
}

void Session::log(core::Severity s, std::string_view subsystem, std::string_view message, bool engine_line) {
    core::profile_point(core::TraceKind::Log, message, subsystem, static_cast<std::int64_t>(s));
    if (platform::current_thread_id() != main_thread_) {
        const std::lock_guard lock(pending_mutex_);
        pending_.push_back(Pending{s, std::string(subsystem), std::string(message), false, engine_line});
        platform::wake_events();  // a waiting editor loop drains it in the next tick
        return;
    }
    append_console_line(s, subsystem, message, engine_line);
}

void Session::append_console_line(core::Severity s, std::string_view subsystem, std::string_view message, bool engine_line) {
    mirror(s, subsystem, message);
    if (engine_line && s == core::Severity::Info && subsystem == "debug") if (std::string line = debug::joined_line(message); !line.empty()) { count_client_line(std::move(line)); return; }
    ++console_revision_;
    // a loading wait tells the makers of an engine something, not a person who makes a game
    const bool said = !engine_line || (console_level(s) > 0 && !message.starts_with(core::kLoadWaitPrefix));
    if (said) ++said_revision_;
    if (!console_.empty()) { ConsoleEntry& last = console_.back(); if (last.severity == s && last.subsystem == subsystem && last.message == message) { ++last.count; last.last_ns = platform::wall_ns(); if (console_level(s) == 2 && console_view.selected != last.sequence) unread_error_ = last.sequence; return; } }
    ConsoleEntry e{s, std::string(subsystem), std::string(message), {}, 0, 1, ++console_sequence_, platform::wall_ns(), 0};
    e.last_ns = e.first_ns;
    for (const StackFrame& f : stack_frames(message)) if (std::string file = source_path(f.file); !file.empty()) { e.file = std::move(file); e.line = f.line; e.column = f.column; break; }
    if (console_level(s) == 2) unread_error_ = e.sequence;
    e.engine_line = engine_line;
    if (said) said_ = e.sequence;
    append_console(std::move(e));
}

void Session::append_console(ConsoleEntry e) {
    console_.push_back(std::move(e));
    if (console_.size() > 5000) console_.erase(console_.begin(), console_.begin() + 1000);
    if (on_event) on_event("console", core::json::Value(core::json::Object{}));
}

// Each kind of line of the attached clients is one row that counts; its new count shows once a second (tick).
void Session::count_client_line(std::string line) {
    if (line.starts_with(debug::kToolCall)) agent_quiet_ = 0;
    if (client_rows_.size() > 1000) client_rows_.clear();
    std::uint64_t& sequence = client_rows_[line];
    const auto row = std::lower_bound(console_.begin(), console_.end(), sequence, [](const ConsoleEntry& e, std::uint64_t at) { return e.sequence < at; });
    if (sequence != 0 && row != console_.end() && row->sequence == sequence) {
        ++row->count;
        row->last_ns = platform::wall_ns();
        client_rows_moved_ = true;
        return;
    }
    ConsoleEntry e{core::Severity::Info, "debug", std::move(line), {}, 0, 1, ++console_sequence_, platform::wall_ns(), 0};
    e.last_ns = e.first_ns;
    e.engine_line = e.one_row = true;
    sequence = e.sequence;
    ++console_revision_;
    append_console(std::move(e));
}

scripting::ScriptHost* Session::scripts() JAGE_LIFETIMEBOUND {
    if (world_ == nullptr || sim_ == nullptr || replay_ != nullptr) return nullptr;
    if (scripts_ == nullptr) {
        scripts_ = std::make_unique<scripting::ScriptHost>(*world_, *sim_);
    }
    return scripts_.get();
}

float Session::timer_due() const noexcept {
    float progress = !background_.empty() ? 0.25f : waiting_world_.empty() ? 1e9f : 1.0f;  // a progress row counts its seconds; tick looks for a world's pack
    if (pictures_due_) progress = std::min(progress, 0.05f);  // each tick looks whether their views are whole
    if (client_rows_moved_) progress = std::min(progress, static_cast<float>(std::max(0.0, 1.0 - client_rows_age_)));
    if (agent_working()) progress = std::min(progress, static_cast<float>(kAgentSeconds - agent_quiet_));
    if (std::ranges::any_of(started_editors_, [](const StartedEditor& e) { return !e.program.empty() && e.watch.listening(); })) progress = std::min(progress, 0.1f);
    if (!autosave_due() || playing() || stroke_held_) return progress;
    return std::min(progress, std::max(0.0f, autosave_quiet_seconds - since_edit_));
}

const ConsoleEntry* Session::last_said() const noexcept JAGE_LIFETIMEBOUND {
    const auto it = said_ == 0 ? console_.rend() : std::find_if(console_.rbegin(), console_.rend(), [&](const ConsoleEntry& e) { return e.sequence == said_; });
    return it == console_.rend() ? nullptr : &*it;
}

const ConsoleEntry* Session::unread_error() const noexcept JAGE_LIFETIMEBOUND {
    if (unread_error_ == 0) return nullptr;
    const auto it = std::find_if(console_.rbegin(), console_.rend(), [&](const ConsoleEntry& e) { return e.sequence == unread_error_; });
    return it != console_.rend() ? &*it : nullptr;
}

void Session::log_compile_error(std::string_view subsystem, std::string_view line) {
    const ConsoleEntry* shown = unread_error();
    if (shown == nullptr || !shown->of_compile) covered_error_ = shown == nullptr ? 0 : shown->sequence;
    log(core::Severity::Error, subsystem, line);
    if (!console_.empty()) console_.back().of_compile = true;
}

void Session::compiled_well() {
    if (const ConsoleEntry* shown = unread_error(); shown != nullptr && shown->of_compile) unread_error_ = std::exchange(covered_error_, std::uint64_t{0});
}

std::vector<Session::RunningWork> Session::running_work() const {
    std::vector<RunningWork> out;
    const std::vector<core::WorkState> works = core::running_work();
    constexpr double kShownAfter = 0.25;  // seconds of a small file step
    const auto brief = [this](std::string_view title, double seconds) { return files_small_ && title == files_title_ && seconds < kShownAfter; };
    for (const core::WorkState& w : works) if (!brief(w.title, w.seconds)) out.push_back({"work:" + std::to_string(w.id), w.title, w.step, w.done, w.total, w.cancellable, w.cancel_asked, w.seconds});
    if (operations_ != nullptr)
        for (platform::OperationState& o : operations_->list())
            if (o.stage == platform::OperationState::Stage::Running) out.push_back({"operation:" + std::to_string(o.id), std::move(o.title), std::move(o.step), o.done, o.total, o.cancellable, o.cancel_asked || o.stopping, o.seconds});
    for (BackgroundProgress& b : background()) {
        // file transactions and world checks already report progress and Cancel via core::Work
        if (b.key == "files" && brief(b.title, b.seconds)) continue;
        if (b.key == "files" && std::ranges::any_of(works, [&](const core::WorkState& w) { return w.title == b.title; })) continue;
        if (b.key.starts_with(kWorldCheckJob) && world_check_ != nullptr) continue;
        if (play_start_ != nullptr && (b.key == kCollidersJob || b.key.starts_with(kSoundsJob) || b.key.starts_with(kTextsJob) || b.key.starts_with(kCodeJob))) continue;
        out.push_back({"background:" + b.key, std::move(b.title), {}, 0, 0, false, false, b.seconds});
    }
    std::stable_sort(out.begin(), out.end(), [](const RunningWork& a, const RunningWork& b) { return a.seconds < b.seconds; });
    return out;
}

bool Session::cancel_work(std::string_view id, std::string& error) {
    const std::size_t colon = id.find(':');
    const std::string_view kind = id.substr(0, colon), name = colon == std::string_view::npos ? std::string_view{} : id.substr(colon + 1);
    const std::uint64_t number = std::strtoull(std::string(name).c_str(), nullptr, 10);
    if (kind == "work" && core::cancel_work(number)) return true;
    if (kind == "operation" && operations_ != nullptr && operations_->cancel(number)) { touch("operations"); return true; }
    error = std::string(id) + " does not run, or cannot be cancelled any more";
    return false;
}

platform::Operations& Session::operations() {
    if (operations_ == nullptr) {
        operations_ = std::make_unique<platform::Operations>();
        operations_->set_lock_folder_resolver([] { return platform::join(build::export_home(), "locks"); });
        operations_->log = [this](core::Severity severity, std::string_view group, std::string_view line) { log(severity, group, line); };
    }
    return *operations_;
}

void Session::after_operation(std::uint64_t id, OperationEnded ended) { operation_ends_.push_back(OperationEnd{id, std::move(ended), CallerMarks::current()}); }

void Session::finish_operations() {
    if (operations_ == nullptr) return;
    for (std::size_t i = 0; i < operation_ends_.size();) {
        platform::OperationState o;
        const bool known = operations_->find(operation_ends_[i].id, o);
        if (known && o.stage == platform::OperationState::Stage::Running) { ++i; continue; }
        const OperationEnd end = std::move(operation_ends_[i]);
        operation_ends_.erase(operation_ends_.begin() + static_cast<std::ptrdiff_t>(i));
        if (known && !end.caller) note_missing_part(o);  // a client has the error, the question is for a person
        if (!known || !end.ended) continue;
        const CallerMarksScope as_starter(end.caller);
        end.ended(*this, o);
    }
}

bool Session::tool_program(std::string& program, std::string& error) const {
    if (!jage_program.empty()) { program = jage_program; return true; }
    program = platform::executable_path();
    std::string_view name = platform::file_name(program);
    if (name.ends_with(".exe")) name.remove_suffix(4);
    if (name == core::program_name()) return true;
    error = "this command runs jage as a child (jage package, Play's jage script build), and this process (" + program + ") is no jage: this session found no jage program to start";
    return false;
}

void Session::reload_packages() {
    ++packages_revision_;
    if (project_ == nullptr) return;
    if (assets_ == nullptr) {
        assets_ = std::make_unique<assets::Database>(project_->resolved_root());
        index_retry_ns_ = index_pause_ns_ = 0;
        if (!assets_->open()) {
            package_refusal_ = assets_->package_refusal();
            assets_.reset();
            log(core::Severity::Warning, "assets", "asset database did not open");
            touch("packages");
            return;
        }
        assets_->begin_use(use_kind());
        (void)assets_->hold_owner();
    } else {
        const auto hold = asset_lock();
        if (!assets_->mount_packages()) {
            package_refusal_ = assets_->package_refusal();
            log(core::Severity::Warning, "packages", "the packages do not read: " + package_refusal_);
            touch("packages");
            return;
        }
    }
    package_refusal_.clear();
    if (rescans_beside()) {
        scan_beside([](Session& s, const AssetScan& r) { if (!r.error.empty()) s.log(core::Severity::Warning, "assets", "the scan after the change of the packages: " + r.error); });
    } else {
        const auto hold = asset_lock();
        const bool started = jobs::started();
        if (!started) jobs::start();
        assets_->scan();
        if (!assets_->save()) log(core::Severity::Warning, "assets", "the asset manifest or index of " + project_folder() + " was not written");
        if (!started) jobs::stop();
    }
    touch("assets");
    touch("packages");
    if (project_code_open()) build_package_code();
}

void Session::build_package_code() {
    // the game's C# takes the new packages: built off the UI thread, as the Tools menu builds
    const std::string source = platform::join(project_folder(), "source");
    std::vector<platform::FileInfo> files;
    std::string why;
    // a linked folder the caller may not read counts as code, and so does one that is not read to its end: the build then names it
    const bool csharp = !platform::confinement_admits_read(source, why) || !platform::list_if_there(source, files) ||
                        std::any_of(files.begin(), files.end(), [](const platform::FileInfo& f) { return !f.directory && f.name.ends_with(".csproj"); });
    if (!frame_loop || !csharp) return;
    if (background_running("package-code")) {
        // one build follows for everyone who asked, held as an MCP call when one of them was
        if (!package_code_pending_ || !package_code_caller_) package_code_caller_ = CallerMarks::current();
        package_code_pending_ = true;
        return;
    }
    package_code_pending_ = false;
    struct Outcome { bool ok = false; std::string error; };
    auto outcome = std::make_shared<Outcome>();
    scripting::CodeBuild build;
    build.project = project_folder();
    build.debug = debug_code;
    std::string error;
    const bool started = start_background(
        "package-code", "Building the project's C# with its packages",
        [outcome, build] { scripting::CodeResult r; outcome->ok = scripting::build_project_code(build, r, outcome->error); },
        [outcome, project = build.project](Session& s) {
            if (!outcome->ok) s.log(core::Severity::Error, "script", outcome->error);
            else {
                s.log(core::Severity::Info, "script", "the project's C# built with its packages");
                if (s.project_folder() == project) s.refresh_edit_schemas_beside_frame();
            }
            if (!s.package_code_pending_ || s.project_folder() != project) return;
            const CallerMarksScope as_asked(s.package_code_caller_);
            s.build_package_code();
        }, error);
    if (!started) log(core::Severity::Warning, "script", error);
}

bool Session::publish_assets(std::uint64_t& seen) {
    if (seen == assets_revision_) return false;
    if (!in_window() || assets_ == nullptr) {
        seen = assets_written_ = assets_revision_;
        const auto lock = asset_lock();
        assets_unwritten_ = assets_ != nullptr && !assets_->save();
        if (assets_unwritten_) log(core::Severity::Warning, "assets", "the asset manifest or index was not written");
        return true;
    }
    // a frame waits for no disk: the files are written beside it, and the readers follow when they are there
    if (assets_written_ != assets_revision_ && !writing_assets()) {
        std::function<bool()> save;
        { const auto lock = asset_lock(); save = assets_->saver(); }
        const auto saved = std::make_shared<bool>(false);
        std::string error;
        const auto ended = [saved, revision = assets_revision_, project = project_revision_](Session& s) {
            if (s.project_revision_ == project) s.assets_written_ = revision;
            s.assets_unwritten_ = !*saved;
            if (!*saved) s.log(core::Severity::Warning, "assets", "the asset manifest or index was not written");
        };
        const auto gone = note_database_job();
        if (!start_background("asset-index", "Writing the asset index", [save, saved, gone] { *saved = save(); gone->store(true, std::memory_order_release); }, ended, error)) {
            gone->store(true, std::memory_order_release);
            log(core::Severity::Warning, "assets", error + "; the asset index is written on the frame");
            *saved = save();
            ended(*this);
        }
    }
    if (seen == assets_written_ || assets_written_ == ~std::uint64_t{0}) return false;
    seen = assets_written_;
    return true;
}

// The play's collider meshes once read: the editor's database reads what the job's own missed, and all of them after an index that was `behind`.
void Session::bind_play_colliders(std::uint64_t play, std::string_view document, std::vector<physics::ColliderMesh>& meshes, bool behind) {
    if (!playing() || play != plays_ || assets_ == nullptr) return;
    if (behind) for (physics::ColliderMesh& m : meshes) m.read = false;
    if (std::any_of(meshes.begin(), meshes.end(), [](const physics::ColliderMesh& m) { return !m.read; })) {
        const auto lock = asset_lock();
        physics::read_collider_meshes(*assets_, document, meshes);
    }
    std::set<std::uint64_t> bound;
    std::vector<std::string> mesh_issues;
    (void)physics::bind_collider_meshes(meshes, bound, mesh_issues);
    for (const std::string& i : mesh_issues) log(core::Severity::Warning, "play", i);
}

bool Session::colliders_loading() const { return background_running(kCollidersJob); }

bool Session::sounds_loading() const { return background_running(play_job(kSoundsJob)); }
bool Session::code_preparing() const { return background_running(play_job(kCodeJob)); }
bool Session::texts_loading() const { return background_running(play_job(kTextsJob)); }

// The services answer from the editor's database; in a window the project's terms and fonts are read off the frame before the game's code runs.
void Session::read_play_texts() {
    if (!in_window()) { scripting::bindings::bind_assets(assets_.get()); return; }
    read_texts_beside(scripting::bindings::bind_assets_beside(assets_.get()), play_job(kTextsJob));
}

void Session::bind_script_assets() {
    if (!in_window()) scripting::bindings::bind_assets(assets_.get());
    else read_view_texts(scripting::bindings::bind_assets_beside(assets_.get()));
}

void Session::read_view_texts(std::shared_ptr<scripting::bindings::ProjectTexts> texts) {
    static std::uint64_t reads = 0;
    view_texts_ = "view-texts-" + std::to_string(++reads);  // one of a project or a view that went may still run
    read_texts_beside(std::move(texts), view_texts_);
}

void Session::read_texts_beside(std::shared_ptr<scripting::bindings::ProjectTexts> texts, std::string_view job) {
    std::string error;
    const auto take = [texts](Session& s) { scripting::bindings::take_project_texts(texts); ++s.texts_revision_; };
    if (start_background(job, "Reading the game's texts and fonts", [texts] { scripting::bindings::read_project_texts(*texts); }, take, error)) return;
    log(core::Severity::Warning, "play", error);
    scripting::bindings::read_project_texts(*texts);
    take(*this);
}

// The sound documents of the project and the clips they name, for the play that starts.
void Session::read_play_sounds() {
    const auto define = [](Session& s, const audio::ProjectAudio& read) {
        std::vector<std::string> issues;
        (void)audio::define_project_audio(read, issues);
        for (const std::string& i : issues) s.log(core::Severity::Warning, "audio", i);
    };
    const audio::ClipPolicy clips = audio::engine().desc().clips;
    if (in_window()) {
        auto read = std::make_shared<audio::ProjectAudio>();
        std::string error;
        if (start_background(play_job(kSoundsJob), "Reading the game's sounds", [read, clips, folder = project_folder()] { *read = audio::read_project_audio(folder, clips); },
                             [read, define, play = plays_](Session& s) { if (s.playing() && s.plays_ == play) define(s, *read); }, error)) return;
        log(core::Severity::Warning, "audio", error);
    }
    define(*this, audio::read_project_audio(project_->folder(), clips));
}

namespace {
struct CodePrepare {
    std::vector<std::string> assemblies;
    std::string folder;
    bool named = false;
    scripting::AssemblyStep step = scripting::AssemblyStep::Read;
    player::NamedCode code;
    void each(scripting::AssemblyStep s) const { for (const std::string& a : assemblies) (void)scripting::prepare_assembly(a, s); }
    static void run(void* self) {
        auto& p = *static_cast<CodePrepare*>(self);
        if (p.named && p.step == scripting::AssemblyStep::Read) p.code = player::read_named_code(p.folder);
        p.each(p.step);
    }
    // the compiler of the managed code asks for a deep stack
    void run_deep() { if (!platform::run_on_thread_with_stack(platform::kJobWorkerStackBytes, &CodePrepare::run, this)) run(this); }
};
constexpr const char* kPreparing = "Preparing the game's code";
}  // namespace

// What the load of the game's code does besides the game's own entry: read and compiled on jobs of this play, the module initialisers between them.
void Session::prepare_play_code(std::vector<std::string> assemblies, bool named) {
    auto prepare = std::make_shared<CodePrepare>();
    prepare->assemblies = std::move(assemblies);
    prepare->folder = project_folder();
    prepare->named = named;
    std::string error;
    const auto over = [play = plays_](Session& s) {
        if (s.playing() && s.plays_ == play) return false;
        if (!s.code_preparing() && s.play_load_.empty()) scripting::forget_prepared_assemblies();  // a later play takes what it still waits for
        return true;
    };
    const auto compiled = [over](Session& s) { (void)over(s); };
    const auto enter = [prepare, over, compiled](Session& s) {
        if (over(s)) return;
        prepare->each(scripting::AssemblyStep::EnterModules);
        prepare->step = scripting::AssemblyStep::Compile;
        std::string e;
        if (!s.start_background(s.play_job(kCodeJob), kPreparing, [prepare] { prepare->run_deep(); }, compiled, e)) s.log(core::Severity::Warning, "play", e);
    };
    if (start_background(play_job(kCodeJob), kPreparing, [prepare] { prepare->run_deep(); }, [prepare, over, enter](Session& s) {
            if (over(s)) return;
            if (prepare->named) player::set_named_code(prepare->code);
            if (s.game_code_leaves()) s.play_enter_ = enter;
            else enter(s);
        }, error)) return;
    log(core::Severity::Warning, "play", error);
    if (named) player::set_named_code(project_->folder());
}

void Session::tick(float dt) {
    JAGE_PROFILE_ZONE("editor.session", "editor");
    step_closed_streams();
    for (const SessionHook& h : session_hook_registry.all()) if (h.tick != nullptr) h.tick(*this);
    tick_sequence_preview(*this, dt);
    end_cancelled_world();
    open_what_waited();
    step_started_editors();
    if (!playing()) look_at_types();
    watch_scripts();
    if (new_script_) compile_new_scripts();
    if (agent_working()) agent_quiet_ += static_cast<double>(dt);
    if (client_rows_age_ += static_cast<double>(dt); client_rows_moved_ && client_rows_age_ >= 1) { client_rows_moved_ = false; client_rows_age_ = 0; ++console_revision_; }
    if (!waiting_world_.empty() && (waited_ += dt) >= 1 && !playing()) {
        waited_ = 0;
        if (project_ == nullptr || world_editing_ != nullptr) waiting_world_.clear();
        else if (!streaming::pack_running(*project_, waiting_world_)) {
            const CallerMarksScope as_asked(waiting_world_caller_);
            open_world_here(std::string(waiting_world_));
        }
    }
    {
        std::vector<Pending> queued;
        {
            const std::lock_guard lock(pending_mutex_);
            queued.swap(pending_);
        }
        for (const Pending& q : queued) { if (q.file_only) mirror(q.severity, q.subsystem, q.message); else append_console_line(q.severity, q.subsystem, q.message, q.engine_line); }
    }
    // the tick before this one is the frame that waited for the GPU
    const std::int64_t now_ns = platform::monotonic_ns();
    const std::int64_t waited_s = ticked_ns_ != 0 ? (now_ns - ticked_ns_ + 500'000'000) / 1'000'000'000 : 0;
    ticked_ns_ = now_ns;
    if (gpu_holds_.exchange(0, std::memory_order_relaxed) != 0) {
        gpu_faults_.store(0, std::memory_order_relaxed);
        ++gpu_hold_revision_;
        log(core::Severity::Warning, "editor", "the graphics card was held by other work" + (waited_s >= 1 ? " for " + std::to_string(waited_s) + " s" : std::string()) + ", the view continues");
    }
    if (!tick_play_start()) return;
    unload_kept_code();
    poll_background(false);
    if (in_window()) if (auto late = scripting::bindings::late_project_fonts()) read_view_texts(std::move(late));
    step_held_prefabs();
    step_derived_use();
    step_changed_effects();
    pictures_due_ = take_due_pictures(*this);
    step_asset_scan();
    step_asset_pass();
    run_steps(false);
    if (operations_ != nullptr && operations_->poll()) touch("operations");
    finish_operations();
    StateMarksScope as_player(playing() || net_opening_ != nullptr ? play_caller_ : CallerMarks{}, playing());  // the frames of a play an MCP call started serve that call
    if (step_networked_opening()) return;
    // the game's code needs its sounds, its texts and the first step the colliders: play holds, the editor's frames go on
    if (playing() && colliders_loading()) { (void)start_step("reading the colliders"); return; }
    if (playing() && sounds_loading()) { (void)start_step("reading the sounds"); return; }
    if (playing() && texts_loading()) { (void)start_step("reading the texts and fonts"); return; }
    if (playing() && play_code_waits()) {
        if (code_preparing()) { (void)start_step("preparing the game's code"); return; }
        if (game_code_leaves()) { (void)start_step(kCodeLeavesStep); return; }
        play_start_held_ = false;
        view_event(ViewEvent::PlayCode);
        if (!playing() || play_start_held_) return;
        if (!start_step("starting the game's code")) return;
        load_play_code();
    }
    if (world_ != nullptr && !begin_waiting_run()) return;
    if (scripts_ != nullptr) {
        // the runtime attaches with the first assembly, which may come after play started
        if (!play_gc_begun_ && scripting::managed_attached()) play_gc_begun_ = scripting::managed_control(JAGE_CONTROL_PLAY_BEGIN) == 0;
        std::string error;
        if (scripts_->poll(&error) == 0 && !error.empty()) log(core::Severity::Error, "script", error);
    }
    drop_unused_reads();
    if (playing()) {
        play_start_held_ = view_start_held_ = false;
        play_hosted_ = play_hosted_ || game_hosted;
        quality_opened();
        view_event(ViewEvent::PlayStep);
        if (!playing()) return;
        if (play_start_held_ && play_start_cancels() && play_start_step() == kFirstPicture) {  // the picture of a view changed later stops no clock
            // the first step may have started the game's music: it waits for the picture too
            if (net_play_ == nullptr && !std::exchange(audio_held_, true)) {
                audio_paused_before_ = audio::engine().paused();
                audio::engine().set_paused(true);
            }
            return;
        }
        const sim::Simulation* clock = simulation();
        const bool draws_on = clock != nullptr && clock->held();  // the game's frames run while the world comes in, for its own loading screen
        if (play_start_held_ && (play_ground_ || (play_start_ != nullptr && play_waits_ && !draws_on))) return;
        if (play_waits_ && !draws_on) {
            if (!start_step("running the game's first step")) return;
            play_waits_ = false;
        if (trace_begin_ >= 0 && trace_picture_ < 0 && !play_waits_) {
            trace_picture_ = core::now();
            if (trace_wait_ >= 0) core::profile_point(core::TraceKind::Step, "Wait for the world around the start", "Streaming", 0, trace_wait_, trace_picture_);
        }
        }
        // the ground around the start is there now, and nothing has moved yet
        if (const std::optional<PlayStart> from = std::exchange(play_ground_, std::nullopt); from && world_ != nullptr && !ground_play_start(*world_, *from)) {
            constexpr std::string_view kAir = "No ground below or above the view: the game starts in the air";
            note_in_view(std::string(kAir));
            log(core::Severity::Warning, "editor", kAir);
        }
    }
    const auto frame_ns = static_cast<std::int64_t>(static_cast<double>(dt) * 1e9);
    const auto end_unseen_start = [this] {  // a hidden Game View draws no picture: the start ends without it
        if (play_start_ == nullptr || play_waits_ || view_start_held_ || (play_start_held_ && play_start_step() == kFirstPicture)) return;
        (void)start_step(kFirstPicture);
        if (play_start_->ticks > 10) end_play_start();
    };
    if (playing()) view_event(ViewEvent::PlayFrame);
    if (net_play_ != nullptr) {
        // networked play: the shared clock runs every world, and none while the viewed world's ground loads; a single step is one tick
        const bool ground_loads = net_play_->simulation().held();
        if (step_once_ && !ground_loads) {
            net_play_->step();
            step_once_ = false;
            ++play_frames_;
        } else if (!net_play_->paused && !ground_loads) {
            net_play_->frame(frame_ns);
            ++play_frames_;
        }
        if (!ground_loads) end_unseen_start();  // a view changed during the start opens its world first
    } else if (playing()) {
        // a single step runs one base step; otherwise the frame drives the clock (paused: presentation only)
        sim::Simulation* clock = simulation();
        game_frame_.begin(scripts_.get(), replay_ == nullptr ? clock : nullptr);
        std::int64_t audio_ns = frame_ns;
        bool held = false;
        if (step_once_ && !clock->held()) {  // without the ground around it the game takes its step once that is in
            (void)clock->step_once();
            audio_ns = sim::nth_frame_ns(clock->step(), clock->clock().base_hz);
            clock->present(0, 1.0);
            stepped_ = true;
            step_once_ = false;
            ++play_frames_;
        } else if (paused() && stepped_) {
            clock->present(frame_ns, 1.0);
            held = true;
            audio_ns = 0;
        } else {
            stepped_ = false;
            const bool was_paused = paused();
            last_frame_ = clock->frame(frame_ns);
            if (!was_paused) ++play_frames_;
            held = was_paused;
            if (held) audio_ns = 0;
        }
        // after the first step (Start has run): a game without a screen camera says so once, as the player does
        if (!play_camera_checked_ && world_ != nullptr && clock->step() > 0) {
            play_camera_checked_ = true;
            if (renderer::screen_cameras(*world_) == 0) log(core::Severity::Warning, "play", renderer::no_screen_camera_message(active() != nullptr ? "scene " + active()->name : std::string("the scene")));
        }
        game_frame_.services(dt, held ? 0.0 : static_cast<double>(audio_ns) / 1e9);
        if (world_ != nullptr) {
            // the pause holds the game's sound as well; a single step plays the step's time
            if (held != audio_held_) {
                if (held) audio_paused_before_ = audio::engine().paused();
                audio::engine().set_paused(held || audio_paused_before_);
                audio_held_ = held;
            }
            // a game that joined its own server is seen and heard in the client's world
            ecs::World& shown = player::shown_world(*world_, game_frame_.heard());
            if (&shown != world_.get()) sim::compose_frame(shown);
            game_frame_.follow(shown, project_->folder());
            audio::ListenerPose listener;
            const auto frame = scripting::bindings::presented_frame(shown);
            if (frame.view) {
                renderer::ExtractedCamera played_camera;
                for (const auto& entry : renderer::cameras_in_render_order(shown)) {
                    if (entry.camera.target_texture.id != 0) continue;
                    played_camera.entity = entry.entity.id();
                    played_camera.world = scene::world_of(shown, entry.entity);
                    played_camera.camera = entry.camera;
                    if (const auto* grid = shown.get_read<scene::Camera2D>(entry.entity))
                        (void)renderer::fit_camera_2d(*grid, grid->reference_width, grid->reference_height, played_camera.camera, played_camera.world);
                    played_camera.valid = true;
                }
                const auto view = frame.view(shown, played_camera,
                                             played_camera.camera.aspect > 0 ? played_camera.camera.aspect : 16.0f / 9.0f,
                                             true, false);
                renderer::apply_view_2d(shown, played_camera, view);
                if (played_camera.valid) {
                    const auto position = played_camera.world.transform_point({0, 0, 0});
                    animation::set_viewer(position);
                    if (view.listener_camera) listener = {&shown, position, renderer::rotation_of(played_camera.world), view.cut};
                }
            }
            audio::host_frame(static_cast<double>(audio_ns) / 1e9, listener.world ? &listener : nullptr);
        }
        game_frame_.end(scripts_.get(), dt);
        end_unseen_start();
        // Application.Quit in play mode ends play mode
        int code = 0;
        if (scripting::bindings::quit_requested(code)) { log(core::Severity::Info, "play", "the game quit with code " + std::to_string(code)); stop(); return; }
    }
    if (!playing()) as_player.end();
    if (!playing()) autosave_step(dt);
    if (!playing()) audition_frame(*this, static_cast<double>(dt));
}

std::string Session::preferences_file() const { return project_ != nullptr ? preferences_file(*project_) : std::string(); }

std::string Session::preferences_file(const scene::Project& project) {
    const std::string dir = platform::join(platform::engine_data_directory(), "projects");
    return platform::join(dir, stable_hex(core::fnv1a64(platform::absolute_path(project.folder()))) + ".json");  // "." names another project in every folder
}

std::string Session::shown_scene() const {
    if (playing()) return !play_streamed_.empty() ? play_streamed_ : play_doc_ != nullptr ? std::string(play_doc_->name()) : std::string();
    return world_editing_ != nullptr && in_edited_world(active_) ? world_editing_->world : active_;
}

renderer::MeteredExposure Session::known_exposure(ExposedView view) const {
    const auto known = known_exposures_.find(shown_scene());
    return known != known_exposures_.end() ? known->second[static_cast<std::size_t>(view)] : renderer::MeteredExposure{};
}

void Session::note_exposure(ExposedView view, const renderer::MeteredExposure& metered) {
    if (!metered.valid || playing()) return;
    if (const std::string scene = shown_scene(); !scene.empty()) known_exposures_[scene][static_cast<std::size_t>(view)] = metered;
}

namespace {
constexpr const char* kExposedViewNames[] = {"scene", "game"};

core::json::Value exposure_json(const renderer::MeteredExposure& e) {
    core::json::Array n;
    for (const double x : {e.ev100, e.position[0], e.position[1], e.position[2], static_cast<double>(e.forward[0]), static_cast<double>(e.forward[1]), static_cast<double>(e.forward[2])}) n.emplace_back(x);
    return core::json::Value(std::move(n));
}

renderer::MeteredExposure exposure_from(const core::json::Value* v) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 7) return {};
    double n[7] = {};
    for (std::size_t i = 0; i < 7; ++i) {
        const core::json::Value& x = v->as_array()[i];
        if (!x.is_number() || !std::isfinite(x.as_double())) return {};
        n[i] = x.as_double();
    }
    if (std::fabs(n[0]) > 40) return {};
    return {n[0], {n[1], n[2], n[3]}, {static_cast<float>(n[4]), static_cast<float>(n[5]), static_cast<float>(n[6])}, true};
}
}  // namespace

namespace {
constexpr std::string_view kPreferencesJob = "preferences";
bool write_preferences(const std::string& file, const std::string& text, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Preferences, platform::join(platform::engine_data_directory(), "projects"), platform::EngineFolderOnly{});
    if (platform::create_directories(std::string(platform::parent_path(file))) && platform::write_text(file, text)) return true;
    error = "cannot write " + file;
    return false;
}
}  // namespace

bool Session::save_preferences(std::string& error) {
    finish_background_job(kPreferencesJob);  // its text is the older one
    const std::string file = preferences_file();
    return file.empty() || write_preferences(file, preferences_text(), error);
}

// The text is taken now and written beside the frames of a window.
void Session::save_preferences_beside() {
    const auto written = std::make_shared<std::string>();
    std::string error;
    if (!frame_loop || !watch_in_background || project_ == nullptr) { if (!save_preferences(error)) log(core::Severity::Warning, "editor", error); return; }
    finish_background_job(kPreferencesJob);
    const auto work = [file = preferences_file(), text = preferences_text(), written] { (void)write_preferences(file, text, *written); };
    const auto end = [written](Session& s) { if (!written->empty()) s.log(core::Severity::Warning, "editor", *written); };
    if (!start_background(kPreferencesJob, "", work, end, error)) { work(); end(*this); }
}

std::string Session::preferences_text() {
    core::json::Object o;
    o.emplace_back("project", core::json::Value(platform::absolute_path(project_->folder())));
    const auto& off = editor_code(*this).disabled;
    if (!off.empty()) o.emplace_back("extensions_off", core::json::Value(off));
    o.emplace_back("name", core::json::Value(std::string(project_->name())));
    if (const std::string id = folder_identity(std::string(project_->folder())); !id.empty()) o.emplace_back("folder_id", core::json::Value(id));
    // a streamed world reopens through world.open around its camera, never as raw chunk documents
    core::json::Array open;
    for (const auto& d : documents_) if (!in_edited_world(d->name)) open.emplace_back(d->name);
    o.emplace_back("open", core::json::Value(std::move(open)));
    o.emplace_back("active", core::json::Value(in_edited_world(active_) ? std::string() : active_));
    if (world_editing_ != nullptr) o.emplace_back("world", core::json::Value(world_editing_->world));
    else if (!reopen_world && !stored_world_.empty()) o.emplace_back("world", core::json::Value(stored_world_));
    core::json::Array sel;
    if (OpenDocument* d = active()) for (const scene::LocalId id : selection_) if (const scene::Entity* e = d->doc->find(id)) sel.emplace_back(stable_hex(e->stable));
    o.emplace_back("selection", core::json::Value(std::move(sel)));
    const auto camera_json = [](const Camera& c) {
        core::json::Object cam;
        for (const auto& [k, v] : {std::pair<const char*, float>{"x", c.x}, {"y", c.y}, {"z", c.z}, {"yaw", c.yaw}, {"pitch", c.pitch}, {"fov", c.fov}, {"focus", c.focus}, {"ev100", c.ev100}}) cam.emplace_back(k, core::json::Value(static_cast<double>(v)));
        cam.emplace_back("orthographic", core::json::Value(c.orthographic));
        cam.emplace_back("ortho_size", core::json::Value(static_cast<double>(c.ortho_size)));
        cam.emplace_back("mode_2d", core::json::Value(c.mode_2d));
        if (c.saved_3d.valid) {
            core::json::Object saved;
            for (const auto& [k, v] : {std::pair<const char*, float>{"x", c.saved_3d.x}, {"y", c.saved_3d.y}, {"z", c.saved_3d.z}, {"yaw", c.saved_3d.yaw}, {"pitch", c.saved_3d.pitch}, {"fov", c.saved_3d.fov}, {"focus", c.saved_3d.focus}, {"ortho_size", c.saved_3d.ortho_size}}) saved.emplace_back(k, core::json::Value(static_cast<double>(v)));
            saved.emplace_back("orthographic", core::json::Value(c.saved_3d.orthographic));
            if (!c.saved_3d.tool.empty()) saved.emplace_back("tool", core::json::Value(c.saved_3d.tool));
            cam.emplace_back("saved_3d", core::json::Value(std::move(saved)));
        }
        cam.emplace_back("exposure", core::json::Value(std::string(kExposureChoiceNames[static_cast<std::size_t>(c.exposure)])));
        cam.emplace_back("post", core::json::Value(std::string(kPostChoiceNames[static_cast<std::size_t>(c.post)])));
        return core::json::Value(std::move(cam));
    };
    o.emplace_back("camera", camera_json(camera));
    core::json::Object cameras;
    for (const auto& d : documents_) if (!in_edited_world(d->name)) cameras.emplace_back(d->name, camera_json(d->name == active_ ? camera : d->camera));
    o.emplace_back("cameras", core::json::Value(std::move(cameras)));
    core::json::Object exposures;
    for (const auto& [name, known] : known_exposures_) {
        core::json::Object views;
        for (std::size_t i = 0; i < known.size(); ++i) if (known[i].valid) views.emplace_back(kExposedViewNames[i], exposure_json(known[i]));
        if (!views.empty() && project_->document(name) != nullptr) exposures.emplace_back(name, core::json::Value(std::move(views)));
    }
    o.emplace_back("exposures", core::json::Value(std::move(exposures)));
    o.emplace_back("layout", layout.is_null() ? core::json::Value(core::json::Object{}) : layout);
    o.emplace_back("console", core::json::Value(core::json::Object{{"info", core::json::Value(console_view.info)}, {"warning", core::json::Value(console_view.warning)}, {"error", core::json::Value(console_view.error)},
                                                                    {"collapse", core::json::Value(console_view.collapse)}, {"clear_on_play", core::json::Value(console_view.clear_on_play)}}));
    core::json::Object tools;
    tools.emplace_back("tool", core::json::Value(tool));
    tools.emplace_back("pivot", core::json::Value(pivot_center ? "center" : "pivot"));
    tools.emplace_back("space", core::json::Value(space_local ? "local" : "global"));
    tools.emplace_back("snap", core::json::Value(snap.enabled));
    tools.emplace_back("snap_move", core::json::Value(static_cast<double>(snap.move)));
    tools.emplace_back("snap_rotate", core::json::Value(static_cast<double>(snap.rotate)));
    tools.emplace_back("snap_scale", core::json::Value(static_cast<double>(snap.scale)));
    tools.emplace_back("snap_world", core::json::Value(snap.world));
    tools.emplace_back("snap_surface", core::json::Value(snap.surface));
    tools.emplace_back("snap_align", core::json::Value(snap.align));
    tools.emplace_back("snap_pixel", core::json::Value(snap.pixel));
    tools.emplace_back("snap_cell", core::json::Value(snap.cell));
    tools.emplace_back("snap_neighbour", core::json::Value(snap.neighbour));
    tools.emplace_back("game_pixels", core::json::Value(view_game_pixels));
    tools.emplace_back("game_pixels_preset", core::json::Value(view_game_pixels_preset));
    tools.emplace_back("helpers", helpers_to_json(helpers));
    tools.emplace_back("overlays", core::json::Value(overlays));
    core::json::Object okinds;
    okinds.emplace_back("tiles", core::json::Value(view_overlays.tiles));
    okinds.emplace_back("lights_2d", core::json::Value(view_overlays.lights_2d));
    okinds.emplace_back("occluders_2d", core::json::Value(view_overlays.occluders_2d));
    okinds.emplace_back("camera_2d", core::json::Value(view_overlays.camera_2d));
    okinds.emplace_back("colliders_2d", core::json::Value(view_overlays.colliders_2d));
    tools.emplace_back("overlay_kinds", core::json::Value(std::move(okinds)));
    tools.emplace_back("component_icons", core::json::Value(component_icons));
    tools.emplace_back("camera_preview", core::json::Value(camera_preview));
    tools.emplace_back("scale", core::json::Value(static_cast<std::int64_t>(view_scale)));
    tools.emplace_back("record_play_starts", core::json::Value(record_play_starts));
    tools.emplace_back("debug_code", core::json::Value(debug_code));
    tools.emplace_back("frame_time", core::json::Value(view_frame_time));
    tools.emplace_back("animate", core::json::Value(view_animate));
    tools.emplace_back("light", core::json::Value(view_neutral ? "neutral" : "game"));
    if (view_neutral_light != NeutralLight{}) { tools.emplace_back("light_turn", core::json::Value(static_cast<double>(view_neutral_light.turn))); tools.emplace_back("light_height", core::json::Value(static_cast<double>(view_neutral_light.height))); }
    if (view_look.kept) tools.emplace_back("look", view_look_to_json(view_look));
    tools.emplace_back("edit_systems", core::json::Value(edit_systems_on));
    core::json::Array systems_off;
    for (const std::string& name : edit_systems_off) systems_off.emplace_back(name);
    tools.emplace_back("edit_systems_off", core::json::Value(std::move(systems_off)));
    tools.emplace_back("draw_mode", core::json::Value(draw_mode));
    const UserPreferences& defaults = user_preferences(*this);
    if (fly_speed_set && (!defaults.fly_speed_chosen || defaults.fly_speed != fly_speed))
        tools.emplace_back("set_fly_speed", core::json::Value(static_cast<double>(fly_speed)));
    tools.emplace_back("fly_hint_done", core::json::Value(fly_hint_done));
    o.emplace_back("scene_tools", core::json::Value(std::move(tools)));
    if (const ObjectBrush* brush = find_object_brush(const_cast<Session&>(*this))) o.emplace_back("paint", brush->kept());
    core::json::Array folded;
    for (const std::string& f : folded_components) folded.emplace_back(f);
    o.emplace_back("folded", core::json::Value(std::move(folded)));
    core::json::Object tabs;
    for (const auto& [key, tab] : inspector_tabs) tabs.emplace_back(key, core::json::Value(tab));
    o.emplace_back("inspector_tabs", core::json::Value(std::move(tabs)));
    core::json::Object windows;
    for (const auto& [type, value] : inspector_window_values) windows.emplace_back(type, value);
    o.emplace_back("inspector_windows", core::json::Value(std::move(windows)));
    if (!animation_graph_view.is_null()) o.emplace_back("animation_graph", animation_graph_view);
    for (const auto& [key, marks] : {std::pair<const char*, const std::set<std::uint64_t>*>{"hidden", &edit_marks.hidden}, {"locked", &edit_marks.locked}}) {
        core::json::Array list;
        for (const std::uint64_t stable : *marks) list.emplace_back(stable_hex(stable));
        o.emplace_back(key, core::json::Value(std::move(list)));
    }
    core::json::Array slots;
    for (const auto& [at, side] : edit_marks.slots) slots.emplace_back(core::json::Object{{"object", core::json::Value(stable_hex(at.stable))}, {"slot", core::json::Value(static_cast<std::int64_t>(at.slot))}, {"by", core::json::Value(side)}});
    if (!slots.empty()) o.emplace_back("hidden_slots", core::json::Value(std::move(slots)));
    std::map<std::string, core::json::Array> hidden_by;
    for (const auto& [stable, side] : edit_marks.hidden_by) hidden_by[side].emplace_back(stable_hex(stable));
    core::json::Object sides;
    for (auto& [side, list] : hidden_by) sides.emplace_back(side, core::json::Value(std::move(list)));
    if (!sides.empty()) o.emplace_back("hidden_by", core::json::Value(std::move(sides)));
    core::json::Array recent;
    for (const core::json::Value& r : recent_commands) recent.push_back(r);
    o.emplace_back("recent_commands", core::json::Value(std::move(recent)));
    if (!template_id.empty()) o.emplace_back("template", core::json::Value(template_id));
    if (build_and_run.type() == core::json::Type::Object) o.emplace_back("build_and_run", build_and_run);
    if (game_view.type() == core::json::Type::Object) o.emplace_back("game_view", game_view);
    if (project_window.type() == core::json::Type::Object) o.emplace_back("project_window", project_window);
    return core::json::write(core::json::Value(std::move(o))) + "\n";
}

bool Session::load_preferences() {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Preferences, platform::join(platform::engine_data_directory(), "projects"), platform::EngineFolderOnly{});
    record_play_starts = true;
    debug_code = false;
    stored_world_.clear();
    world_camera_.reset();
    known_exposures_.clear();
    { const std::uint64_t marks = edit_marks.revision; edit_marks = EditMarks{}; edit_marks.revision = marks + 1; }  // another project's marks name nothing here
    fly_speed_set = fly_hint_done = false;
    view_scale = 0;
    view_frame_time = false;
    view_animate = view_neutral = false;
    view_neutral_light = {};
    view_game_pixels = false;
    view_game_pixels_preset = "Project";
    view_game_pixels_zoom = 0;
    // a window that was never set starts without effects; a session nobody looks at draws the scene as the game does
    view_look = in_window() ? first_view_look() : ViewLook{};
    view_look.kept = in_window();
    edit_systems_on = true;
    edit_systems_off.clear();
    component_icons = camera_preview = true;
    draw_mode = "shaded";
    const std::uint64_t shown = helpers.revision;
    helpers = Helpers{};
    helpers.revision = shown + 1;
    const std::uint64_t ov_rev = view_overlays.revision;
    view_overlays = ViewOverlays{};
    view_overlays.revision = ov_rev + 1;
    { UserState user; std::string unread; if (user.load(unread)) { picture_options = user.pictures(); undo_megabytes = user.undo_megabytes(); } }  // the user's, not the project's
    apply_user_preferences_to_session(*this, false);
    const std::string file = preferences_file();
    std::string text;
    if (file.empty() || !platform::read_text(file, text)) return false;
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr)) return false;
    debug_code = debug_code_of(v);
    if (const auto* l = v.find("layout")) layout = *l;
    if (const auto* c = v.find("console"); c != nullptr && c->type() == core::json::Type::Object)
        for (const auto& [key, to] : {std::pair<const char*, bool*>{"info", &console_view.info}, {"warning", &console_view.warning}, {"error", &console_view.error}, {"collapse", &console_view.collapse}, {"clear_on_play", &console_view.clear_on_play}})
            if (const auto* x = c->find(key); x != nullptr && x->type() == core::json::Type::Bool) *to = x->as_bool();
    for (const auto& [key, marks] : {std::pair<const char*, std::set<std::uint64_t>*>{"hidden", &edit_marks.hidden}, {"locked", &edit_marks.locked}})
        if (const auto* list = v.find(key); list != nullptr && list->type() == core::json::Type::Array)
            for (const core::json::Value& n : list->as_array()) if (n.type() == core::json::Type::String) marks->insert(std::strtoull(n.as_string().c_str(), nullptr, 16));
    if (const auto* list = v.find("hidden_slots"); list != nullptr && list->type() == core::json::Type::Array)
        for (const core::json::Value& n : list->as_array()) {
            const auto *object = n.find("object"), *slot = n.find("slot"), *side = n.find("by");
            if (object == nullptr || object->type() != core::json::Type::String || slot == nullptr || !slot->is_number() || !(slot->as_double() >= 0 && slot->as_double() <= 0xFFFFFFFFu)) continue;
            edit_marks.slots[{std::strtoull(object->as_string().c_str(), nullptr, 16), static_cast<std::uint32_t>(slot->as_double())}] = side != nullptr && side->type() == core::json::Type::String ? side->as_string() : std::string();
        }
    if (const auto* by = v.find("hidden_by"); by != nullptr && by->type() == core::json::Type::Object)
        for (const auto& [side, list] : by->as_object())
            if (list.type() == core::json::Type::Array)
                for (const core::json::Value& n : list.as_array())
                    if (const std::uint64_t stable = n.type() == core::json::Type::String ? std::strtoull(n.as_string().c_str(), nullptr, 16) : 0; edit_marks.hidden.contains(stable)) edit_marks.hidden_by[stable] = side;
    if (const auto* t = v.find("template"); t != nullptr && t->type() == core::json::Type::String) template_id = t->as_string();
    if (const auto* b = v.find("build_and_run"); b != nullptr && b->type() == core::json::Type::Object) build_and_run = *b;
    if (const auto* g = v.find("game_view"); g != nullptr && g->type() == core::json::Type::Object) game_view = *g;
    if (const auto* g = v.find("animation_graph"); g != nullptr && g->type() == core::json::Type::Object) animation_graph_view = *g;
    if (const auto* w = v.find("project_window"); w != nullptr && w->type() == core::json::Type::Object) project_window = *w;
    if (const auto* p = v.find("paint"); p != nullptr && p->type() == core::json::Type::Object) object_brush(*this).keep(*p);
    bool old_neutral = false;  // neutral light from before the effects had switches, which showed no camera choice
    if (const auto* t = v.find("scene_tools")) {
        if (const auto* x = t->find("tool")) for (const std::string_view known : {"hand", "select", "move", "rotate", "scale", "rect", "transform"}) if (x->as_string() == known) tool = std::string(known);
        if (const auto* x = t->find("snap"); x != nullptr && x->type() == core::json::Type::Bool) snap.enabled = x->as_bool();
        for (const auto& [key, field] : {std::pair<const char*, bool*>{"snap_world", &snap.world}, {"snap_surface", &snap.surface}, {"snap_align", &snap.align}, {"snap_pixel", &snap.pixel}, {"snap_cell", &snap.cell}, {"snap_neighbour", &snap.neighbour}, {"game_pixels", &view_game_pixels}, {"component_icons", &component_icons}, {"camera_preview", &camera_preview}})
            if (const auto* x = t->find(key); x != nullptr && x->type() == core::json::Type::Bool) *field = x->as_bool();
        if (const auto* x = t->find("game_pixels_preset"); x != nullptr && x->type() == core::json::Type::String && !x->as_string().empty()) view_game_pixels_preset = x->as_string();
        if (const auto* x = t->find("helpers")) helpers_from_json(helpers, *x);
        if (const auto* x = t->find("overlays"); x != nullptr && x->type() == core::json::Type::Bool) overlays = x->as_bool();
        if (const auto* okinds = t->find("overlay_kinds"); okinds != nullptr && okinds->type() == core::json::Type::Object) {
            for (const auto& [key, field] : {std::pair<const char*, bool*>{"tiles", &view_overlays.tiles}, {"lights_2d", &view_overlays.lights_2d}, {"occluders_2d", &view_overlays.occluders_2d}, {"camera_2d", &view_overlays.camera_2d}, {"colliders_2d", &view_overlays.colliders_2d}})
                if (const auto* x = okinds->find(key); x != nullptr && x->type() == core::json::Type::Bool) *field = x->as_bool();
        }
        if (const auto* x = t->find("record_play_starts"); x && x->type() == core::json::Type::Bool) record_play_starts = x->as_bool();
        if (const auto* x = t->find("frame_time"); x != nullptr && x->type() == core::json::Type::Bool) view_frame_time = x->as_bool();
        if (const auto* x = t->find("animate"); x != nullptr && x->type() == core::json::Type::Bool) view_animate = x->as_bool();
        if (const auto* x = t->find("light"); x != nullptr && x->type() == core::json::Type::String) view_neutral = x->as_string() == "neutral";
        if (const auto* x = t->find("light_turn"); x != nullptr && x->is_number() && std::isfinite(x->as_double())) view_neutral_light.turn = whole_turn(x->as_double());
        if (const auto* x = t->find("light_height"); x != nullptr && x->is_number() && neutral_height_ok(x->as_double())) view_neutral_light.height = static_cast<float>(x->as_double());
        if (const auto* x = t->find("look"); x != nullptr && x->type() == core::json::Type::Object) {
            view_look_from_json(view_look, *x);
            view_look.kept = true;
        } else if (view_neutral) {
            const bool kept = view_look.kept;
            view_look = neutral_view_look(view_animate);
            view_look.kept = kept;
            old_neutral = true;
        } else if (in_window()) {
            view_animate = false;
        }
        if (const auto* x = t->find("edit_systems"); x != nullptr && x->type() == core::json::Type::Bool) edit_systems_on = x->as_bool();
        if (const auto* x = t->find("edit_systems_off"); x != nullptr && x->type() == core::json::Type::Array)
            for (const auto& name : x->as_array()) if (name.type() == core::json::Type::String) edit_systems_off.push_back(name.as_string());
        if (const auto* x = t->find("scale"); x != nullptr && x->is_number()) for (const int percent : {0, 50, 75, 100}) if (x->as_double() == percent) view_scale = percent;
        if (const auto* x = t->find("draw_mode"); x != nullptr && x->type() == core::json::Type::String && find_scene_draw_mode(x->as_string()) != nullptr) draw_mode = x->as_string();
        for (const auto& [key, field] : {std::pair<const char*, float*>{"snap_move", &snap.move}, {"snap_rotate", &snap.rotate}, {"snap_scale", &snap.scale}})
            if (const auto* x = t->find(key); x != nullptr && x->is_number() && x->as_double() > 0) *field = static_cast<float>(x->as_double());
        if (const auto* x = t->find("set_fly_speed"); x != nullptr && x->is_number() && x->as_double() > 0) { fly_speed = static_cast<float>(x->as_double()); fly_speed_set = true; }
        if (const auto* x = t->find("fly_hint_done"); x != nullptr && x->type() == core::json::Type::Bool) fly_hint_done = x->as_bool();
        if (const auto* x = t->find("pivot")) pivot_center = x->as_string() == "center";
        if (const auto* x = t->find("space")) space_local = x->as_string() == "local";
    }
    if (const auto* r = v.find("recent_commands"); r != nullptr && r->type() == core::json::Type::Array) {
        recent_commands.clear();
        for (const core::json::Value& e : r->as_array())
            if (const auto* c = e.find("command"); c != nullptr && c->type() == core::json::Type::String && e.find("params") != nullptr && recent_commands.size() < 8) recent_commands.push_back(e);
    }
    if (const auto* f = v.find("folded")) { folded_components.clear(); for (const core::json::Value& n : f->as_array()) folded_components.push_back(n.as_string()); }
    if (const auto* t = v.find("inspector_tabs"); t != nullptr && t->type() == core::json::Type::Object) {
        inspector_tabs.clear();
        for (const auto& [key, tab] : t->as_object()) if (tab.type() == core::json::Type::String) inspector_tabs[key] = tab.as_string();
    }
    if (const auto* w = v.find("inspector_windows"); w != nullptr && w->type() == core::json::Type::Object) {
        inspector_window_values.clear();
        for (const auto& [type, value] : w->as_object()) if (value.type() == core::json::Type::Object) inspector_window_values[type] = value;
    }
    const auto read_camera = [old_neutral](const core::json::Value& c, Camera& out) { auto f = [&](const char* k, float& to) { if (const auto* x = c.find(k); x != nullptr && x->is_number()) to = static_cast<float>(x->as_double()); }; f("x", out.x); f("y", out.y); f("z", out.z); f("yaw", out.yaw); f("pitch", out.pitch); f("fov", out.fov); f("focus", out.focus); f("ortho_size", out.ortho_size); f("ev100", out.ev100);
        if (const auto* x = c.find("orthographic"); x != nullptr && x->type() == core::json::Type::Bool) out.orthographic = x->as_bool();
        if (const auto* x = c.find("mode_2d"); x != nullptr && x->type() == core::json::Type::Bool) out.mode_2d = x->as_bool();
        else out.mode_2d = false;
        out.saved_3d = Saved3DView{};
        if (const auto* sv = c.find("saved_3d"); sv != nullptr && sv->type() == core::json::Type::Object) {
            auto sf = [&](const char* k, float& to) { if (const auto* x = sv->find(k); x != nullptr && x->is_number()) to = static_cast<float>(x->as_double()); };
            out.saved_3d.valid = true;
            sf("x", out.saved_3d.x); sf("y", out.saved_3d.y); sf("z", out.saved_3d.z); sf("yaw", out.saved_3d.yaw); sf("pitch", out.saved_3d.pitch); sf("fov", out.saved_3d.fov); sf("focus", out.saved_3d.focus); sf("ortho_size", out.saved_3d.ortho_size);
            if (const auto* x = sv->find("orthographic"); x != nullptr && x->type() == core::json::Type::Bool) out.saved_3d.orthographic = x->as_bool();
            if (const auto* x = sv->find("tool"); x != nullptr && x->type() == core::json::Type::String) out.saved_3d.tool = x->as_string();
        }
        out.ortho_size = std::clamp(out.ortho_size, 0.05f, 5000.0f);
        if (old_neutral) { out.exposure = ExposureChoice::Scene; out.post = PostChoice::Scene; return; }
        if (const auto* x = c.find("exposure"); x != nullptr && x->type() == core::json::Type::String) for (std::size_t i = 0; i < std::size(kExposureChoiceNames); ++i) if (x->as_string() == kExposureChoiceNames[i]) out.exposure = static_cast<ExposureChoice>(i);
        if (const auto* x = c.find("post"); x != nullptr && x->type() == core::json::Type::String) for (std::size_t i = 0; i < std::size(kPostChoiceNames); ++i) if (x->as_string() == kPostChoiceNames[i]) out.post = static_cast<PostChoice>(i); };
    if (const auto* e = v.find("exposures"); e != nullptr && e->type() == core::json::Type::Object)
        for (const auto& [name, views] : e->as_object())
            for (std::size_t i = 0; i < std::size(kExposedViewNames); ++i)
                if (const renderer::MeteredExposure known = exposure_from(views.type() == core::json::Type::Object ? views.find(kExposedViewNames[i]) : nullptr); known.valid) known_exposures_[name][i] = known;
    std::string error;
    if (const auto* open = v.find("open")) for (const core::json::Value& n : open->as_array()) if (open_scene(n.as_string(), error) == nullptr) (void)open_when_free(n.as_string());
    if (const auto* a = v.find("active")) set_active(a->as_string());
    if (const auto* cams = v.find("cameras"); cams != nullptr && cams->type() == core::json::Type::Object)
        for (const auto& [name, c] : cams->as_object()) if (OpenDocument* d = document(name)) { read_camera(c, d->camera); if (d->name == active_) camera = d->camera; }
    if (const auto* c = v.find("camera"); c != nullptr && (v.find("cameras") == nullptr || active() == nullptr)) read_camera(*c, camera);
    ++camera_revision_;
    if (const auto* w = v.find("world"); w != nullptr && w->type() == core::json::Type::String && !w->as_string().empty()) stored_world_ = w->as_string();
    if (const auto* w = v.find("world"); reopen_world && w != nullptr && w->type() == core::json::Type::String && !w->as_string().empty()) {
        // without an active scene the camera was the world's, and the scenes keep their own
        const auto *c = v.find("camera"), *a = v.find("active");
        if (c != nullptr && a != nullptr && a->type() == core::json::Type::String && a->as_string().empty()) read_camera(*c, world_camera_.emplace(camera));
        open_world_here(w->as_string());
    }
    if (const auto* sel = v.find("selection")) if (OpenDocument* d = active()) {
        std::vector<scene::LocalId> ids;
        for (const core::json::Value& s : sel->as_array()) { const std::uint64_t stable = std::strtoull(s.as_string().c_str(), nullptr, 16); for (const scene::LocalId id : d->doc->all()) if (d->doc->find(id)->stable == stable) ids.push_back(id); }
        select(ids);
    }
    return true;
}

void name_play_entities(const ecs::World& world, const scene::Instantiated& inst);

bool Session::play_compiles() const {
    if (project_ == nullptr) return false;
    return scripting::project_has_code(project_->folder()) && player::project_game_code(*project_).assemblies.empty();
}

bool Session::project_has_csharp() const {
    return project_ != nullptr && (scripting::project_has_code(project_->folder()) || !player::project_game_code(*project_).assemblies.empty());
}

bool Session::folder_has_csharp(const std::string& project) {
    return scripting::project_has_code(project) || !player::project_game_code(project).assemblies.empty();
}

std::vector<std::string> Session::edit_schema_assemblies() const {
    std::vector<std::string> out;
    out.reserve(edit_schemas_.size());
    for (const scripting::SchemaUnit& u : edit_schemas_) out.push_back(u.path);
    return out;
}

std::string Session::extension_question() {
    std::string text(project_folder());
    for (const auto& package : editor_code(*this).installed.packages)
        if (package.error.empty()) text += "\n  " + package.name + " " + package.version;
    return text;
}

bool Session::trust_extensions(bool allow, std::string& error) {
    if (core::mcp_call() || asks_nobody() || replaying()) {
        error = "Only a person can allow editor extensions. Choose Tools > Trust Editor Extensions or launch with --trust-extensions.";
        return false;
    }
    if (!has_project() || (allow && no_extensions) || !project_code_open()) {
        error = "open a project with editor extensions enabled first";
        return false;
    }
    const std::string path = platform::canonical_path(project_folder()), file = build::extension_record(path);
    const std::string dir(platform::parent_path(file));
    const platform::EngineRootAccess own(platform::EngineRoot::Preferences, dir, platform::EngineFolderOnly{});
    const bool packages = std::ranges::any_of(editor_code(*this).installed.packages, [](const auto& p) { return p.error.empty(); });
    const auto choice = !allow ? "no\n" : packages ? "yes-tools\n" : "yes\n";
    if (path.empty() || !platform::create_private_directories(dir) || !platform::write_text(file, choice + path)) {
        error = "could not save the choice for editor extensions in your preferences";
        return false;
    }
    extension_trust_ = allow;
    return true;
}

std::string_view Session::extension_build_reason() const {
    if (!editor_present_ || !project_ || player::project_game_code(*project_).assemblies.empty()) return {};
    return "Editor extensions need a game built from source. Remove player.assemblies from project.json to build the editor folder.";
}

void Session::offer_extensions() {
    if (const auto why = extension_build_reason(); !why.empty()) {
        log(core::Severity::Warning, "extension", std::string(why));
        return;
    }
    if (!extension_trust_.has_value() && ask_extensions && !asks_nobody() && !replaying() && !core::mcp_call()) {
        std::string error;
        if (!trust_extensions(ask_extensions(extension_question()), error)) log(core::Severity::Error, "extension", error);
    }
    if (!extensions_allowed()) {
        constexpr std::string_view why = "Editor extensions are off for this folder. Choose Tools > Trust Editor Extensions or launch with --trust-extensions.";
        if (!frame_loop) core::emit(core::Severity::Warning, "extension", why);
        else log(core::Severity::Info, "extension", why);
    }
}

void Session::watch_scripts() {
    if (!watch_code_ || !frame_loop || !auto_compile_schemas || !project_ || !project_code_open()) return;
    const auto now = platform::monotonic_ns();
    if (now < next_script_scan_ || background_running("script-watch")) return;
    next_script_scan_ = now + 500'000'000;
    struct Scan { bool editor = false, game = false; std::vector<std::string> files; };
    const auto scan = std::make_shared<Scan>();
    std::string error;
    (void)start_background("script-watch", {}, [scan, folder = project_folder(), extensions = !no_extensions] {
        scan->files = script_files(folder, extensions, scan->editor, scan->game);
    }, [scan, revision = project_revision_](Session& s) {
        if (s.project_revision_ != revision || !s.has_project()) return;
        if (!std::exchange(s.editor_present_, scan->editor) && scan->editor) s.offer_extensions();
        s.source_present_ = scan->game;
        if (scan->files != s.script_files_) {
            s.script_files_ = std::move(scan->files);
            s.scripts_changed_ = true;
        } else if (std::exchange(s.scripts_changed_, false)) {
            s.scripts_saved_ = true;
            s.await_new_script();
        }
    }, error, JobPanels::Leave);
}

void Session::unload_edit_schemas() {
    call_extensions(false);
    editor_game_.clear();
    if (EditSystemsRun* run = find_edit_systems(*this)) run->changed();
    if (SceneTools* tools = find_scene_tools(*this)) tools->scripts_leave();
    const auto leaving = std::make_shared<scripting::LeavingCode>();
    for (scripting::SchemaUnit& u : edit_schemas_) {
        const auto handle = u.clr;
        const auto kept = scripting::kept_code();
        scripting::unload_assembly_schemas(u, in_window() ? leaving.get() : nullptr);
        if (!in_window() && kept == scripting::kept_code() && handle > 0) editor_code(*this).collection(handle, u.collected);
    }
    edit_schemas_.clear();
    static std::uint64_t unloads = 0;
    leave_code("script-types-leave-" + std::to_string(++unloads), "Unloading the scripts' types", leaving);
}

bool Session::load_edit_schemas(std::span<const std::string> assemblies, std::string& error, std::string editor) {
    if (!extensions_allowed() || assemblies.size() != 1) editor.clear();
    error.clear();
    if (playing()) {
        error = "cannot load Edit Mode script schemas while playing";
        return false;
    }
    if (game_code_leaves() && !assemblies.empty()) {
        load_edit_schemas_beside_frame(std::vector<std::string>(assemblies.begin(), assemblies.end()), std::move(editor));
        error = kTypesWaitForGame;
        return false;
    }
    struct Settle { Session& s; ~Settle() { s.settle_issues(!s.schema_error_.empty()); } } settle{*this};
    std::vector<std::string> existing;
    for (const std::string& path : assemblies) {
        if (path.empty()) continue;
        platform::FileInfo fi;
        if (!platform::stat(path, fi)) {
            error = "no assembly at " + path;
            schema_error_ = error;
            touch("inspector");
            return false;
        }
        existing.push_back(path);
    }
    if (!existing.empty() && schemas_current(existing, editor)) {
        if (SceneTools* tools = find_scene_tools(*this)) tools->scripts_stay();
        schema_error_.clear();
        return true;
    }
    unload_edit_schemas();
    // a check that reads the types refuses their change: it ends before and starts anew after
    struct Again { Session& s; std::shared_ptr<WorldCheck> ended; ~Again() { s.restart_world_check(ended); } } again{*this, end_world_checks()};
    const std::int64_t start = platform::monotonic_ns();
    for (const std::string& path : existing) {
        scripting::SchemaUnit unit;
        if (!editor.empty()) {
            if (platform::stat(path, editor_game_stamp_) && scripting::load_assembly_schemas(editor, unit, error)) editor_game_ = path;
            else {
                log(core::Severity::Error, "extension", "Cannot load " + editor + ": " + error);
                error.clear();
            }
        }
        if (editor_game_.empty() && !scripting::load_assembly_schemas(path, unit, error)) {
            unload_edit_schemas();
            schemas_failed(error);
            return false;
        }
        edit_schemas_.push_back(std::move(unit));
    }
    schema_error_.clear();
    call_extensions(true);
    if (!editor_game_.empty()) editor_code(*this).reload_ns = platform::monotonic_ns() - start;
    look_at_types();
    if (EditSystemsRun* run = find_edit_systems(*this)) run->changed();
    if (!existing.empty()) {
        char took[32];
        std::snprintf(took, sizeof took, " in %.1f ms", static_cast<double>(platform::monotonic_ns() - start) / 1e6);
        log(core::Severity::Info, "script", "loaded script types from " + existing.front() + took);
    }
    touch("inspector");
    return true;
}

bool Session::project_code_open() const noexcept { return project_code && (mcp_roots() == nullptr || !mcp_roots()->no_code); }

// One Console error for one reason: the project stays usable, its own types are kept as data.
void Session::schemas_failed(std::string reason, bool of_compile) {
    if (schema_error_ != reason) {
        std::string line = reason;
        std::replace(line.begin(), line.end(), '\n', ' ');
        line = (edit_schemas_.empty() ? "the project's script types are not loaded, its components stay as data and its Edit Mode systems off: "
                                      : "the project's C# does not compile, the Inspector keeps the types of the last compile: ") + line.substr(0, 600);
        if (of_compile) log_compile_error("script", line);
        else log(core::Severity::Error, "script", line);
    }
    schema_error_ = std::move(reason);
    touch("inspector");
}

// What a build, a package or a Play registered. A reader holds the revision back, a running check of a world is one: tick looks again.
void Session::look_at_types() {
    const std::span<const schema::Type* const> types = schema::types();
    const std::uint64_t now = schema::registration_revision();
    if (now == types_seen_ && types.size() == types_counted_) return;
    types_seen_ = now;
    types_counted_ = types.size();
    bool moved = false;
    for (const schema::Type* t : types) {
        if (t->is_event) continue;
        const auto [known, added] = seen_types_.emplace(t->hash, t->revision);
        const std::uint64_t before = std::exchange(known->second, t->revision);
        moved = moved || added || before != t->revision;
    }
    if (!moved) return;
    ++component_types_;
    if (world_check_ != nullptr && !world_check_->held) world_check_->again = true;
    checked_world_.reset();
    if (!refused_world_.empty() && waiting_world_.empty()) {
        waiting_world_ = std::exchange(refused_world_, {});
        waiting_world_caller_ = refused_world_caller_;
        waited_ = 1;
    }
}

void Session::script_types_ended() {
    settle_issues(!schema_error_.empty());
    start_held_world();
}

void Session::start_held_world() {
    if (world_check_ == nullptr || !world_check_->held || script_types_loading()) return;
    settle_open_steps();
    const std::shared_ptr<WorldCheck> check = std::exchange(world_check_, nullptr);
    check->held = false;
    check->work.step("Checking the world's files");
    if (std::string error; !start_world_check(check, error)) log(core::Severity::Warning, "editor", error);
}

// The first of the commands that wait, once its scene is read; the next one in the frame after.
void Session::run_waiting() {
    Openings& o = openings();
    for (std::size_t i = 0; i < o.held.size();) {
        if (!o.held[i].work.cancelled()) { ++i; continue; }
        const std::string what = o.held[i].plays() || o.held[i].name.empty() ? Openings::Held::title(o.held[i].command, {}) : "opening " + o.held[i].name;
        log(core::Severity::Info, "editor", what + " was cancelled");
        const std::shared_ptr<Openings::Answer> answer = o.held[i].answer;
        const bool opened = !o.held[i].plays();
        o.held.erase(o.held.begin() + static_cast<std::ptrdiff_t>(i));
        answer->made = CommandResult::fail(what + " was cancelled");
        answer->over = true;
        if (opened) end_waiting("Play did not start: " + what + " was cancelled", Waiting::PlaysOfIt, i);
        i = 0;
    }
    if (o.held.empty() || pointer_drag_active_) return;  // a drag ends in the scene it began in
    if (const std::string& name = o.held.front().name; !name.empty()) {
        if (!scene_reads_.contains(name)) {  // not begun: another program's step, asked for ten times a second
            if (const std::int64_t now = platform::monotonic_ns(); now - o.looked_ns < 100'000'000) return; else o.looked_ns = now;
            if (const std::string held = files_held_elsewhere(); !held.empty()) { o.held.front().work.step("Waiting for " + held); return; }
            o.held.front().work.step("Reading the scene's files");
        }
        if (!read_scene_beside(name)) return;
    }
    const Openings::Held h = std::move(o.held.front());
    o.held.erase(o.held.begin());
    const CallerMarksScope as_asked(h.caller);
    std::optional<Unattended> client;
    if (h.client) client.emplace(*this);
    o.runs_held = true;
    h.answer->made = run(h.command, h.args);
    o.runs_held = false;
    h.answer->over = true;
    if (h.answer->made.ok || h.plays()) return;
    const std::string why = h.name.empty() ? h.answer->made.error : h.name + " is not open: " + h.answer->made.error;
    log(core::Severity::Warning, "editor", why);
    end_waiting("Play did not start: " + why, Waiting::PlaysOfIt);
}

// A frame's look at what waits for files: commands, and a world whose check has not begun.
void Session::open_what_waited() {
    if (project_ != nullptr) run_waiting();
    if (project_ == nullptr || world_check_ == nullptr || !world_check_->held || script_types_loading()) return;
    Openings& o = openings();
    if (const std::int64_t now = platform::monotonic_ns(); now - o.world_looked_ns < 100'000'000) return; else o.world_looked_ns = now;
    if (const std::string held = files_held_elsewhere(); !held.empty()) world_check_->work.step("Waiting for " + held);
    else start_held_world();
}

// A press of Play may come before Edit Mode knows the types of the code it starts, and a component of an unknown type stays out of the world.
bool Session::fetch_play_types(const std::string& compiled) {
    if (std::exchange(play_types_asked_, true) || project_ == nullptr || !project_code_open()) return false;
    std::vector<std::string> code = compiled.empty() ? player::project_game_code(*project_).assemblies : std::vector<std::string>{compiled};
    std::erase_if(code, [](const std::string& a) { return !platform::exists(a); });
    if (code.empty() || schemas_current(code, editor_game_.empty() ? std::string() : edit_schemas_.front().path)) return false;
    load_edit_schemas_beside_frame(std::move(code));
    return true;
}

// A Play begins while they wait for the last game's code: its Stop asks for them anew.
void Session::drop_waiting_types() {
    refresh_next_.reset();
    if (std::exchange(schemas_next_, {}).empty() || background_running(kSchemasJob)) return;
    script_types_ended();
}

bool Session::schemas_current(const std::vector<std::string>& assemblies, const std::string& editor) const {
    if (editor.empty() != editor_game_.empty()) return false;
    if (!editor.empty()) {
        platform::FileInfo game;
        if (assemblies.size() != 1 || assemblies.front() != editor_game_ || !platform::stat(editor_game_, game) ||
            game.modified_ns != editor_game_stamp_.modified_ns || game.size != editor_game_stamp_.size) return false;
    }
    if (assemblies.size() != edit_schemas_.size()) return false;
    for (std::size_t i = 0; i < assemblies.size(); ++i) {
        platform::FileInfo fi;
        const scripting::SchemaUnit& u = edit_schemas_[i];
        const std::string& path = editor.empty() ? assemblies[i] : editor;
        if (u.path != path || !platform::stat(path, fi) || u.stamp_ns != fi.modified_ns || u.stamp_size != fi.size) return false;
    }
    return true;
}

// What the project builds or names. The session's own project_code decides whether it loads: a caller without it that ends a play leaves the
// person's types loaded.
std::vector<std::string> Session::built_assemblies(std::string& editor) const {
    return type_assemblies(project_folder(), debug_code, extensions_allowed() ? &editor : nullptr);
}

bool Session::refresh_edit_schemas_from_disk(std::string* error) {
    if (project_ == nullptr || playing()) return true;
    std::string editor;
    const std::vector<std::string> paths = project_code ? built_assemblies(editor) : std::vector<std::string>{};
    if (paths.empty()) {
        forget_edit_schemas();
        // A lookup started by Stop may still bring back the assembly that just disappeared.
        if (in_window() && project_code_open() && background_running(kSchemasJob)) refresh_next_ = CallerMarks::current();
        return true;
    }
    std::string local;
    const bool ok = load_edit_schemas(paths, local, std::move(editor));
    if (error != nullptr) *error = local;
    return ok;
}

bool Session::start_waiting_refresh() {
    const auto request = std::exchange(refresh_next_, std::nullopt);
    if (!request) return false;
    const CallerMarksScope as_asked(*request);
    refresh_edit_schemas_beside_frame();
    return true;
}

void Session::refresh_edit_schemas_beside_frame() {
    if (project_ == nullptr || playing()) return;
    if (in_window() && project_code) {
        if (background_running(kSchemasJob)) {
            schemas_next_.clear();
            refresh_next_ = CallerMarks::current();
            return;
        }
        schemas_next_.clear();  // this lookup answers for the load that waits for the last game's code
        struct Lookup { std::vector<std::string> games; std::string editor; };
        const auto found = std::make_shared<Lookup>();
        std::string error;
        if (start_background(kSchemasJob, "Finding the project's script assemblies", [found, folder = project_folder(), debug = debug_code, tools = extensions_allowed()] {
            found->games = type_assemblies(folder, debug, tools ? &found->editor : nullptr);
        }, [found, folder = project_folder(), plays = plays_](Session& s) {
            if (s.start_waiting_refresh()) return;
            if (!s.schemas_next_.empty()) { s.start_waiting_code(); return; }
            if (!s.has_project() || s.playing() || s.project_folder() != folder || s.plays_ != plays) { s.script_types_ended(); return; }
            if (found->games.empty()) s.forget_edit_schemas();
            else {
                s.load_edit_schemas_beside_frame(std::move(found->games), std::move(found->editor));
                s.script_types_ended();
            }
        }, error)) return;
        schemas_failed(error);
        script_types_ended();
        return;
    }
    std::string editor;
    std::vector<std::string> paths = project_code ? built_assemblies(editor) : std::vector<std::string>{};
    if (!paths.empty()) load_edit_schemas_beside_frame(std::move(paths), std::move(editor));
    else forget_edit_schemas();
}

// Nothing is built any more, so no load comes that would end the wait for it.
void Session::forget_edit_schemas() {
    refresh_next_.reset();
    schemas_next_.clear();
    unload_edit_schemas();
    script_types_ended();
}

namespace {
struct SchemaPrepare {
    std::vector<std::string> assemblies;
    std::string error, editor, editor_error;
    static void run(void* self) {
        auto& p = *static_cast<SchemaPrepare*>(self);
        if (!p.editor.empty()) {
            if (scripting::clr_start(scripting::default_gc_profile(), p.editor_error) && prepare_editor_code(p.editor_error) &&
                scripting::prepare_assembly_schemas(p.editor, p.editor_error)) return;
            if (p.editor_error.empty()) p.editor_error = "cannot load " + p.editor;
            p.editor.clear();
        }
        for (const std::string& a : p.assemblies)
            if (p.error.empty() && !scripting::prepare_assembly_schemas(a, p.error) && p.error.empty()) p.error = "the script runtime did not load " + a;
    }
};
}  // namespace

std::uint64_t Session::schema_work() const { return script_types_loading() ? ~std::uint64_t{0} : schema_build_; }

void Session::load_edit_schemas_beside_frame(std::vector<std::string> assemblies, std::string editor) {
    if (!extensions_allowed() || assemblies.size() != 1) editor.clear();
    std::string ignored;
    const bool runs = background_running(kSchemasJob);
    if (!runs && schemas_current(assemblies, editor)) {
        if (SceneTools* tools = find_scene_tools(*this)) tools->scripts_stay();
        return;
    }
    if (runs || game_code_leaves()) {  // the read of the types already runs their module initialisers
        refresh_next_.reset();
        schemas_next_ = std::move(assemblies);
        editor_next_ = std::move(editor);
        schemas_next_caller_ = CallerMarks::current();
        touch("inspector");
        return;
    }
    auto prepare = std::make_shared<SchemaPrepare>();
    prepare->assemblies = assemblies;
    prepare->editor = editor;
    // without a window the scenes and the world that come next are read at once and need the types
    const bool started = in_window() && start_background(kSchemasJob, "Loading the project's script types", [prepare] {
        // the compiler of the managed code asks for a deep stack
        if (!platform::run_on_thread_with_stack(platform::kJobWorkerStackBytes, &SchemaPrepare::run, prepare.get())) SchemaPrepare::run(prepare.get());
    }, [prepare, folder = project_folder(), plays = plays_](Session& s) {
        struct Ended { Session& s; ~Ended() { s.script_types_ended(); } } ended{s};
        if (s.refresh_next_) {
            scripting::forget_prepared_schemas();
            (void)s.start_waiting_refresh();
            return;
        }
        std::vector<std::string> next = std::exchange(s.schemas_next_, {});
        if (!s.has_project() || s.playing()) { scripting::forget_prepared_schemas(); return; }
        // another project opened meanwhile, this one was built again, or a game played: its end frees what their initialisers made
        if (s.project_folder() != folder || s.plays_ != plays || (!next.empty() && (next != prepare->assemblies || s.editor_next_ != prepare->editor))) {
            scripting::forget_prepared_schemas();
            if (const CallerMarksScope as_asked(s.schemas_next_caller_); !next.empty()) s.load_edit_schemas_beside_frame(std::move(next), std::move(s.editor_next_));
            return;
        }
        std::string error;
        if (!prepare->editor_error.empty()) s.log(core::Severity::Error, "extension", prepare->editor_error);
        if (prepare->error.empty()) (void)s.load_edit_schemas(prepare->assemblies, error, prepare->editor);
        else { scripting::forget_prepared_schemas(); s.unload_edit_schemas(); s.schemas_failed(prepare->error); }
        s.touch("inspector");
    }, ignored);
    if (started) touch("inspector");
    else (void)load_edit_schemas(assemblies, ignored, std::move(editor));
}

std::uint64_t Session::start_schema_build(bool force, std::string* error) {
    if (project_ == nullptr || playing() || !project_code_open()) return 0;
    if (watch_code_ && (opening_project_ || scripts_saved_)) {
        if (!source_present_ || !player::project_game_code(*project_).assemblies.empty()) return 0;
    } else if (!play_compiles()) return 0;
    if (schema_build_ != 0) return schema_build_;
    std::string program, local;
    if (!tool_program(program, local)) {
        if (error != nullptr) *error = local;
        return 0;
    }
    const std::string folder = project_folder();
    std::vector<std::string> args = {"script", "build", folder};
    if (extensions_allowed()) args.emplace_back("--editor");
    if (force) args.push_back("--force");
    if (debug_code) { args.emplace_back("--code"); args.emplace_back("debug"); }
    const platform::OperationDesc desc{"Compile " + std::string(platform::file_name(folder)) + "'s C# for Inspector", platform::ProgramClass::Engine, std::move(program), std::move(args), "schema-build"};
    const std::uint64_t id = operations().start(desc, local);
    if (id == 0) {
        if (error != nullptr) *error = local;
        return 0;
    }
    schema_build_ = id;
    schema_error_.clear();
    after_operation(id, [](Session& session, const platform::OperationState& o) { session.end_schema_build(o); });
    touch("operations");
    touch("inspector");
    return id;
}

void Session::compile_new_scripts() {
    if (schema_build_ != 0 || play_build_ != 0 || playing() || play_starting()) return;
    new_script_ = false;
    if (scripts_saved_ && !source_present_) {
        if (project_ != nullptr && player::project_game_code(*project_).assemblies.empty()) forget_edit_schemas();
        if (editor_present_ && extensions_allowed() && extension_build_reason().empty()) log(core::Severity::Error, "extension", "Add a C# script in source before building editor extensions.");
    } else (void)start_schema_build();
    scripts_saved_ = false;
}

std::string Session::debug_code_refusal() const {
    if (playing() || play_starting() || play_waits() || play_ready() || play_build() != 0) return "stop play mode first: the game goes on with the code it started with";
    if (debug_code || play_compiles()) return {};  // what no longer has a use can be taken back
    return project_has_csharp() ? "project.json names the game's assemblies (player.assemblies), which Play loads as they are" : "the project has no C#";
}

void Session::choose_debug_code(bool on) {
    if (debug_code == on) return;
    debug_code = on;
    const bool compiles = schema_build_ != 0 || (auto_compile_schemas && frame_loop);
    cancel_schema_build();
    if (compiles) (void)start_schema_build();
    save_preferences_beside();
    touch("play");
}

void Session::cancel_schema_build() {
    if (schema_build_ == 0) return;
    const std::uint64_t id = std::exchange(schema_build_, std::uint64_t{0});
    if (operations_ != nullptr) (void)operations_->cancel(id);
    settle_issues();
    touch("inspector");
}

void Session::report_issues(std::string_view document, const std::vector<scene::Issue>& issues) {
    const bool code_comes = first_build_pending_ || schema_work() != 0 || opening_project_;
    const bool packed = in_edited_world(document);  // the pack of an open world names each type with its count over all chunks
    std::vector<scene::Issue> unknown, fields;
    for (const scene::Issue& i : issues) {
        if ((i.unknown_type || i.unknown_field) && packed) continue;
        if (i.unknown_field) { fields.push_back(i); continue; }
        if (i.unknown_type) (code_comes ? waiting_issues_ : unknown).push_back(i);
        else log(core::Severity::Warning, "scene", i.text());
    }
    for (const scene::Issue& i : scene::take_unknown_fields(fields)) log(core::Severity::Warning, "scene", i.text());
    report_unknown(std::move(unknown));
}

// One line per component type, however many objects have it.
void Session::report_unknown(std::vector<scene::Issue> issues) {
    for (const std::string& line : scene::take_unknown_components(issues)) log(core::Severity::Warning, "scene", line);
}

void Session::settle_issues(bool code_failed) {
    if (code_failed || !edit_schemas_.empty()) first_build_pending_ = false;
    if (first_build_pending_) return;
    if (schema_work() != 0) return;  // their types may still come
    std::vector<scene::Issue> issues = std::exchange(waiting_issues_, {});
    std::erase_if(issues, [](const scene::Issue& i) { return schema::find_type(i.component) != nullptr; });
    // the compile's reason stands for all of them
    if (code_failed && issues.size() > 1) {
        log(core::Severity::Warning, "scene", std::to_string(issues.size()) + " components of types this project's C# brings are kept as data until it compiles, the first: " + issues.front().text());
        return;
    }
    report_unknown(std::move(issues));
}

void Session::end_schema_build(const platform::OperationState& o) {
    if (o.id != schema_build_) return;
    schema_build_ = 0;
    struct Settle { Session& s; ~Settle() { s.settle_issues(); } } settle{*this};  // however the compile ended
    using Stage = platform::OperationState::Stage;
    if (o.stage == Stage::Cancelled || o.cancel_asked || project_ == nullptr || playing()) {
        if (o.cancel_asked) new_script_ = false;
        touch("inspector");
        return;
    }
    const core::json::Value* assembly = o.result.find("assembly");
    if (o.stage != Stage::Succeeded || assembly == nullptr || assembly->type() != core::json::Type::String || assembly->as_string().empty()) {
        // a script came meanwhile: its compile says once what is wrong
        if (new_script_) compile_new_scripts();
        if (schema_build_ != 0) return;
        const std::string why = o.error.empty() ? std::string("the compile of the project's C# named no assembly") : o.error;
        schemas_failed(why, true);
        settle_issues(true);
        return;
    }
    compiled_well();
    scripting::CodeResult built;
    built.assembly = assembly->as_string();
    if (const auto* path = o.result.find("editor"); path && path->type() == core::json::Type::String) built.editor_assembly = path->as_string();
    if (const auto* why = o.result.find("editor_error"); why && why->type() == core::json::Type::String) built.editor_error = why->as_string();
    std::string ignored;
    (void)take_script_build(built, ignored);
}

bool Session::take_script_build(const scripting::CodeResult& build, std::string& error) {
    if (!build.editor_error.empty()) log_compile_error("extension", build.editor_error);
    const std::vector<std::string> paths{build.assembly};
    if (!in_window()) return load_edit_schemas(paths, error, build.editor_assembly);
    load_edit_schemas_beside_frame(paths, build.editor_assembly);
    return true;
}

void Session::finish_play_trace(bool cancelled) {
    trace_start_step();
    auto& recorder = platform::play_recorder();
    if (!trace_token_.empty() && recorder.token() == trace_token_)
        recorder.finish(cancelled ? platform::RecordingEnd::Cancelled : platform::RecordingEnd::Failed);
    trace_token_.clear();
    trace_begin_ = trace_wait_ = trace_picture_ = -1;
}

void Session::trace_stream_wait() {
    if ((play_ground_ || play_start_ != nullptr) && trace_begin_ >= 0 && trace_wait_ < 0 && trace_picture_ < 0) trace_wait_ = core::now();
}

void Session::finish_picture_wait(bool drawn) {
    if (trace_begin_ < 0) return;
    if (drawn && trace_picture_ >= 0) core::profile_point(core::TraceKind::Step, "First picture", "Rendering", 0, trace_picture_);
    if (drawn) core::profile_point(core::TraceKind::Heartbeat, "First picture", "Window", 1);
    auto& recorder = platform::play_recorder();
    if (!trace_token_.empty() && recorder.token() == trace_token_) recorder.end_start();
    trace_token_.clear();
    trace_begin_ = trace_wait_ = trace_picture_ = -1;
}

void Session::note_play_pressed() {
    play_caller_ = CallerMarks::current().of_play();
    auto& recorder = platform::play_recorder();
    trace_token_.clear();
    if (frame_loop && record_play_starts && has_project() && recorder.start(project_folder(), true))
        trace_token_ = recorder.token();
    if (frame_loop && core::profile_stream_active()) {
        trace_begin_ = core::now();
        core::profile_point(core::TraceKind::Heartbeat, "Play pressed", "Window");
    }
    play_pressed_ns_ = platform::monotonic_ns();
    play_types_asked_ = play_debugger_ = false;
    if (console_view.clear_on_play) clear_console();
    begin_play_start(play_compiles() ? "starting the check of the game's code" : "opening the world");
}

void Session::end_play_build(const platform::OperationState& o) {
    if (o.id != play_build_) return;
    play_build_ended_ = std::exchange(play_build_, std::uint64_t{0});
    say_code_check(o.result);
    touch("play");
    using Stage = platform::OperationState::Stage;
    // a Cancel after the compile's success record still cancels Play: its answer came before the frame Play would start in
    if (o.stage == Stage::Cancelled || o.cancel_asked) {
        refuse_play("Play was cancelled while the project's C# compiled", core::Severity::Info);
        return;
    }
    const core::json::Value* assembly = o.result.find("assembly");
    if (o.stage != Stage::Succeeded || assembly == nullptr || assembly->type() != core::json::Type::String || assembly->as_string().empty()) {
        drop_play_start();
        play_refused_ns_ = platform::monotonic_ns();
        play_refusal_ = "Play is refused: " + (o.error.empty() ? std::string("the compile of the project's C# named no assembly") : o.error);
        play_pressed_ns_ = 0;
        // the sentence, then each compiler line as its own console entry (jage script build writes them printable and bounded)
        std::size_t at = 0;
        while (at <= play_refusal_.size()) {
            const std::size_t end = std::min(play_refusal_.find('\n', at), play_refusal_.size());
            if (const std::string_view line = std::string_view(play_refusal_).substr(at, end - at); line.find_first_not_of(' ') != std::string_view::npos) log_compile_error("play", line);
            at = end + 1;
        }
        finish_play_trace(false);
        return;
    }
    compiled_well();
    const core::json::Value* built = o.result.find("built");
    play_built_ = built != nullptr && built->type() == core::json::Type::Bool && built->as_bool();
    if (trace_begin_ >= 0) core::profile_point(core::TraceKind::Step, play_built_ ? "Build C#" : "Check C#, nothing to build", "Scripting", 0, trace_begin_);
    log(core::Severity::Info, "play", std::string(play_built_ ? "compiled " : "reused ") + assembly->as_string());
    if (debug_code) log(core::Severity::Info, "play", "this Play runs Debug code, which is slower than Release (Play > Debug Code)");
    play_code_ = assembly->as_string();
    play_ready_ = true;
    if (!frame_loop) (void)start_ready_play();
}

bool Session::play_saves_world() const {
    return autosave_enabled && world_editing_ != nullptr && in_edited_world(active_) &&
           std::any_of(documents_.begin(), documents_.end(), [this](const auto& d) { return d->dirty && in_edited_world(d->name); });
}

bool Session::play_written() {
    if (!play_ready_ || project_ == nullptr) return true;
    if (play_write_ <= PlayWrite::Strokes) {
        const SceneTools* const tools = find_scene_tools(*this);
        const ObjectBrush* const brush = find_object_brush(*this);
        const bool grows = tools != nullptr && tools->goes_on(), paints = brush != nullptr && brush->goes_on();
        if (grows || paints || (tools != nullptr && play_write_ == PlayWrite::Strokes && !files_running().empty())) {
            const std::string what = grows || !paints ? (tools != nullptr ? tools->going_on() : std::string()) + ", whose strokes still grow" : std::string("Paint Objects, whose strokes are not in the scene yet");
            const std::int64_t now = platform::monotonic_ns();
            if (std::exchange(play_write_, PlayWrite::Strokes) != PlayWrite::Strokes) {
                play_strokes_ns_ = now;
                log(core::Severity::Info, "play", "Play waits for " + what + ": play.stop ends the wait");
            }
            if (!files_running().empty() || now - play_strokes_ns_ < play_waits_ns) return false;
            log(core::Severity::Error, "play", "Play starts without " + what + ": it did not end in time. It goes on after Stop; Escape in the Scene view gives it up");
        }
    }
    if (!in_window()) return true;
    const CallerMarksScope as_presser(play_caller_);
    constexpr std::uint64_t kNever = ~std::uint64_t{0};
    switch (play_write_) {
        case PlayWrite::None:
        case PlayWrite::Strokes:
            play_save_.reset();
            play_index_ = assets_revision_;
            play_write_ = PlayWrite::Index;
            [[fallthrough]];
        case PlayWrite::Index:
            if (assets_ != nullptr && (assets_written_ == kNever || assets_written_ < play_index_)) {
                std::uint64_t seen = kNever;
                (void)publish_assets(seen);
                if (writing_assets()) return false;
            }
            play_write_ = PlayWrite::World;
            flush_all_world_rehomes(false);
            if (std::string late; play_saves_world() && settle_work(late, world_editing_->world)) {
                play_save_ = std::make_shared<PlaySave>();
                save_beside({.world = true}, [save = play_save_, world = world_editing_->world](Session& s, const SaveResult& r) {
                    save->over = true;
                    save->error = r.ok ? std::string() : r.error;
                    if (r.ok) s.log(core::Severity::Info, "editor", "world " + world + " saved before play");
                });
            }
            [[fallthrough]];
        case PlayWrite::World:
            if (saving() || (play_save_ != nullptr && !play_save_->over) || background_running("recovery-copy")) return false;
            play_write_ = PlayWrite::Copy;
            if (autosave_due()) write_copy_beside();
            [[fallthrough]];
        case PlayWrite::Copy: break;
    }
    return !background_running("recovery-copy");
}

bool Session::start_ready_play() {
    const CallerMarksScope as_presser(play_caller_);
    if (!play_ready_ || debugger_holds_play() || !fill_play_world()) return false;
    play_ready_ = false;
    play_write_ = PlayWrite::None;
    const bool held = std::exchange(play_held_, false);
    const std::uint64_t compile = play_build_ended_;
    std::string error;
    if (!play(error)) {
        play_code_.clear();
        play_from_.reset();
        refuse_play("Play is refused: " + error, core::Severity::Error);
        return true;
    }
    if (!held) play_build_started_ = compile;
    return true;
}

int Session::play_build_outcome(std::uint64_t operation) const noexcept {
    if (operation == 0 || play_build_ == operation || play_build_ended_ != operation || play_ready_) return 0;
    return play_build_started_ == operation ? 1 : -1;
}

// An open streamed world plays from its world document, as a player boots it, whichever chunk document is active; its chunks stream
// from the project folder, so unsaved edits are saved first as the autosave would.
void Session::play_open_world() {
    flush_all_world_rehomes(false);
    play_streamed_.clear();
    play_return_ = {};
    if (world_editing_ == nullptr || !in_edited_world(active_)) return;
    play_streamed_ = world_editing_->world;
    if (active_ != play_streamed_) {
        play_return_ = {active_, selection_, primary_};
        set_active(play_streamed_);
    }
    const auto unsaved = std::count_if(documents_.begin(), documents_.end(), [this](const auto& d) { return d->dirty && in_edited_world(d->name); });
    const std::shared_ptr<PlaySave> tried = std::exchange(play_save_, nullptr);
    if (unsaved == 0) return;
    std::string error = tried != nullptr ? tried->error : std::string();
    if (!autosave_enabled) log(core::Severity::Warning, "play", std::to_string(unsaved) + " documents of world " + play_streamed_ + " have unsaved edits: play streams its chunks as saved (world.save)");
    else if (error.empty() && save_world(nullptr, error)) log(core::Severity::Info, "editor", "world " + play_streamed_ + " saved before play");
    else log(core::Severity::Warning, "editor", "world " + play_streamed_ + " is not saved, play streams its chunks as they were: " + error);
}

void Session::warn_unstreamed() {
    if (auto chunks = std::exchange(play_chunks_, nullptr))
        if (const auto line = chunks->warning(*world_); !line.empty()) log(core::Severity::Warning, "play", line);
}

bool Session::play(std::string& error) {
    const std::string compiled = std::exchange(play_code_, std::string());
    const std::optional<PlayStart> from = std::exchange(play_from_, std::nullopt);
    if (active() == nullptr) { error = "no active scene"; return false; }
    if (playing()) { error = "already playing"; return false; }
    for (const SessionHook& h : session_hook_registry.all()) if (h.play_starting != nullptr) h.play_starting(*this);
    platform::StepTimes times;
    play_caller_ = CallerMarks::current().of_play();
    const StateMarksScope as_player(play_caller_, true);
    core::ProfileStep make_world("Make the play world", "Scene");
    close_sequence_preview(*this);
    stop_audition(*this);
    view_event(ViewEvent::PlayPressed);
    flush_all_world_rehomes(false);
    const std::string play_world = world_editing_ != nullptr && in_edited_world(active_)
        ? world_editing_->world
        : (project_ != nullptr ? player::streamed_world(*project_, {}) : std::string());
    if (!play_world.empty()) {
        if (std::string late; !settle_work(late, play_world)) { error = "cannot start play while terrain writes are pending: " + late; return false; }
    }
    write_due_copy();  // a game that takes the process down leaves the edits
    play_open_world();
    times.lap("unsaved work");
    OpenDocument* d = active();
    std::unique_ptr<PlayFilling> filling = std::move(play_filling_);
    if (filling != nullptr && (!filling->is_of(*d) || !filling->full)) filling.reset();
    play_refusal_.clear();
    if (play_pressed_ns_ == 0) note_play_pressed();
    take_game_name();
    ++plays_;
    ++project_plays_;
    play_first_ = compiled.empty() ? project_plays_ == 1 : play_built_;
    // every play sets the game's code again: the build may have changed since the last one (manual 27, "Protocol version")
    schema::set_owner_thread();
    scripting::clear_running_code();
    core::set_game_identity({});
    // the project's game code, as the player loads it (project.json "player", manual chapter 26), and its hash for the protocol version
    const player::GameCode code = player::project_game_code(project_->folder());
    play_load_ = code.assemblies;
    play_modules_ = code.modules;
    if (std::vector<std::string> all = code.assemblies; in_window()) {
        if (!compiled.empty()) all.push_back(compiled);
        if (!all.empty()) prepare_play_code(std::move(all), !code.assemblies.empty());
    } else if (!code.assemblies.empty()) {
        player::set_named_code(project_->folder());
    }
    // the snapshot: the serialised document expanded into a fresh document and instantiated into a world
    if (filling == nullptr) filling = std::make_unique<PlayFilling>(*this, *d);
    while (!filling->expanded()) (void)filling->step();
    for (const std::string& why : filling->unread) log(core::Severity::Error, "play", why);
    for (const PlayFilling::Scene& s : filling->scenes) {
        std::vector<scene::Issue> said = s.issues;
        for (const scene::Issue& i : scene::take_unknown_fields(said)) log(core::Severity::Warning, "play", i.text());
        for (const scene::Issue& i : said) log(core::Severity::Warning, "play", i.text());
    }
    times.lap("prefabs");
    load_project_settings();  // as project.json stands now, unsaved edits of the session included
    for (bool full = false; !full;) {
        full = filling->step();
        if (in_window() || !filling->lacks_types() || !fetch_play_types(compiled)) continue;
        filling = std::make_unique<PlayFilling>(*this, *d);
        full = false;
    }
    world_ = std::move(filling->world);
    if (d->doc->kind() == scene::DocumentKind::World && play_world.empty()) {
        play_chunks_ = std::move(filling->chunks);
        if (!play_chunks_) play_chunks_ = std::make_shared<player::WorldChunks>(player::world_chunks(*project_, d->name));
        if (compiled.empty() && !play_code_waits()) warn_unstreamed();
    }
    std::vector<scene::MadeScene> made;  // the persistent scenes and the open one: the scene flow owns them, as a player's does
    std::vector<scene::Issue> made_issues;
    for (PlayFilling::Scene& s : filling->scenes) {
        scene::MadeScene& m = made.emplace_back();
        m.name = s.name;
        m.owner = s.owner;
        m.made = s.entities->take();
        m.issues = std::move(s.issues);
        m.prefabs.assign(s.prefabs.begin(), s.prefabs.end());
        m.assets = s.assets->take();
        if (auto bind = scene::prepare_scene_files(*project_, *s.doc, false)) bind(*world_, m.made.order);
        made_issues.insert(made_issues.end(), m.made.issues.begin(), m.made.issues.end());
        if (s.open) {
            play_doc_ = std::move(s.doc);
            play_entities_ = m.made.entities;
        } else {
            play_persistent_.push_back(std::move(s.doc));
        }
    }
    filling.reset();
    sim_ = std::make_unique<sim::Simulation>(*world_, sim_base_hz, sim_epoch_ns);
    last_frame_ = sim::FrameResult{};
    {
        // earth and flat scenes play under a floating origin at the WorldOrigin or the first WorldPosition, which says nothing in a scene named local
        const scene::WorldSpace space = play_doc_->space() != scene::WorldSpace::Local ? play_doc_->space() : scene::world_space(*world_);
        ecs::Query origins(*world_, ecs::QueryDesc{{ecs::type_id<geo::WorldOrigin>()}, {}, {}, {}, true});
        ecs::Query placed(*world_, ecs::QueryDesc{{ecs::type_id<geo::WorldPosition>()}, {}, {}, {}, true});
        if (space != scene::WorldSpace::Local || origins.entity_count() > 0 || (placed.entity_count() > 0 && !play_doc_->names_space())) {
            const bool flat = space == scene::WorldSpace::Flat;
            core::Vec3d start = flat ? core::Vec3d{0.0, 0.0, 0.0} : core::Vec3d{6378137.0, 0, 0};
            for (ecs::ChunkView& v : placed.chunks()) if (v.count > 0) { start = v.get_read<geo::WorldPosition>()[0].ecef; break; }
            origin_ = flat ? geo::FloatingOrigin::flat(*sim_, start) : std::make_unique<geo::FloatingOrigin>(*sim_, start);
            if (!origin_->valid()) log(core::Severity::Error, "play", "floating origin: " + origin_->error());
            (void)origin_->add_listener(&Session::origin_shifted, this);
            origin_->sync_transforms();
        }
    }
    for (const scene::Issue& i : made_issues) log(core::Severity::Warning, "play", i.text());
    times.lap("entities");
    end_play_steps();
    begin_play_changes();
    play_frames_ = 0;
    play_camera_checked_ = false;
    play_waits_ = true;
    step_once_ = false;
    stepped_ = false;
    // the engine services (UI, input, scenes, assets) answer for this project while it plays
    scripting::bindings::set_host(true, true);
    scripting::bindings::bind_project_root(project_->resolved_root());
    std::erase_if(made, [&](const scene::MadeScene& m) {  // a streamed world's document is no scene of the flow, which names the others
        if (m.owner == 0) name_play_entities(*world_, m.made);
        return m.owner == 0;
    });
    if (std::string why; !scripting::bindings::enter_scenes(*world_, std::move(made), [this](std::string_view name) { return unsaved_document(name); }, why))
        log(core::Severity::Error, "play", "the scenes of this play are unknown to the game's scene calls: " + why);
    play_ground_ = from;
    if (from) place_play_start(*world_, *from);
    (void)scene::compose_scheduled(*world_);  // the views draw the world before its first step
    // the services bind from the editor's own database, so an import not yet saved to the index draws and collides in play
    read_play_texts();
    times.lap("services");
    make_world.finish(static_cast<std::int64_t>(world_->entity_count()));
    // the play world's sound through the engine's output (the null device when headless or under CI)
    {
        core::ProfileStep audio_step("Start audio output", "Audio");
        std::string audio_error;
        if (in_window() ? audio::ensure_started_beside(audio_error) : audio::ensure_started(audio_error)) {
            audio::set_project_root(project_->resolved_root());
            read_play_sounds();
            audio::attach_world(*world_, project_->resolved_root());
            audio::prewarm_world(*world_);  // the clip worker reads its clips while the start goes on, as for a player's scene
            game_frame_.hear(*world_);
        } else {
            log(core::Severity::Warning, "audio", audio_error);
        }
    }
    times.lap("sound");
    if (assets_ != nullptr) {
        // the meshes of the play document's colliders and CSG bodies, as the player host binds them (manual 35); with a frame loop read off the frame
        std::vector<physics::ColliderMesh> colliders = physics::collider_meshes_to_read(*assets_, *play_doc_, {});
        for (const std::shared_ptr<scene::Document>& doc : play_persistent_)
            for (physics::ColliderMesh& m : physics::collider_meshes_to_read(*assets_, *doc, {}))
                if (std::none_of(colliders.begin(), colliders.end(), [&m](const physics::ColliderMesh& c) { return c.asset == m.asset && c.body.empty() == m.body.empty(); })) colliders.push_back(std::move(m));
        std::string bg_error;
        std::uint64_t seen = ~std::uint64_t{0};
        if (!colliders.empty() && frame_loop) (void)publish_assets(seen);
        const bool behind = assets_written_ != assets_revision_;  // an import since the press: its files may not be there yet
        if (!colliders.empty() && frame_loop) {
            auto read = std::make_shared<std::vector<physics::ColliderMesh>>(std::move(colliders));
            const std::shared_ptr<const platform::ResolvedRoot> root = project_->resolved_root();
            const std::string doc_name(play_doc_->name());
            const std::uint64_t play = plays_;
            const std::string title = "Reading " + std::to_string(read->size()) + " collider meshes";
            if (!start_background(kCollidersJob, title, [read, root, doc_name] {
                    assets::Database db(root);
                    if (db.open()) physics::read_collider_meshes(db, doc_name, *read);
                }, [read, play, doc_name, behind](Session& s) { s.bind_play_colliders(play, doc_name, *read, behind); }, bg_error)) {
                log(core::Severity::Warning, "play", bg_error);
                bind_play_colliders(play, doc_name, *read, behind);
            }
        } else if (!colliders.empty()) {
            bind_play_colliders(plays_, play_doc_->name(), colliders, false);
        }
    }
    times.lap("physics");
    cancel_schema_build();
    unload_edit_schemas();
    drop_waiting_types();
    times.lap("script types");
    // the views present the play world and bind their window and size before the game's code loads (Setup reads them)
    play_started();
    times.lap("views");
    // with a frame loop the compiled code loads in play mode's first tick, after the Game View's window and size are bound (Screen, input)
    if (!in_window()) {
        play_start_held_ = false;
        if (play_code_waits()) view_event(ViewEvent::PlayCode);
        if (!play_start_held_) load_play_code();  // held: a later tick asks the views again and loads it
    }
    if (!compiled.empty()) play_load_.push_back(compiled);
    if (!frame_loop) load_play_code();
    times.lap("game modules");
    start_step_detail(times.text());
    scene::report_project_settings();
    count_play(true);
    platform::mark_game_folder();
    log(core::Severity::Info, "play", "play mode started with " + std::to_string(world_->entity_count()) + " entities");
    touch("play");
    if (frame_loop || replay_next_ == nullptr || attach_replay(error)) return true;
    stop();
    return false;
}

namespace {
// The engine's folder, which the plays of every project wrote into: named once, and it stays as it is.
std::string old_play_saves(const std::string& now) {
    const std::string engine = platform::engine_data_directory(), mark = platform::join(engine, "play-saves-named");
    constexpr std::string_view kEngines[] = {"annotations", "cache", "cache-token", "client", "crashes", "debug", "engines", "export", "host", "hub", "installs", "key-presets.json",
                                             "logs", "packages", "projects", "release-keys", "server", "tls-keys", "player.log", "player-prev.log", "run-state.json"};
    const auto of_engine = [&](const platform::FileInfo& f) {
        return f.name.starts_with("editor-") || f.name.starts_with("jage-") || f.name.starts_with(".") || std::find(std::begin(kEngines), std::end(kEngines), f.name) != std::end(kEngines);
    };
    std::vector<platform::FileInfo> files;
    if (platform::exists(mark) || !platform::list_directory(engine, files) || std::all_of(files.begin(), files.end(), of_engine) || !platform::write_text(mark, "engine\n")) return {};
    return "saves and preferences of this game now lie in " + now + ", where the built game keeps them. Earlier plays in the editor wrote those of every project into " + engine +
           ". Nothing is copied by itself, since values of several games can lie mixed there: to take this game's along, copy preferences.json and its own files, such as settings.json, by hand";
}
}  // namespace

// play entities answer their document names, so an Animator finds the node entities of a placed model by bone name
void name_play_entities(const ecs::World& world, const scene::Instantiated& inst) {
    animation::name_entities(world, inst.order, inst.names);
}

std::shared_ptr<const scene::Document> Session::unsaved_document(std::string_view name) {
    const OpenDocument* const d = document(name);
    if (d == nullptr || !d->dirty) return nullptr;
    PlayCopy& kept = play_copies_[d->name];
    if (kept.doc == nullptr || kept.opened != d->opened || kept.revision != d->revision) kept = {d->opened, d->revision, std::make_shared<const scene::Document>(d->doc->copy())};
    return kept.doc;
}

// While a game plays the process has its name, so its saves, preferences and cache lie where the built game keeps them.
void Session::take_game_name() {
    if (editor_name_ || project_ == nullptr) return;
    std::string refusal;
    const std::string name = platform::confined_game_name(player::game_name(*project_), refusal);
    if (name.empty()) return;  // the call's answer names the refusal
    editor_name_ = platform::application_name();
    platform::set_application_name(name);
    if (!in_window() || platform::confinement() != nullptr || std::exchange(old_saves_asked_, true)) return;
    const auto line = std::make_shared<std::string>();
    std::string ignored;
    (void)start_background("old-play-saves", {}, [line, now = platform::persistent_data_path()] { *line = old_play_saves(now); },
                           [line](Session& s) { if (!line->empty()) s.log(core::Severity::Info, "play", *line); }, ignored, JobPanels::Leave);
}

void Session::leave_game_name() {
    if (const std::optional<std::string> own = std::exchange(editor_name_, std::nullopt)) platform::set_application_name(*own);
}

bool Session::play_networked(std::unique_ptr<NetPlay> play, std::string& error) {
    if (playing()) { error = "already playing"; return false; }
    if (play == nullptr) { error = "no networked play"; return false; }
    for (const SessionHook& h : session_hook_registry.all()) if (h.play_starting != nullptr) h.play_starting(*this);
    play_caller_ = CallerMarks::current().of_play();
    const StateMarksScope as_player(play_caller_, true);
    stop_audition(*this);
    write_due_copy();
    // in a window its start goes on until the viewed world is in: named, cancelled and started anyway like a plain one's
    if (!in_window()) drop_play_start();
    else if (play_start_ == nullptr) begin_play_start("opening the networked worlds");
    if (play_pressed_ns_ == 0 && console_view.clear_on_play) clear_console();
    scripting::clear_running_code();
    core::set_game_identity({});
    net_play_ = std::move(play);
    take_game_name();
    ++plays_;
    count_play(true);
    platform::mark_game_folder();
    end_play_steps();
    cancel_schema_build();
    unload_edit_schemas();
    drop_waiting_types();
    play_frames_ = 0;
    play_waits_ = true;
    step_once_ = false;
    stepped_ = false;
    play_started();
    touch("play");
    net_play_->started(*this);
    return true;
}

// The game hears its end when play mode ends as it does in a player, unless its own Application.Quit raised it already.
void Session::raise_end() {
    int code = 0;
    if (scripts_ == nullptr || scripting::bindings::quit_requested(code)) return;
    scripting::bindings::request_quit(scripting::bindings::QuitReason::PlayModeEnded);
    (void)scripting::managed_control(JAGE_CONTROL_QUIT_FRAME);
}

bool Session::has_unsaved_changes() const {
    std::string holder;
    return has_unsaved_project(holder) ||
           std::any_of(documents_.begin(), documents_.end(), [](const auto& d) { return d->dirty; }) ||
           std::any_of(unsaved_work_.begin(), unsaved_work_.end(), [](const auto& w) { return w->count({}) != 0; });
}

bool Session::has_unsaved_changes(std::string_view scene) const {
    const auto below = [&](std::string_view name) { return name == scene || (name.size() > scene.size() && name.starts_with(scene) && name[scene.size()] == '/' && in_edited_world(name)); };
    return std::any_of(documents_.begin(), documents_.end(), [&](const auto& d) { return d->dirty && below(d->name); }) ||
           std::any_of(unsaved_work_.begin(), unsaved_work_.end(), [&](const auto& w) { return w->count(scene) != 0; });
}

void Session::end_session() {
    stop();
    if (SceneTools* tools = find_scene_tools(*this)) tools->settle([](const std::string&) { return true; }, 2);
    if (ObjectBrush* brush = find_object_brush(*this)) brush->settle([](const std::string&) { return true; }, 2);
    flush_all_world_rehomes(false);
    { std::string ignored; (void)settle_work(ignored); }
    if (std::none_of(documents_.begin(), documents_.end(), [](const auto& d) { return d->dirty; })) return;
    recovery_note_ = "Autosave is off: the unsaved edits are not saved.";
    if (!autosave_enabled) { log(core::Severity::Warning, "editor", "the session ended with unsaved edits: autosave is off, no recovery copy was written"); return; }
    std::string error;
    const bool written = write_recovery_copy(error);
    recovery_note_ = written ? "A recovery copy of the unsaved edits is in " + recovery_folder() + ". The next start of the project offers it." : "The unsaved edits got no recovery copy: " + error;
    if (written) log(core::Severity::Info, "editor", "the session ended with unsaved edits: a recovery copy was written"); else log(core::Severity::Warning, "editor", error);
}

// The collections that free unloaded code go on beside a window's frames; its end runs in a tick.
namespace { constexpr const char* kKeptLeavesJob = "kept-code-leaves"; }
void Session::unload_kept_code() {
    if (scripting::kept_code() == 0 || background_running(kKeptLeavesJob) || scripting::debugger_attached()) return;
    leave_code(kKeptLeavesJob, "Unloading the code a debugger kept", std::make_shared<scripting::LeavingCode>(scripting::let_kept_code_go()));
}

// True in the frame that ends the wait too: that Play then starts as if pressed now, with the scripts and the edits as they are.
bool Session::debugger_holds_play() {
    if (frame_loop && scripting::debugger_attached() && (play_debugger_ || project_has_csharp())) {
        (void)start_step(kDebuggerStep);
        if (!std::exchange(play_debugger_, true))
            log(core::Severity::Warning, "play", "Play waits: a debugger is attached, and it would stop at no line of the new run. Detach it in your code editor, and Play starts by itself; then attach it again");
        return true;
    }
    if (!play_debugger_) return false;
    // one that comes back at once finds no code any more that is about to go
    if (scripting::kept_code() != 0 || background_running(kKeptLeavesJob)) return true;
    play_debugger_ = play_types_asked_ = false;
    play_filling_.reset();
    play_write_ = PlayWrite::None;
    play_pressed_ns_ = platform::monotonic_ns();
    if (std::exchange(play_code_, std::string()).empty()) return true;
    play_ready_ = false;
    (void)start_step("starting the check of the game's code");
    std::uint64_t operation = 0;
    if (std::string error; !compile_for_play(*this, operation, error)) play_not_started(error);
    return true;
}

void Session::leave_code(std::string_view key, std::string_view title, const std::shared_ptr<scripting::LeavingCode>& code) {
    if (code->contexts.empty()) return;
    code->schema_collected = [this](std::int32_t handle, bool done) { editor_code(*this).collection(handle, done); };
    finish_background_job(key);
    std::string error;
    if (start_background(key, std::string(title), [code] { scripting::collect_code(*code); }, [code](Session& s) { scripting::end_code(*code); s.start_waiting_code(); }, error)) return;
    scripting::collect_code(*code);
    scripting::end_code(*code);
}

void Session::start_waiting_code() {
    if (game_code_leaves()) return;  // script types ended, not the game
    if (const auto enter = std::exchange(play_enter_, nullptr)) enter(*this);
    if (schemas_next_.empty() || playing() || background_running(kSchemasJob)) return;
    const CallerMarksScope as_asked(schemas_next_caller_);
    load_edit_schemas_beside_frame(std::exchange(schemas_next_, {}), std::move(editor_next_));
    script_types_ended();  // for a load that no job runs
}

void Session::load_play_code() {
    const scripting::UnitLoad loading;
    if (!play_load_.empty() && game_code_leaves()) {
        finish_background_job(kSchemasJob);
        finish_background_job(kCodeLeavesJob);
        finish_background(play_job(kCodeJob));  // the compile that waited for it
    }
    if (!play_modules_.empty()) finish_background(play_job(kTextsJob));  // their entry runs here and may measure text
    for (const std::string& m : std::exchange(play_modules_, {})) {
        std::string e;
        if (scripts() == nullptr || !scripts()->load_module(m, e)) log(core::Severity::Error, "play", "game module " + m + ": " + e);
    }
    for (const std::string& assembly : std::exchange(play_load_, {})) {
        std::string e;
        if (scripts() == nullptr || !scripts()->load_assembly(assembly, e)) log(core::Severity::Error, "play", "game assembly " + assembly + ": " + e);
    }
}

void Session::stop() {
    platform::play_recorder().end_session(true);
    if (trace_begin_ >= 0) finish_play_trace(true);
    play_ground_.reset();
    play_waits_ = false;
    if (!playing()) return;
    platform::StepTimes times;
    const std::size_t kept_before = scripting::kept_code();
    drop_play_start();
    StateMarksScope as_player(play_caller_, true);  // the game saves at its end
    close_sequence_preview(*this);
    view_event(ViewEvent::PlayStopping);  // before the play world goes
    keep_rewind(*this);
    times.lap("the Game view");
    KeptStep kept = prepare_kept_values();
    if (!kept.parts.empty()) times.lap("the values to keep");
    play_pressed_ns_ = 0;
    scripting::forget_prepared_assemblies();
    play_load_.clear();
    play_modules_.clear();
    play_enter_ = nullptr;
    raise_end();
    warn_unstreamed();
    net_play_.reset();
    if (recorder_ != nullptr) log(core::Severity::Warning, "play", "the unfinished run recording from step " + std::to_string(recorder_->first_step()) + " is discarded");
    recorder_.reset();
    record_next_.reset();
    if (play_gc_begun_) (void)scripting::managed_control(JAGE_CONTROL_PLAY_END);
    play_gc_begun_ = false;
    const auto leaving = std::make_shared<scripting::LeavingCode>();
    if (scripts_ != nullptr && in_window()) scripts_->leave_code_to(leaving.get());
    scripts_.reset();
    leave_code(kCodeLeavesJob, "Unloading the game's code", leaving);
    if (scripting::kept_code() > kept_before)
        log(core::Severity::Info, "play", "the game's code stays loaded while a debugger is attached. Detach it in your code editor: the next Play waits for that");
    times.lap("the game's code");
    // a stopped play leaves no game code behind: the next play, local or networked, starts from none
    scripting::clear_running_code();
    core::set_game_identity({});
    scripting::bindings::reset();
    quality_closed();
    scripting::bindings::bind_assets(nullptr);
    scripting::bindings::set_host(true, false);
    replay_.reset();
    origin_.reset();
    play_entities_.clear();
    if (world_ != nullptr) {
        game_frame_.silence();
        if (audio_held_) audio::engine().set_paused(audio_paused_before_);
        audio_held_ = false;
        audio::engine().reset();  // the game's buses, groups, user volumes and music go with play mode
    }
    times.lap("the sound");
    drop_live_graphs(*this);
    sim_.reset();
    world_.reset();
    play_doc_.reset();
    play_persistent_.clear();
    play_copies_.clear();
    play_streamed_.clear();
    leave_game_name();
    as_player.end();
    times.lap("the world");
    write_kept_values(std::move(kept));
    if (!kept_values_.said.empty()) times.lap("the kept values");
    if (const SelectionMark back = std::exchange(play_return_, {}); document(back.document) != nullptr) {
        set_active(back.document);
        select(back.ids, back.primary);
    }
    // what Play changed of the view alone stays, so its steps go on in the scene
    for (PlayStep& p : std::exchange(play_undo_, {})) for (auto& effect : p.view) {
        const std::string own = std::exchange(side_, p.side);
        if (!closing_project_) (void)add_view_step(std::move(effect));
        side_ = own;
    }
    play_redo_.clear();
    step_once_ = false;
    stepped_ = false;
    if (!closing_project_) {
        std::optional<CallerMarksScope> own;  // the person's types, also when a caller without project code ends the play
        if (project_code && !project_code_open()) own.emplace(CallerMarks{});
        refresh_edit_schemas_beside_frame();
    }
    count_play(false);
    times.lap("the scene");
    log(core::Severity::Info, "play", "play mode stopped in " + times.text() + ", " + std::to_string(play_discarded_.size()) + (kept_values_.values == 0 ? " play-mode edits discarded" : " play-mode edits"));
    if (!kept_values_.said.empty()) log(kept_values_.lost.empty() ? core::Severity::Info : core::Severity::Warning, "play", kept_values_.said);  // the status bar shows the newest line
    touch("play");
}

void Session::pause(bool paused) {
    if (net_play_ != nullptr) net_play_->paused = paused;
    else if (sim::Simulation* s = simulation()) scripting::bindings::host_pause(*s, paused);
}

bool Session::paused() const noexcept {
    if (net_play_ != nullptr) return net_play_->paused;
    const sim::Simulation* s = replay_ != nullptr ? static_cast<const sim::Replay&>(*replay_).simulation() : sim_.get();
    return s != nullptr && scripting::bindings::host_paused(*s);
}

void Session::origin_shifted(const geo::OriginShift& shift, void* user) {
    Session& s = *static_cast<Session*>(user);
    // the editor camera stays on the place it showed: its position and view direction move with the scene
    float rt[3], up[3], fw[3];
    camera_axes(s.camera, rt, up, fw);
    const auto d = [](float v) { return static_cast<double>(v); };
    const core::Vec3d at = shift.map({d(s.camera.x), d(s.camera.y), d(s.camera.z)});
    const core::Vec3d dir = shift.map_direction({d(fw[0]), d(fw[1]), d(fw[2])});
    s.camera.x = static_cast<float>(at.x); s.camera.y = static_cast<float>(at.y); s.camera.z = static_cast<float>(at.z);
    s.camera.yaw = static_cast<float>(std::atan2(dir.x, -dir.z));
    s.camera.pitch = static_cast<float>(std::asin(std::clamp(dir.y, -1.0, 1.0)));
    s.camera_moved();
}

const scene::Document* Session::inspected_document() noexcept JAGE_LIFETIMEBOUND {
    if (play_doc_) return play_doc_.get();
    OpenDocument* d = active();
    return d ? d->doc.get() : nullptr;
}

// A running system can have moved the selection since Play or the last drag.
void Session::refresh_play_transform(scene::LocalId id) {
    for (const char* name : {"Transform", "AffineTransform"}) refresh_play_component(id, name);
}

namespace {
bool refers_to_entities(const schema::Type& type, int depth = 0) {
    for (const schema::Field& f : type.fields) {
        const schema::Kind kind = f.kind == schema::Kind::Buffer ? f.element : f.kind;
        if (kind == schema::Kind::EntityRef) return true;
        if (kind == schema::Kind::Struct && depth < 16)
            if (const schema::Type* nested = schema::find_type(f.type); nested && refers_to_entities(*nested, depth + 1)) return true;
    }
    return false;
}
}  // namespace

// A component with entity references keeps the play document's copy: the live row holds world ids, not local ones.
void Session::refresh_play_component(scene::LocalId id, std::string_view name) {
    if (!world_ || !play_doc_) return;
    const ecs::Entity live = play_entity(id);
    scene::Entity* e = play_doc_->find(id);
    if (!e || !world_->alive(live)) return;
    const auto it = e->components.find(std::string(name));
    const schema::Type* type = schema::find_type(name);
    if (it == e->components.end() || !type || !type->is_component || type->internal || refers_to_entities(*type)) return;
    const void* row = world_->get_read(live, type->hash);
    if (row == nullptr) return;
    core::json::Value now = schema::to_json(*type, row, scene::scene_ref_codec());
    (void)schema::carry_unknown(*type, it->second, now);  // the running world holds no field its code does not declare
    it->second = std::move(now);
}

scene::Result Session::apply_play_edit(const scene::Command& edit, PlayTouched* touched) {
    JAGE_PROFILE_ZONE("editor.play.values", "editor");
    using Kind = scene::CommandType;
    std::set<std::pair<scene::LocalId, std::string>> changes;
    std::set<scene::LocalId> reparented;
    bool hierarchy = false;
    const auto collect = [&](auto& visit, const scene::Command& c) -> void {
        if (c.type == Kind::Batch) {
            for (const auto& part : c.batch) visit(visit, part);
        } else if (c.type == Kind::SetProperty || c.type == Kind::SetComponent || c.type == Kind::RemoveComponent) {
            const std::string name = c.name.substr(0, c.name.find('/'));
            if (name != "WorldOrigin") changes.emplace(c.target, name);
        } else if (c.type == Kind::CreateEntity || c.type == Kind::DestroyEntity || c.type == Kind::Reparent || c.type == Kind::InstantiatePrefab) {
            if (c.type == Kind::Reparent) reparented.insert(c.target);
            hierarchy = true;
        }
    };
    collect(collect, edit);
    for (const auto& [id, name] : changes) {
        refresh_play_component(id, name);
        if (name == "Transform") refresh_play_component(id, "WorldPosition");
    }
    // the floating origin writes the Transform of what stands on the Earth: the edit moves its WorldPosition
    const PrefabsNow prefabs(*this);
    streaming::PrefabSource sources(*project_, prefabs.load);
    const auto earth = [&] {
        if (origin_ == nullptr || !origin_->valid()) return streaming::EarthFrame{};
        return streaming::EarthFrame{true, origin_->state().space == scene::WorldSpace::Flat, origin_->frame()};
    };
    const scene::Command command = with_earth_place(*play_doc_, sources, earth, edit);
    collect(collect, command);
    const PlayBefore before = touched != nullptr ? play_values_of(command) : PlayBefore{};
    scene::Result result = scene::apply(*play_doc_, command);
    if (!result.ok) return result;
    if (touched != nullptr) note_play_changes(before, command, *touched);
    if (hierarchy) result.warning = "The hierarchy change affects the play document only. The running hierarchy is unchanged.";
    route_origin_edit(command);
    if (!world_ || changes.empty()) return result;
    world_->advance_tick();
    bool compose = false, enabled = false;
    const auto stable = [this](scene::LocalId id) {
        const scene::Entity* e = play_doc_->find(id);
        return e ? e->stable : std::uint64_t{0};
    };
    for (const auto& [id, name] : changes) {
        const bool transform = name == "Transform" || name == "AffineTransform";
        if (transform && reparented.contains(id)) continue;
        const auto* e = play_doc_->find(id);
        const auto live = play_entity(id);
        const auto* type = schema::find_type(name);
        if (!e || !world_->alive(live) || !type || !type->is_component || type->internal) {
            result.warning = name + " changed only in the play document. No editable running component.";
            continue;
        }
        if (!e->components.contains(name)) world_->remove(live, type->hash);
        else {
            const bool had = world_->has(live, type->hash);
            const auto with = [&](const schema::Type& t) { return t.hash == type->hash; };
            if (!world_->add(live, type->hash) || scene::update_values(*world_, live, *e, with, stable) == scene::ValueUpdate::Mismatch) {
                if (!had) world_->remove(live, type->hash);
                result.warning = name + " changed only in the play document. Check component size and entity references.";
                continue;
            }
        }
        compose = compose || transform;
        enabled = enabled || name == "Enabled";
    }
    if (enabled) {
        for (const auto& [id, live] : play_entities_) {
            if (!world_->alive(live)) continue;
            bool on = true, affected = false;
            for (const scene::Entity* e = play_doc_->find(id); e; e = e->parent.valid() ? play_doc_->find(e->parent) : nullptr) {
                affected = affected || changes.contains({e->id, "Enabled"});
                const auto it = e->components.find("Enabled");
                const auto* value = it != e->components.end() ? it->second.find("value") : nullptr;
                if (value && value->type() == core::json::Type::Bool && !value->as_bool()) on = false;
            }
            if (affected) world_->set_enabled(live, on);
        }
    }
    if (compose || enabled) (void)scene::compose_scheduled(*world_);
    return result;
}

// Play-mode WorldOrigin edits use the floating origin's request and setters, never a direct write.
void Session::route_origin_edit(const scene::Command& command) {
    if (command.type == scene::CommandType::Batch) {
        for (const scene::Command& c : command.batch) route_origin_edit(c);
        return;
    }
    const bool property = command.type == scene::CommandType::SetProperty && command.name.starts_with("WorldOrigin/");
    const bool component = command.type == scene::CommandType::SetComponent && command.name == "WorldOrigin";
    if ((!property && !component) || origin_ == nullptr || play_doc_ == nullptr) return;
    const ecs::Entity e = play_entity(command.target);
    if (!e.valid() || e != origin_->entity()) return;
    const scene::Entity* doc = play_doc_->find(command.target);
    if (doc == nullptr) return;
    const auto it = doc->components.find("WorldOrigin");
    if (it == doc->components.end()) return;
    const core::json::Value& v = it->second;
    const geo::WorldOrigin now = origin_->state();
    edit_origin([&](geo::WorldOrigin& o) {
        if (const core::json::Value* ecef = v.find("ecef"); ecef != nullptr && ecef->type() == core::json::Type::Array && ecef->as_array().size() == 3) {
            const core::Vec3d target{ecef->as_array()[0].as_double(), ecef->as_array()[1].as_double(), ecef->as_array()[2].as_double()};
            if (target.x != now.ecef.x || target.y != now.ecef.y || target.z != now.ecef.z) { o.request = target; o.requested = true; }
        }
        if (const core::json::Value* r = v.find("requested"); r != nullptr && r->type() == core::json::Type::Bool && r->as_bool())
            if (const core::json::Value* q = v.find("request"); q != nullptr && q->type() == core::json::Type::Array && q->as_array().size() == 3) {
                o.request = core::Vec3d{q->as_array()[0].as_double(), q->as_array()[1].as_double(), q->as_array()[2].as_double()};
                o.requested = true;
            }
        if (const core::json::Value* f = v.find("focus"); f != nullptr && f->type() == core::json::Type::String) {
            const ecs::Entity focus = f->as_string().empty() ? ecs::kNullEntity : play_entity(scene::LocalId::parse(f->as_string()));
            o.focus.id = focus.valid() ? focus.id() : 0;
        }
        if (const core::json::Value* d = v.find("shift_distance"); d != nullptr && d->is_number()) o.shift_distance = d->as_double() < 0 ? 0 : d->as_double();
    });
}

ecs::Entity Session::play_entity(const scene::LocalId& id) const {
    const auto it = play_entities_.find(id);
    return it == play_entities_.end() ? ecs::kNullEntity : it->second;
}

std::string Session::object_name(const ecs::World& world, ecs::Entity entity) {
    const auto named = [](const scene::Document* d, scene::LocalId id) {
        const scene::Entity* e = d != nullptr && id.valid() ? d->find(id) : nullptr;
        return e != nullptr ? std::string(e->name) : std::string();
    };
    if (&world == world_.get()) {
        for (const auto& [id, live] : play_entities_) if (live == entity) return named(play_doc_.get(), id);
        return {};
    }
    EditMirror* mirror = find_edit_mirror(*this);
    const OpenDocument* shown = active();
    return mirror != nullptr && mirror->world() == &world && shown != nullptr ? named(shown->doc.get(), mirror->owner_of(entity.id())) : std::string();
}

void Session::edit_origin(const std::function<void(geo::WorldOrigin&)>& edit) {
    if (origin_ == nullptr || world_ == nullptr) return;
    const ecs::Entity e = origin_->entity();
    if (!e.valid()) return;
    const geo::WorldOrigin before = *world_->get_read<geo::WorldOrigin>(e);
    geo::WorldOrigin v = before;
    edit(v);
    const bool same = v.ecef.x == before.ecef.x && v.ecef.y == before.ecef.y && v.ecef.z == before.ecef.z && v.focus.id == before.focus.id &&
                      v.shift_distance == before.shift_distance && v.request.x == before.request.x && v.request.y == before.request.y &&
                      v.request.z == before.request.z && v.requested == before.requested && v.shifts == before.shifts && v.shifted_at == before.shifted_at;
    if (same) return;  // nothing changed: no write, and no input in a recording
    if (recorder_ != nullptr) world_->commands().set(e, v);
    else *world_->get<geo::WorldOrigin>(e) = v;
}

bool Session::play_replay(std::unique_ptr<sim::Replay> replay, std::string& error) {
    if (playing()) { error = "already playing: stop play mode first"; return false; }
    if (replay == nullptr || replay->simulation() != nullptr) { error = "the replay is built or attached already"; return false; }
    if (play_start_ != nullptr || play_ready_ || play_build_ != 0) { error = "a Play is starting: play.stop cancels it"; return false; }
    for (const SessionHook& h : session_hook_registry.all()) if (h.play_starting != nullptr) h.play_starting(*this);
    play_caller_ = CallerMarks::current().of_play();
    stop_audition(*this);
    if (!replay->build(error)) return false;
    replay_ = std::move(replay);
    play_started();
    begin_playback();
    return true;
}

// The recorded systems and bodies are the whole play's: its code and colliders are in.
bool Session::attach_replay(std::string& error) {
    std::unique_ptr<sim::Replay> replay = std::move(replay_next_);
    if (!replay->attach(*sim_, nullptr, error)) return false;
    replay_ = std::move(replay);
    begin_playback();
    return true;
}

bool Session::begin_waiting_run() {
    std::string error;
    if (replay_next_ != nullptr && !attach_replay(error)) {
        fail_play("The recording does not play back: " + error);
        return false;
    }
    if (const std::optional<sim::RecordOptions> o = std::exchange(record_next_, std::nullopt); o && !start_recording(*o, error)) log(core::Severity::Error, "play", "the run is not recorded: " + error);
    return true;
}

void Session::begin_playback() {
    replay_->simulation()->pause(true);  // the viewer starts it (play.pause, sim.run, run.seek)
    last_frame_ = sim::FrameResult{};
    end_play_steps();
    play_frames_ = 0;
    step_once_ = false;
    stepped_ = false;
    log(core::Severity::Info, "play", "playback of " + (replay_->manifest().scenario.empty() ? std::string("a recording") : replay_->manifest().scenario) + " from step " +
                                          std::to_string(replay_->first_step()) + " to " + std::to_string(replay_->last_step()));
    touch("play");
}

bool Session::start_recording(const sim::RecordOptions& o, std::string& error) {
    if (replay_ != nullptr || replay_next_ != nullptr) { error = "a playback is not recorded again: its recording exists"; return false; }
    if (world_ == nullptr || sim_ == nullptr) { error = "not playing: start play mode first"; return false; }
    if (recorder_ != nullptr) { error = "recording already, from step " + std::to_string(recorder_->first_step()); return false; }
    if (record_next_) { error = "recording already, from the play's first step on"; return false; }
    if (play_code_waits() || colliders_loading()) {
        record_next_ = o;
        touch("play");
        return true;
    }
    sim::RecordOptions with_host = o;
    if (origin_ != nullptr) with_host.host = std::string(geo::kFloatingOriginHost);  // a replay without the editor rebuilds its systems
    recorder_ = sim::Recorder::start(*sim_, nullptr, with_host, error);
    if (recorder_ == nullptr) return false;
    touch("play");
    return true;
}

bool Session::finish_recording(sim::Recording& out, std::string& error) {
    if (record_next_) { error = "the recording has not begun: it does with the play's first step"; return false; }
    if (recorder_ == nullptr) { error = "not recording"; return false; }
    const bool ok = recorder_->finish(out, error);
    recorder_.reset();
    touch("play");
    return ok;
}

std::string Session::source_path(std::string_view named) const {
    if (named.empty()) return {};
    std::string file(named);
    const std::string root = project_ != nullptr ? std::string(project_->folder()) : std::string();
    constexpr std::string_view kMapped = "/_/";  // csharp/Directory.Build.props, PathMap
    if (file.starts_with(kMapped)) {
        const std::size_t end = file.find('/', kMapped.size());
        if (root.empty() || end == std::string::npos) return {};
        const std::string inside = file.substr(end + 1);
        if (std::string_view(file).substr(kMapped.size(), end - kMapped.size()).ends_with(".Editor")) {
            const std::string at = platform::join(platform::join(root, "editor"), inside);
            if (platform::exists(at)) return at;
        }
        for (const char* folder : {"source", "", "editor"})
            if (std::string at = platform::join(platform::join(root, folder), inside); platform::exists(at)) return at;
        return {};
    }
    if (platform::is_absolute(file) || root.empty()) return platform::exists(file) ? file : std::string();
    for (const char* folder : {"", "source", "assets", "assets/ui"})
        if (std::string at = platform::join(platform::join(root, folder), file); platform::exists(at)) return at;
    return {};
}

namespace {
ToolStart ide_start(const IdeLaunch& plan, const std::string& file) {
    return ToolStart{plan.name, plan.program, plan.ide == "system" ? ToolProgram::DefaultApp : ToolProgram::Configured, plan.args, {file}, plan.terminal};
}
constexpr std::int64_t kHeardNs = 1'000'000'000;  // how long a session without frames listens for a start that fails
constexpr std::int64_t kLookNs = 100'000'000;
}  // namespace

bool Session::open_in_ide(std::string_view file, int line, std::string& error, IdeLaunch* launched, bool dry_run, bool project_written, int column) {
    if (!dry_run) step_started_editors();  // a session without frames hears here that earlier ones have ended
    return open_with(ide, file, line, column, error, launched, dry_run, project_written);
}

bool Session::open_with(std::string with, std::string_view file, int line, int column, std::string& error, IdeLaunch* launched, bool dry_run, bool project_written) {
    std::string f;
    if (!tool_file(*this, "file", file, f, error)) return false;
    const std::string root = project_ != nullptr ? std::string(project_->folder()) : std::string();
    if (!platform::exists(f)) { error = "no file " + f; return false; }
    if (!platform::is_absolute(f)) f = platform::absolute_path(f);
    // the files of the project, and for a typed caller source files anywhere (a package's scripts): never another program or document
    bool source = false;
    for (const std::string_view x : {".cs", ".cpp", ".hpp", ".h", ".graph.json", ".slang", ".hlsl"}) source = source || f.ends_with(x);
    if (!source && (root.empty() || !platform::detail::root_contains(platform::resolved_path(f), platform::resolved_path(root)))) {
        error = "script.open opens the project's files and source files: " + f + " is neither";
        return false;
    }
    const bool csharp = !root.empty() && f.ends_with(".cs"), supported = csharp || (!root.empty() && ide_supports(f));
    // the person's own program that cannot open the file gives it to Automatic
    std::string note;
    const auto to_automatic = [&](const std::string& why) {
        if (with != kOwnEditor) return false;
        note = own_editor_failed(ide_search.own.program, f, why, dry_run);
        with = "auto";
        return true;
    };
    // the program the user's settings give, refused before anything is written when the caller may not start it
    IdeLaunch probe;
    while (!ide_launch(with, ide_search, root, {}, f, line, probe, error, false, column)) if (!to_automatic(error)) return false;
    if (error = tool_start_refusal(*this, ide_start(probe, f)); !error.empty()) return false;
    // the IDE loads the game's project: written first, never by a dry run
    if (supported && !dry_run) {
        if (!project_written && !scripting::write_project_files(root, error)) {
            if (csharp) return false;
            log(core::Severity::Warning, "script", std::exchange(error, {}));
        }
        if (csharp && !platform::exists(platform::join(root, "cache/code/Jage.Engine.props")))
            log(core::Severity::Warning, "script", "no C# toolchain of the engine found: the code editor shows no JAGE Engine API until `jage script build` names the engine");
    }
    std::string project_file;
    if (supported)
        for (const char* dir : {"", "source"}) {
            std::vector<platform::FileInfo> entries;  // sorted by name
            if (*dir != '\0' && project_file.empty()) project_file = scripting::code_solution(root);  // the game's projects in one file
            if (!project_file.empty() || !platform::list_directory(platform::join(root, dir), entries)) continue;
            for (const char* ext : {".slnx", ".sln", ".csproj"})
                for (const platform::FileInfo& e : entries) if (project_file.empty() && !e.directory && e.name.ends_with(ext)) project_file = platform::join(platform::join(root, dir), e.name);
        }
    IdeLaunch plan;
    platform::TextOpened by;
    std::string written_for = project_written ? probe.ide : std::string();
    for (;;) {
        if (!ide_launch(with, ide_search, root, project_file, f, line, plan, error, false, column)) { if (to_automatic(error)) continue; return false; }
        // a Visual Studio this session started takes the next file itself
        if (plan.ide == "vs" && vs_pid_ != 0 && platform::process_alive(vs_pid_) && !ide_launch(with, ide_search, root, project_file, f, line, plan, error, true, column)) return false;
        if (!dry_run && supported && plan.ide != written_for) {
            std::string program, why;
            if (!tool_program(program, why)) program.clear();
            if (!write_ide_files(root, plan.ide, f, program, why)) log(core::Severity::Warning, "script", why);
            written_for = plan.ide;
        }
        plan.note = note;
        if (dry_run) { if (launched != nullptr) *launched = plan; return true; }
        ToolStart start = ide_start(plan, f);
        start.folder = root.empty() ? std::string(platform::parent_path(f)) : root;
        StartedEditor own;
        if (with == kOwnEditor) start.watch = &own.watch;
        plan.pid = start_tool(*this, start, error, &by);
        if (plan.pid == 0) { if (to_automatic(error)) continue; return false; }
        if (with == kOwnEditor && !frame_loop) {
            int code = 0;
            bool failed = own.watch.failed(code);
            while (!failed && !own.watch.over() && platform::monotonic_ns() < own.watch.started_ns + kHeardNs) {
                platform::sleep_ns(10'000'000);
                failed = own.watch.failed(code);
            }
            if (failed && to_automatic(plan.program + " ended at once with exit code " + std::to_string(code))) continue;
            own.watch.failure.clear();
            if (!own.watch.over()) started_editors_.push_back(std::move(own));
        } else if (with == kOwnEditor) {
            own.program = plan.program;
            own.file = f;
            own.line = line;
            own.column = column;
            own.caller = CallerMarks::current();
            started_editors_.push_back(std::move(own));
        }
        break;
    }
    plan.opened_in = by.program;
    if (plan.ide == "vs" && (plan.args.empty() || plan.args.front() != "/Edit")) vs_pid_ = plan.pid;
    if (launched != nullptr) *launched = plan;
    if (plan.ide == "system") log(core::Severity::Info, "script", opened_line(f, by) + "; Edit > Code Editor chooses the code editor");
    else log(core::Severity::Info, "script", "opened " + f + ":" + std::to_string(std::max(line, 1)) + " in " + plan.name);
    return true;
}

std::string Session::own_editor_failed(const std::string& program, const std::string& file, const std::string& why, bool dry_run) {
    const std::string path = program.empty() || why.find(program) != std::string::npos ? std::string() : " (" + program + ")";
    std::string text = std::string(platform::file_name(file)) + " opens with Automatic: " + why + path + "; Edit > Code Editor chooses the program";
    if (dry_run) return text;
    log(core::Severity::Warning, "script", text);
    if (!console_.empty() && console_.back().message == text) console_.back().code_editor = true;
    return text;
}

void Session::step_started_editors() {
    const std::int64_t now = platform::monotonic_ns();
    for (std::size_t i = 0; i < started_editors_.size();) {
        StartedEditor& e = started_editors_[i];
        if (now < e.look_ns) { ++i; continue; }
        e.look_ns = now + kLookNs;
        int code = 0;
        const bool failed = !e.program.empty() && e.watch.failed(code);
        if (!failed && !e.watch.over()) { ++i; continue; }
        const StartedEditor gone = std::move(e);
        started_editors_.erase(started_editors_.begin() + static_cast<std::ptrdiff_t>(i));
        if (!failed) continue;
        const CallerMarksScope as_asked(gone.caller);
        (void)own_editor_failed(gone.program, gone.file, gone.program + " ended at once with exit code " + std::to_string(code), false);
        open_automatic(gone.file, gone.line, gone.column);
    }
}

void Session::open_automatic(const std::string& file, int line, int column) {
    const auto open = [file, line, column](Session& s, bool written) {
        std::string error;
        if (!s.open_with("auto", file, line, column, error, nullptr, false, written)) s.log(core::Severity::Warning, "script", error);
    };
    // what this editor reads of the project is written on a job in a window, as script.open does for the first one
    IdeLaunch next;
    std::string error;
    if (saves_beside() && has_project() && (file.ends_with(".cs") || ide_supports(file)) && open_with("auto", file, line, column, error, &next, true, true)) {
        static std::uint64_t asked = 0;
        const auto why = std::make_shared<std::string>();
        std::string program;
        if (!tool_program(program, error)) program.clear();
        if (start_background("ide.automatic " + std::to_string(++asked), "", [root = std::string(project_folder()), ide = next.ide, file, program, why] { (void)write_ide_files(root, ide, file, program, *why); },
                             [open, why](Session& s) {
                                 if (!why->empty()) s.log(core::Severity::Warning, "script", *why);
                                 open(s, true);
                             }, error, JobPanels::Leave)) return;
    }
    open(*this, false);
}

}  // namespace jage::editor
