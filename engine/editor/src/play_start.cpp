// The start of Play in an editor with windows: which step it is in, said before the step runs (manual 14, "The start of Play").
#include <algorithm>
#include <cstdio>
#include <optional>
#include <utility>

#include "jage/core/frame_thread.hpp"
#include "jage/core/profile_stream.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/sim/sim.hpp"

#include "play_filling.hpp"

namespace jage::editor {
namespace {
constexpr std::uint32_t kShownTicks = 2;     // the tick after a frame that painted the step's name
constexpr std::string_view kOpens = "opening the world", kTypes = "loading the types of the game's components";
constexpr std::int64_t kSliceNs = 5'000'000, kClientSliceNs = 50'000'000;  // of a frame; a client waits for an answer, no picture for its frame
constexpr double kRefusalSeconds = 20;       // how long the views say why a Play did not start
constexpr std::string_view kRefused = "Play is refused: ";
std::string seconds_text(std::int64_t ns) {
    char text[32];
    std::snprintf(text, sizeof text, "%.3f s", static_cast<double>(ns) * 1e-9);
    return text;
}

// The first compiler error of a refusal, its file by name: "Game.cs(12,5): error CS1002: ; expected"; empty without one.
std::string first_error(std::string_view refusal) {
    for (const StackFrame& f : stack_frames(refusal)) {
        const std::size_t file = f.text.find(f.file);
        if (f.file.empty() || file == std::string::npos || f.text.find(": error") == std::string::npos) continue;
        const std::size_t folder = f.file.find_last_of("/\\");
        std::string said = f.text.substr(file + (folder == std::string::npos ? 0 : folder + 1));
        if (const std::size_t project = said.rfind(" ["); project != std::string::npos && said.ends_with("proj]")) said.resize(project);
        return said;
    }
    return {};
}
}  // namespace

Session::PlayStarting::PlayStarting(bool of_view) : view(of_view), work(of_view ? "Multiplayer view" : "Play", !of_view) {}

void Session::begin_play_start(std::string_view step, bool client) {
    drop_play_start();
    if (!in_window() && !client) return;
    play_start_ = std::make_unique<PlayStarting>(false);
    (void)start_step(step);
}

void Session::begin_view_start() {
    if (play_start_ != nullptr) {  // of the world shown before, or the play's own
        play_start_->missing.clear();
        start_anyway_ = false;
        return;
    }
    if (!in_window() || net_play_ == nullptr || project_ == nullptr || player::streamed_world(*project_, play_streamed()).empty()) return;
    play_start_ = std::make_unique<PlayStarting>(true);
    (void)start_step(kViewedWorld);
    touch("play");
}

// The first picture has a step of its own in the recording.
void Session::trace_start_step() {
    if (play_start_ == nullptr || trace_begin_ < 0) return;
    if (const PlayStarting& p = *play_start_; p.trace_start >= 0 && p.step != kFirstPicture)
        core::profile_point(core::TraceKind::Step, p.step, "Play start", static_cast<std::int64_t>(p.done), p.trace_start);
}

void Session::log_start_step() {
    const PlayStarting& p = *play_start_;
    trace_start_step();
    log(core::Severity::Info, "play", std::string(p.view ? "change of the viewed world: " : "start of Play: ") + p.step + ", " + seconds_text(platform::monotonic_ns() - p.began_ns) + (p.detail.empty() ? std::string() : " (" + p.detail + ")"));
}

bool Session::start_step(std::string_view step, std::uint64_t done, std::uint64_t total) {
    if (play_start_ == nullptr) return true;
    PlayStarting& p = *play_start_;
    if (p.step != step) {
        if (!p.step.empty()) log_start_step();
        p.step = std::string(step);
        p.detail.clear();
        p.missing.clear();
        p.began_ns = platform::monotonic_ns();
        p.trace_start = trace_begin_ >= 0 ? core::now() : -1;
        p.ticks = 0;
    }
    p.done = done;
    p.total = total;
    p.work.step(p.step, done, total);
    return p.ticks >= kShownTicks;
}

// What the check of the game's code took, for the start's line: the child's "check" (manual 39).
void Session::say_code_check(const core::json::Value& result) {
    const core::json::Value* c = result.find("check");
    if (c == nullptr) return;
    const auto number = [c](const char* key) { const core::json::Value* v = c->find(key); return v != nullptr && v->is_number() ? v->as_double() : 0.0; };
    const auto took = [&](const char* key) { return seconds_text(static_cast<std::int64_t>(number(key) * 1e9)); };
    start_step_detail("code check: finding its files " + took("walk_s") + ", their contents " + took("contents_s") + ", the last compile's files " + took("lists_s") + ", another build " +
                      took("lock_s") + "; read " + std::to_string(static_cast<std::int64_t>(number("read"))) + " of " + std::to_string(static_cast<std::int64_t>(number("files"))) + " files");
}

void Session::start_step_detail(std::string detail) { if (play_start_ != nullptr) play_start_->detail = std::move(detail); }

bool Session::tick_play_start() {
    if (play_start_ == nullptr) return true;
    ++play_start_->ticks;
    // the compile's process says which part of its work runs
    if (platform::OperationState build; play_build_ != 0 && operations_ != nullptr && operations_->find(play_build_, build) && !build.step.empty()) (void)start_step(build.step);
    if (!play_start_->work.cancelled()) return true;
    const bool compiles = play_build_ != 0;  // its end drops the start, in the tick that finishes the operation
    if (!compiles || !std::exchange(play_start_->cancel_asked, true)) (void)cancel_play_start();
    return compiles;
}

void Session::end_play_start() {
    if (play_start_ == nullptr) return;
    log_start_step();
    play_start_.reset();
    play_filling_.reset();
}

void Session::drop_play_start() {
    trace_start_step();
    net_opening_.reset();
    play_start_.reset();
    play_filling_.reset();
    replay_next_.reset();
    start_anyway_ = false;
}

std::string Session::play_note() const {
    if (play_start_ != nullptr) {
        const PlayStarting& p = *play_start_;
        if (!p.missing.empty()) return (p.view ? "The viewed world waits: the ground under its source does not load, chunk " : "Play waits: the ground under the start does not load, chunk ") + p.missing;
        const std::string far = p.total == 0 ? std::string() : ", " + std::to_string(std::min(p.done, p.total)) + " of " + std::to_string(p.total);
        return (p.view ? "The viewed world opens: " : "Play starts: ") + p.step + far;
    }
    if (playing() || play_refusal_.empty() || play_refused_ns_ == 0 || static_cast<double>(platform::monotonic_ns() - play_refused_ns_) * 1e-9 > kRefusalSeconds) return {};
    std::string said = play_refusal_.substr(0, play_refusal_.find('\n'));
    if (!said.ends_with(':')) return said;
    if (const std::string first = first_error(play_refusal_); !first.empty()) return std::string(kRefused) + first;
    said.back() = '.';
    return said;
}

std::string Session::step_waits_for() {
    const sim::Simulation* clock = simulation();
    const bool held = clock != nullptr && clock->held();
    if (play_start_ != nullptr && (play_waits_ || held)) return play_note();
    return held ? std::string("the ground under a streaming source is not in yet") : std::string();
}

void Session::play_start_stuck(std::string missing) { if (play_start_ != nullptr) play_start_->missing = std::move(missing); }
bool Session::play_start_is_stuck() const noexcept { return play_start_ != nullptr && !play_start_->missing.empty(); }

bool Session::start_anyway(std::string& error) {
    if (!play_start_is_stuck()) {
        error = play_start_ != nullptr ? play_note() + ": it still moves" : std::string("nothing waits for its ground");
        return false;
    }
    start_anyway_ = true;
    return true;
}

void Session::refuse_play(std::string why, core::Severity severity) {
    drop_play_start();
    play_refusal_ = std::move(why);
    play_refused_ns_ = platform::monotonic_ns();
    play_pressed_ns_ = 0;
    log(severity, "play", play_refusal_);
    finish_play_trace(severity == core::Severity::Info);
    if (severity == core::Severity::Info) await_new_script();  // a cancelled Play ended the compile a new script began
    touch("play");
}

void Session::play_not_started(const std::string& why) {
    play_from_.reset();
    refuse_play(std::string(kRefused) + why, core::Severity::Error);
}

void Session::open_networked(std::unique_ptr<NetPlay> play) {
    play_caller_ = CallerMarks::current().of_play();
    play_pressed_ns_ = platform::monotonic_ns();
    if (console_view.clear_on_play) clear_console();
    begin_play_start("opening the scene", true);
    play_refusal_.clear();
    net_opening_ = std::move(play);
    touch("play");
}

bool Session::step_networked_opening() {
    if (net_opening_ == nullptr) return false;
    JAGE_PROFILE_ZONE("editor.net_opening", "editor");
    std::string error;
    if (net_opening_->open(*this, in_window() ? kSliceNs : kClientSliceNs, error) && play_networked(std::move(net_opening_), error)) return true;
    if (!error.empty()) refuse_play(std::string(kRefused) + error, core::Severity::Error);
    return false;
}

struct Session::PlayFilling::Reading {
    jobs::Counter done;
    scene::Document doc;
    std::vector<scene::Issue> issues;
    std::string error;
    bool ok = false;
};

// The scenes a player holds after its start with the open document: every persistent one, then that one, which may be one of them.
Session::PlayFilling::PlayFilling(const Session& s, const OpenDocument& d, bool job)
    : types(schema::registration_revision()), count(d.doc->all().size()), session(s), project(*s.project()), beside(job) {
    const auto held = [this](const OpenDocument& of, std::uint32_t owner) {
        Scene& x = scenes.emplace_back();
        x.name = of.name;
        x.owner = owner;
        x.opened = of.opened;
        x.revision = of.revision;
        x.from = of.doc.get();
        return &x;
    };
    std::shared_ptr<const scene::Project> own;  // the jobs'
    bool open = false;
    for (const scene::DocumentEntry& e : project.documents()) {
        if (!e.persistent || e.kind != "scene") continue;
        const OpenDocument* const tab = e.name == d.name ? &d : s.document(e.name);
        if (tab != nullptr) {
            Scene* const x = held(*tab, scene::SceneManager::kPersistentId);
            x->open = tab == &d;
            open = open || x->open;
            continue;
        }
        Scene& x = scenes.emplace_back();
        x.name = e.name;
        x.owner = scene::SceneManager::kPersistentId;
        x.reading = std::make_shared<Reading>();
        const auto read = [name = e.name](const scene::Project& from, Reading& r) {
            r.ok = from.load_document(name, r.doc, r.issues, r.error);
            r.doc.set_name(name);
        };
        if (!beside || !jobs::started()) {
            const core::LoadWait wait("a persistent scene of a play, read by a caller that goes on with its result", e.name);
            read(project, *x.reading);
            continue;
        }
        if (own == nullptr) own = std::make_shared<const scene::Project>(project);
        jobs::JobDesc load;
        load.name = "play-persistent-scene";
        load.subsystem = "editor";
        load.background = load.top_level = load.ahead = true;  // a person waits for the play
        load.signal = &x.reading->done;
        load.fn = [read, own, into = x.reading] { read(*own, *into); };
        jobs::run(std::move(load));
    }
    if (!open) held(d, s.world_editing_ != nullptr && s.world_editing_->world == d.name ? 0 : scene::SceneManager::kFirstId)->open = true;
}

Session::PlayFilling::~PlayFilling() {
    for (Scene& s : scenes) if (s.ahead != nullptr) s.ahead->stop();
}

bool Session::PlayFilling::is_of(const OpenDocument& d) const noexcept {
    return types == schema::registration_revision() && std::all_of(scenes.begin(), scenes.end(), [&](const Scene& s) {
        const OpenDocument* const now = s.open ? &d : session.document(s.name);
        return s.reading != nullptr ? now == nullptr : now != nullptr && now->name == s.name && now->opened == s.opened && now->revision == s.revision;
    });
}

bool Session::PlayFilling::expanded() const noexcept { return std::all_of(scenes.begin(), scenes.end(), [](const Scene& s) { return s.expanded; }); }

bool Session::PlayFilling::lacks_types() const noexcept {
    return std::any_of(scenes.begin(), scenes.end(), [](const Scene& s) { return s.entities != nullptr && s.entities->lacks_types(); });
}

std::string_view Session::PlayFilling::waits_for() const noexcept {
    if (world != nullptr) return {};
    bool reads = false;
    for (const Scene& s : scenes) {
        if (s.expanded) continue;
        if (s.expansion != nullptr || s.reading == nullptr || s.reading->done.done()) return {};
        reads = true;
    }
    if (reads) return kPersistentStep;
    if (std::any_of(scenes.begin(), scenes.end(), [](const Scene& s) { return s.ahead != nullptr && !s.ahead->ready(); })) return kTilesStep;
    return counted != nullptr && !counted->load(std::memory_order_acquire) ? kOpens : std::string_view();
}

std::uint64_t Session::PlayFilling::done() const noexcept {
    const auto at = std::find_if(scenes.begin(), scenes.end(), [](const Scene& s) { return s.open; });
    if (at == scenes.end()) return 0;
    if (!at->expanded) return at->expansion != nullptr ? at->expansion->done() / 2 : 0;
    return count / 2 + (at->entities != nullptr && at->entities->total() != 0 ? (count - count / 2) * at->entities->done() / at->entities->total() : 0);
}

void Session::PlayFilling::begin_expansion(Scene& s) {
    if (s.reading != nullptr) {
        s.issues = std::move(s.reading->issues);
        s.from = &s.reading->doc;
    }
    s.expansion = std::make_unique<scene::PrefabExpansion>(*s.from, [&s, load = scene::project_prefab_loader(project, prefabs)](std::string_view path) {
        if (!s.prefabs.contains(path)) s.prefabs.emplace(path);
        return load(path);
    }, *s.doc, s.issues, &prefabs);
}

bool Session::PlayFilling::step() {
    for (Scene& s : scenes) {
        if (s.expanded || (s.reading != nullptr && s.expansion == nullptr && !s.reading->done.done())) continue;
        if (s.expansion == nullptr) {
            if (s.reading != nullptr && !s.reading->ok) {
                const scene::Issue* const fault = scene::first_fault(s.reading->issues);
                unread.push_back("persistent scene " + s.name + " is not in this play, and a player does not start without it: " + (s.reading->error.empty() && fault != nullptr ? fault->text() : s.reading->error));
                scenes.erase(std::find_if(scenes.begin(), scenes.end(), [&](const Scene& x) { return &x == &s; }));
                return false;
            }
            begin_expansion(s);
        }
        if (!s.expansion->step()) return false;
        s.expansion.reset();
        s.expanded = true;
        if (beside && jobs::started()) {
            s.ahead = std::make_shared<scene::SceneAhead>();
            s.ahead->start(project, s.doc);
        }
        return false;
    }
    if (world == nullptr) {
        if (!expanded() || waits()) return false;  // a read may have ended since the loop above
        world = std::make_unique<ecs::World>();
    }
    for (Scene& s : scenes) {
        if (s.full) continue;
        if (s.entities == nullptr) {
            scene::notify_scene_entering(*world, project, s.owner, *s.doc, s.ahead != nullptr ? s.ahead->take() : scene::SceneArrival{});
            s.entities = std::make_unique<scene::Instantiation>(*s.doc, *world, s.owner);
            s.assets = std::make_unique<scene::DocumentAssetIds>(*s.doc);
            return false;
        }
        (void)s.assets->step();
        s.full = s.entities->step();
        break;
    }
    return full = std::all_of(scenes.begin(), scenes.end(), [](const Scene& s) { return s.full; });
}

// What play() opens: the world document of an open streamed world, whichever of its chunks is active.
bool Session::fill_play_world() {
    const std::int64_t slice_ns = play_start_ != nullptr ? kSliceNs : kClientSliceNs;
    const bool first = play_filling_ == nullptr;
    if (first && !start_step(kOpens)) return false;
    if ((play_start_ == nullptr && !walk_in_background) || project_ == nullptr) return true;
    JAGE_PROFILE_ZONE("editor.play_filling", "editor");
    if (first) flush_all_world_rehomes(false);
    const OpenDocument* d = world_editing_ != nullptr && in_edited_world(active_) ? document(world_editing_->world) : active();
    if (d == nullptr) return true;
    if (play_filling_ == nullptr || !play_filling_->is_of(*d)) {
        play_filling_ = std::make_unique<PlayFilling>(*this, *d, true);
        if (d->doc->kind() == scene::DocumentKind::World && !in_edited_world(d->name) && player::streamed_world(*project_, {}).empty() && jobs::started()) {
            auto& filling = *play_filling_;
            filling.chunks = std::make_shared<player::WorldChunks>();
            filling.counted = std::make_shared<std::atomic_bool>(false);
            jobs::JobDesc job;
            job.name = "play-world-chunks";
            job.subsystem = "editor";
            job.background = job.top_level = job.ahead = true;
            job.fn = [project = *project_, name = d->name, chunks = filling.chunks, counted = filling.counted] {
                *chunks = player::world_chunks(project, name);
                counted->store(true, std::memory_order_release);
            };
            jobs::run(std::move(job));
        }
    }
    PlayFilling& f = *play_filling_;
    if (play_types_asked_ && script_types_loading()) { (void)start_step(game_code_leaves() ? kCodeLeavesStep : kTypes); return false; }
    if (f.full) return start_step(kOpens, f.count, f.count);
    const std::int64_t began = platform::monotonic_ns();
    const auto lacks = [&] { return f.lacks_types() && !play_types_asked_; };
    while (!f.step() && !f.waits() && !lacks() && platform::monotonic_ns() - began < slice_ns) {}
    if (lacks() && fetch_play_types(play_code_)) { (void)start_step(kTypes); return false; }
    if (f.full && first) return true;  // a small scene opens in the one frame
    if (f.waits()) { (void)start_step(f.waits_for()); return false; }
    f.types = schema::registration_revision();
    (void)start_step(kOpens, f.done(), f.count);
    return false;
}

bool Session::play_waits_for_job() const noexcept {
    return (play_ready_ && play_filling_ != nullptr && play_filling_->waits()) || (net_opening_ != nullptr && net_opening_->waits());
}

void Session::fail_play(std::string why) {
    finish_play_trace(false);
    stop();
    refuse_play(std::move(why), core::Severity::Error);
}

void Session::hold_play() {
    play_ready_ = play_held_ = true;
    play_refusal_.clear();
    touch("play");
}

bool Session::cancel_play_start() {
    if (play_waits()) { end_waiting("Play was cancelled", Waiting::Plays); return true; }
    if (play_build_ != 0) return operations_ != nullptr && operations_->cancel(play_build_);
    if (!play_ready_ && play_start_ == nullptr) return false;
    // without a window no start names its step: the world that fills says it
    const std::string step = play_start_ != nullptr ? play_start_->step : std::string(play_waits_for_debugger() ? kDebuggerStep : play_filling_ == nullptr ? kShaders : play_filling_->waits() ? play_filling_->waits_for() : kOpens);
    play_ready_ = play_held_ = false;
    play_write_ = PlayWrite::None;
    play_save_.reset();
    play_code_.clear();
    play_from_.reset();
    stop();
    refuse_play("Play was cancelled: " + step, core::Severity::Info);
    return true;
}
}  // namespace jage::editor
