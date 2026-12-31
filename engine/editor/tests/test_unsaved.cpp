// unsaved (manual 14, "Unsaved work"): autosave copies, recovery, the questions before work goes, files another program changed.
// The second writer is another process (session-child, main.cpp) or git, and a crash is a process killed.
#include <algorithm>
#include <functional>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <csignal>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <sys/stat.h>
#endif

#include "jage/build/build.hpp"
#include "jage/core/project_json.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/kept_store.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_lock.hpp"
#include "jage/test/git.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "held_flush.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
// ---- the shell's answers ----
struct Answers {
    ed::ReloadAnswer reload = ed::ReloadAnswer::Later;
    ed::RecoverAnswer recover = ed::RecoverAnswer::Later;
    ed::UnsavedAnswer unsaved = ed::UnsavedAnswer::Cancel;
    int reloads = 0, recovers = 0, unsaveds = 0;
    std::string text = {};  // of the last question
    void bind(ed::Session& s) {
        s.ask_reload = [this](const std::string& what, bool) { ++reloads; text = what; return reload; };
        s.ask_recover = [this](const std::string& what) { ++recovers; text = what; return recover; };
        s.ask_unsaved = [this](const std::string& what) { ++unsaveds; text = what; return unsaved; };
    }
};
constexpr auto kReload = ed::ReloadAnswer::Reload;
constexpr auto kKeepMine = ed::ReloadAnswer::KeepMine;
// ---- end of the answers ----

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value named(const char* name) { return obj({{"name", j::Value(name)}}); }
j::Value overwriting() { return obj({{"overwrite", j::Value(true)}}); }

bool create(ed::Session& s, const char* name) { return s.run("entity.create", named(name)).ok; }
bool holds(ed::Session& s, const char* name, const char* scene = "main") { const ed::OpenDocument* d = s.document(scene); return d != nullptr && d->doc->find_name(name) != nullptr; }
bool dirty(ed::Session& s, const char* scene = "main") { const ed::OpenDocument* d = s.document(scene); return d != nullptr && d->dirty; }

struct Opened {
    jage::test::TempDir dir;
    std::string root;
    Opened() : dir("unsaved", false), root(p::join(dir.path(), "game")) {
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(root, "unsaved", error));
    }
    bool open(ed::Session& s) const { std::string error; return s.open_project(root, error) && s.open_scene("main", error) != nullptr; }
    [[nodiscard]] std::string objects(const char* scene = "main") const { return p::join(root, std::string("scenes/") + scene + "/objects"); }
    // the object file on disk that holds `text`, empty when none does
    [[nodiscard]] std::string file_with(const std::string& text, const char* scene = "main") const {
        std::vector<p::FileInfo> files;
        (void)p::list_directory(objects(scene), files);
        for (const p::FileInfo& f : files) if (std::string t; p::read_text(p::join(objects(scene), f.name), t) && t.find(text) != std::string::npos) return p::join(objects(scene), f.name);
        return {};
    }
    [[nodiscard]] bool on_disk(const std::string& text, const char* scene = "main") const { return !file_with(text, scene).empty(); }
    // waits until a save has `text` at its place: new contents stand beside it first, as <file>.tmp-<step>
    [[nodiscard]] bool lands(const std::string& text, double seconds = 60) const {
        for (const jage::test::HangDeadline deadline(seconds); deadline.open(); p::sleep_ns(1'000'000))
            if (const std::string file = file_with(text); !file.empty() && file.find(".tmp-") == std::string::npos) return true;
        return false;
    }
    [[nodiscard]] std::string copies() const { return p::join(root, "cache/recovery/documents"); }
    [[nodiscard]] std::size_t sessions_with_copies() const { std::vector<p::FileInfo> f; (void)p::list_directory(copies(), f); return f.size(); }
    // the newest whole recovery copy, or the half written one; empty when there is none
    [[nodiscard]] std::string newest_copy(bool half = false) const {
        std::string newest;
        std::vector<p::FileInfo> sessions, entries;
        (void)p::list_directory(copies(), sessions);
        for (const p::FileInfo& session : sessions) {
            const std::string folder = p::join(copies(), session.name);
            (void)p::list_directory(folder, entries);
            for (const p::FileInfo& e : entries)
                if (const std::string at = p::join(folder, e.name); e.name.ends_with(".partial") == half && p::exists(p::join(at, half ? "0/objects" : "state.json")) && at > newest) newest = at;
        }
        return newest;
    }
    // whether a kept version holds `text`
    [[nodiscard]] bool kept(const std::string& text) const { return below(p::join(root, "cache/recovery/kept"), text); }
    [[nodiscard]] static bool below(const std::string& folder, const std::string& text) {
        std::vector<std::string> pending{folder};
        while (!pending.empty()) {
            const std::string at = pending.back();
            pending.pop_back();
            std::vector<p::FileInfo> files;
            (void)p::list_directory(at, files);
            for (const p::FileInfo& f : files) {
                if (f.directory) { pending.push_back(p::join(at, f.name)); continue; }
                if (std::string t; f.name != "state.json" && p::read_text(p::join(at, f.name), t) && t.find(text) != std::string::npos) return true;
            }
        }
        return false;
    }
};

// Another editor process on the project: main.cpp, session-child. Its end without `save` is a kill.
struct Other {
    p::Process process;
    std::string out;
    explicit Other(const std::string& root) {
        const std::string_view args[] = {"session-child", root};
        JAGE_CHECK(process.start(p::ProgramClass::Engine, p::executable_path(), args) && process.read_until(out, "ready\n", 60000));
    }
    ~Other() { crash(); }
    bool tell(const std::string& line) {
        out.clear();
        return process.write(line + "\n") && process.read_until(out, "\n", 60000) && out.starts_with("ok");
    }
    bool run(const char* command, const j::Value& args = j::Value(j::Object{})) {
        std::string line = std::string("run ") + command + " " + j::write(args);
        std::erase(line, '\n');
        return tell(line);
    }
    bool tick(const char* seconds) { return tell(std::string("tick ") + seconds); }
    void crash() { if (process.running()) { process.kill(); (void)process.wait(10000); } }
};

// Another process edits main and saves it.
void saved_by_another(const Opened& project, const char* entity) {
    Other other(project.root);
    JAGE_CHECK(other.run("entity.create", named(entity)) && other.run("scene.save"));
}

// A process that crashes with a recovery copy of `entity` in main.
void crash_with(const Opened& project, const char* entity) {
    Other other(project.root);
    JAGE_CHECK(other.run("entity.create", named(entity)) && other.tick("1.1"));
}

bool git(const std::string& repo, std::initializer_list<std::string_view> args) {
    const std::vector<std::string_view> a(args);
    p::ProcessResult r;
    return p::run_process(p::ProgramClass::Toolchain, "git", a, r, repo) && r.exit_code == 0;
}

bool rename_entity(const Opened& project, const std::string& from, const std::string& to) {
    const std::string file = project.file_with(from);
    std::string text;
    if (file.empty() || !p::read_text(file, text)) return false;
    text.replace(text.find(from), from.size(), to);
    return p::write_text(file, text);
}

// Every file below a folder with its bytes; the temporary ones, whole and half written, are counted and left out.
struct Below {
    std::map<std::string, std::string> files;
    std::size_t whole = 0, half = 0;
    explicit Below(const std::string& folder) {
        constexpr std::string_view mark = ".tmp-";
        std::vector<std::string> pending{folder};
        while (!pending.empty()) {
            const std::string at = pending.back();
            pending.pop_back();
            std::vector<p::FileInfo> all;
            (void)p::list_directory(at, all);
            for (const p::FileInfo& f : all) {
                const std::string file = p::join(at, f.name);
                if (f.directory) pending.push_back(file);
                else if (const std::size_t first = f.name.find(mark); first == std::string::npos) (void)p::read_text(file, files[file]);
                else ++(f.name.find(mark, first + 1) == std::string::npos ? whole : half);
            }
        }
    }
};

struct Strokes : ed::UnsavedWork {
    std::string name;
    std::size_t items = 2, saves = 0, discards = 0, overwrites = 0;
    std::vector<std::string> outside;
    bool readable = true;
    explicit Strokes(std::string n = "terrain") : name(std::move(n)) {}
    std::string_view kind() const noexcept override { return name; }
    std::size_t count(std::string_view) const override { return items; }
    std::string describe(std::string_view) const override { return name + " of 2 chunks"; }
    bool save(std::string_view, std::string&) override { saves += items != 0 ? 1 : 0; items = 0; return true; }
    bool check_discard(std::string_view, bool, std::string& error) const override { if (!readable) error = "a copy is not readable"; return readable; }
    std::vector<std::string> changed_outside(std::string_view) const override { return outside; }
    bool discard(std::string_view, bool overwrite, std::string& error) override {
        if (!outside.empty() && !overwrite) { error = outside.front(); return false; }
        ++discards;
        overwrites += overwrite ? 1 : 0;
        items = 0;
        return true;
    }
};
Strokes& add_strokes(ed::Session& s, std::string kind = "terrain") {
    auto own = std::make_unique<Strokes>(std::move(kind));
    Strokes& strokes = *own;
    s.add_unsaved_work(std::move(own));
    return strokes;
}
}  // namespace

// Bug: autosave wrote the scene files five seconds after the last edit, so no saved state was left to go back to
JAGE_TEST(unsaved, autosave_writes_beside_the_scene_and_only_save_changes_it) {
    const Opened project;
    ed::Session s;
    s.autosave_quiet_seconds = 1;
    JAGE_CHECK(project.open(s) && create(s, "Autosaved"));
    s.tick(1.1f);
    JAGE_CHECK(dirty(s) && !project.on_disk("Autosaved"));
    std::vector<p::FileInfo> sessions, copies;
    JAGE_CHECK(p::list_directory(project.copies(), sessions) && sessions.size() == 1);
    for (int i = 0; i < 5; ++i) { JAGE_CHECK(create(s, "More")); s.tick(1.1f); }
    if (!sessions.empty()) JAGE_CHECK(p::list_directory(p::join(project.copies(), sessions.front().name), copies));
    JAGE_CHECK(std::count_if(copies.begin(), copies.end(), [](const p::FileInfo& f) { return f.directory; }) == 3);
    JAGE_CHECK(s.run("scene.save").ok && project.on_disk("Autosaved") && project.sessions_with_copies() == 0);
}

// A drive that dropped out leaves a plain folder of the disk below at its path, or none: nothing of the project is written there
JAGE_TEST(unsaved, nothing_is_written_while_the_drive_of_the_project_is_not_there) {
    const Opened project;
    Answers a;
    ed::Session s;
    a.bind(s);
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(project.open(s) && create(s, "OnTheDrive"));
    const std::string folder(s.project()->folder());
    const auto refused = [&](const char* why) {
        const ed::CommandResult saved = s.run("scene.save");
        error.clear();
        const bool copied = s.write_recovery_copy(error);
        std::printf("    %s\n    %s\n", saved.error.c_str(), error.c_str());
        return !saved.ok && !copied && saved.error.find(why) != std::string::npos && error.find(why) != std::string::npos && dirty(s);
    };
    // another disk answers at the path, with a folder of that name anybody may write to
    p::detail::set_volume(folder, "another disk");
    JAGE_CHECK(refused("another drive") && s.recovery_folder().empty() && project.file_with("OnTheDrive").empty());
    s.check_disk();
    JAGE_CHECK(!s.reload_scene("main", error) && holds(s, "OnTheDrive") && a.reloads == 0);
    p::detail::set_volume({}, {});
    JAGE_CHECK(s.write_recovery_copy(error) && !s.recovery_folder().empty());
    // nothing is at the path, and the folder above it may be written to
    JAGE_CHECK(create(s, "Second"));
#if defined(_WIN32)
    p::detail::set_gone_folder(folder);
#else
    JAGE_CHECK(p::rename(folder, folder + "-away"));
#endif
    JAGE_CHECK(refused("is not there") && !p::exists(folder));
    s.check_disk();
    JAGE_CHECK(a.reloads == 0 && !p::exists(folder));
#if defined(_WIN32)
    p::detail::set_gone_folder({});
#else
    JAGE_CHECK(p::rename(folder + "-away", folder));
#endif
    // the drive is back: the work was never given up
    JAGE_CHECK(s.write_recovery_copy(error) && s.run("scene.save").ok && !project.file_with("OnTheDrive").empty() && !project.file_with("Second").empty() && !dirty(s));
}

// A link that comes into the objects folder while the scene is open: one that leads out of the project stays, as one that was there when the
// scene was opened does, and a save is not refused over it
JAGE_TEST(unsaved, a_link_in_the_objects_folder_holds_no_save) {
    for (const bool outside : {false, true}) {
        const Opened project;
        saved_by_another(project, "Here");
        const std::string target = p::join(outside ? std::string(project.dir.path()) : project.root, "elsewhere.json"), link = p::join(project.objects(), "linked.json");
        ed::Session s;
        JAGE_CHECK(project.open(s) && p::write_text(target, "{}\n"));
        if (!p::create_symlink(target, link)) { std::printf("    skipped: this system makes no file link without a privilege\n"); return; }
        for (const char* name : {"Edit", "Again"}) {
            const bool made = create(s, name);
            const ed::CommandResult saved = s.run("scene.save");
            if (!saved.ok) std::printf("    %s\n", saved.error.c_str());
            std::string now;
            JAGE_CHECK(made && saved.ok && !dirty(s) && project.on_disk(name) && p::is_link(link) == outside && p::read_text(target, now) && now == "{}\n");
        }
    }
}

// An object whose file is a link to one elsewhere in the project: a save puts a file of its own there, a removal takes the link away
JAGE_TEST(unsaved, an_object_whose_file_is_a_link_is_saved_and_removed_and_what_it_names_stays) {
    for (const bool removed : {false, true}) {
        const Opened project;
        saved_by_another(project, "Linked");
        const std::string file = project.file_with("Linked"), target = p::join(project.root, "shared.json");
        std::string text, now;
        JAGE_CHECK(p::read_text(file, text) && p::write_text(target, text) && p::remove_file(file));
        if (!p::create_symlink(target, file)) { std::printf("    this system makes no symbolic links here\n"); return; }
        ed::Session s;
        JAGE_CHECK(project.open(s) && holds(s, "Linked"));
        const j::Value id(std::string(p::file_name(file)).substr(0, p::file_name(file).size() - 5));
        JAGE_CHECK((removed ? s.run("entity.delete", obj({{"id", id}})) : s.run("entity.rename", obj({{"id", id}, {"name", j::Value("Renamed")}}))).ok);
        const ed::CommandResult saved = s.run("scene.save");
        if (!saved.ok) std::printf("    %s\n", saved.error.c_str());
        JAGE_CHECK(saved.ok && !dirty(s) && !p::is_link(file) && p::exists(file) != removed && project.on_disk("Renamed") != removed);
        JAGE_CHECK(p::read_text(target, now) && now == text);
    }
}

// Bug: after a crash the next open deleted the journal and offered nothing
JAGE_TEST(unsaved, a_killed_session_is_offered_and_recovered_unsaved) {
    const Opened project;
    crash_with(project, "Lost");
    ed::Session s;
    Answers a;
    a.bind(s);
    a.recover = ed::RecoverAnswer::Keep;
    JAGE_CHECK(project.open(s) && a.recovers == 1 && a.text.find("main, 1 edit, 0 minutes ago") != std::string::npos);
    JAGE_CHECK(holds(s, "Lost") && dirty(s) && !project.on_disk("Lost") && s.recoverable().empty());
    JAGE_CHECK(s.run("scene.save").ok && project.on_disk("Lost"));
    // a project a client opened in a window asks nobody, also once its scenes are open
    crash_with(project, "Quiet");
    ed::Session window;
    Answers none;
    none.bind(window);
    window.frame_loop = true;
    {
        const jage::core::McpCallScope call;
        JAGE_CHECK(project.open(window));
    }
    window.offer_recovery();
    JAGE_CHECK(none.recovers == 0 && window.recoverable().size() == 1);
    window.frame_loop = false;
    JAGE_CHECK(window.run("project.recover", obj({{"choice", j::Value("restore")}})).ok);
    window.shutdown();
    // without a window the copies stay until project.recover decides, and a discarded one is kept aside
    crash_with(project, "Later");
    ed::Session headless;
    JAGE_CHECK(project.open(headless) && !holds(headless, "Later") && headless.recoverable().size() == 1);
    JAGE_CHECK(headless.run("project.recover", obj({{"choice", j::Value("restore")}})).ok && headless.recoverable().empty() && !holds(headless, "Later") && project.kept("Later"));
}

// An editor killed inside a save, some new contents whole and some half written. This engine clears them as it takes the save back; where an
// engine that knows no such files ended the save's entry, they lie there until a window opens the project.
JAGE_TEST(unsaved, what_a_killed_save_left_beside_the_files_goes_with_the_next_opening) {
    for (const bool older : {false, true}) {
        const Opened project;
        const std::string scenes = p::join(project.root, "scenes"), store = p::join(project.root, "cache/recovery/kept");
        const Below before(scenes);
        {
            Other other(project.root);
            for (const char* name : {"One", "Two", "Three", "Four", "Five"}) JAGE_CHECK(other.run("entity.create", named(name)));
            JAGE_CHECK(other.tell("hold-beside 2") && other.process.write("run scene.save {}\n"));
            const jage::test::HangDeadline wait(60);
            for (bool there = false; !there && wait.open(); p::sleep_ns(10'000'000)) { const Below now(scenes); there = now.whole >= 2 && now.half >= 1; }
            other.crash();
        }
        const Below killed(scenes);
        const std::size_t beside = killed.whole + killed.half;
        std::printf("    killed with %zu whole and %zu half written\n", killed.whole, killed.half);
        JAGE_CHECK(killed.whole >= 2 && killed.half >= 1 && killed.files == before.files);
        if (older) {
            const ed::KeptStore kept(store);
            const std::vector<std::string> open = kept.marked(ed::KeptStore::Mark::Open);
            JAGE_CHECK(open.size() == 1);
            if (open.size() != 1) return;
            const std::string journal = p::join(kept.path(open.front()), "journal.json");
            std::string text;
            j::Value v;
            j::ParseError error;
            JAGE_CHECK(p::read_text(journal, text) && j::parse(text, v, error));
            v.set("state", j::Value("rolled back"));
            JAGE_CHECK(p::write_text(journal, j::write(v)) && kept.unmark(open.front()));
        }
        ed::Session s;
        JAGE_CHECK(project.open(s));
        const Below opened(scenes);
        JAGE_CHECK(opened.whole + opened.half == (older ? beside : 0));
        s.clear_leftovers();
        const jage::test::HangDeadline wait(60);
        for (; s.background_running("leftover-files") && wait.open(); p::sleep_ns(1'000'000)) {
            JAGE_CHECK(std::ranges::none_of(s.running_work(), [](const ed::Session::RunningWork& w) { return w.id.find("leftover") != std::string::npos; }));
            s.tick(0.016f);
        }
        const Below cleared(scenes);
        JAGE_CHECK(cleared.whole + cleared.half == 0 && cleared.files == before.files);
        const std::string said = "removed " + std::to_string(beside) + " unfinished files";
        const auto lines = std::ranges::count_if(s.console(), [](const ed::ConsoleEntry& e) { return e.message.find("unfinished file") != std::string::npos; });
        JAGE_CHECK(lines == (older ? 1 : 0));
        JAGE_CHECK(!older || std::ranges::any_of(s.console(), [&](const ed::ConsoleEntry& e) { return e.message.starts_with(said); }));
    }
}

// The editor ends by a check of the standard library (manual 01, "Standard library checks"): the next start offers the edit
JAGE_TEST(unsaved_check, an_editor_that_reads_past_the_end_ends_and_the_next_start_offers_its_edit) {
    const Opened project;
    {
        Other other(project.root);
        JAGE_CHECK(other.run("entity.create", named("Lost")) && other.tick("1.1"));
        other.out.clear();
        JAGE_CHECK(other.process.write("past-the-end\n") && !other.process.read_until(other.out, "\n", 60000));
        const int code = other.process.wait(60000);
        JAGE_CHECK(other.process.exited() && code != 0 && other.out.empty());
#if !defined(_WIN32)
        JAGE_CHECK(other.process.term_signal() == SIGABRT);
#endif
    }
    ed::Session s;
    Answers a;
    a.bind(s);
    a.recover = ed::RecoverAnswer::Keep;
    JAGE_CHECK(project.open(s) && a.recovers == 1 && holds(s, "Lost") && dirty(s) && !project.on_disk("Lost"));
}

JAGE_TEST(unsaved, a_running_sessions_copies_are_not_offered_to_another) {
    const Opened project;
    Other running(project.root);
    JAGE_CHECK(running.run("entity.create", named("Mine")) && running.tick("1.1"));
    ed::Session second;
    JAGE_CHECK(project.open(second) && project.sessions_with_copies() == 1 && second.recoverable().empty());
}

// Recover after a pull, and the next save overwrote the pulled scene without a question
JAGE_TEST(unsaved, m2_recovered_work_does_not_overwrite_files_that_changed_after_the_copy) {
    const Opened project;
    crash_with(project, "Lost");
    saved_by_another(project, "Pulled");
    ed::Session s;
    JAGE_CHECK(project.open(s) && s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(s, "Lost"));
    JAGE_CHECK(!s.run("scene.save").ok && project.on_disk("Pulled"));
    // told to, the save replaces the pulled files and keeps them first
    JAGE_CHECK(s.run("scene.save", overwriting()).ok && project.on_disk("Lost") && !project.on_disk("Pulled") && project.kept("Pulled"));
}

// Later, work on, save; the next start offered the old copy over the newer saved scene
JAGE_TEST(unsaved, m2_an_old_copy_answered_later_does_not_overwrite_the_scene_saved_since) {
    const Opened project;
    crash_with(project, "Old");
    {
        Other later(project.root);  // no window: the same as Later
        JAGE_CHECK(later.run("entity.create", named("Newer")) && later.run("scene.save"));
    }
    ed::Session s;
    Answers a;
    a.bind(s);
    a.recover = ed::RecoverAnswer::Keep;
    JAGE_CHECK(project.open(s) && a.recovers == 1 && a.text.find("changed after this copy") != std::string::npos && holds(s, "Old"));
    s.ask_reload = nullptr;
    JAGE_CHECK(!s.run("scene.save").ok && project.on_disk("Newer"));
}

// A and B edited and copied, A saved, crash: the copy put the older A over the saved one
JAGE_TEST(unsaved, m2_a_scene_saved_after_the_copy_is_not_replaced_by_its_older_version) {
    const Opened project;
    {
        Other other(project.root);
        JAGE_CHECK(other.run("scene.new", obj({{"name", j::Value("second")}})) && other.run("entity.create", named("SecondEdit")));
        JAGE_CHECK(other.run("scene.activate", named("main")) && other.run("entity.create", named("First")) && other.tick("1.1"));
        JAGE_CHECK(other.run("entity.create", named("FirstSaved")) && other.run("scene.save", named("main")));
    }
    ed::Session s;
    JAGE_CHECK(project.open(s) && s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok);
    JAGE_CHECK(holds(s, "SecondEdit", "second") && holds(s, "FirstSaved") && s.run("scene.save-all").ok);
    JAGE_CHECK(project.on_disk("FirstSaved") && project.on_disk("SecondEdit", "second"));
}

// project.recover replaced the open unsaved edits without a refusal
JAGE_TEST(unsaved, m3_recover_refuses_while_the_scene_is_open_with_unsaved_edits) {
    const Opened project;
    crash_with(project, "Lost");
    ed::Session s;
    JAGE_CHECK(project.open(s) && create(s, "Open"));
    JAGE_CHECK(!s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(s, "Open") && s.recoverable().size() == 1);
    JAGE_CHECK(s.run("scene.close", obj({{"discard", j::Value(true)}})).ok && project.kept("Open"));
    JAGE_CHECK(s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(s, "Lost"));
}

// Of two crashed sessions Recover opened one copy of the scene and deleted the other
JAGE_TEST(unsaved, m3_of_two_crashes_the_newest_opens_and_the_older_one_is_kept) {
    const Opened project;
    crash_with(project, "FirstCrash");
    crash_with(project, "SecondCrash");
    ed::Session s;
    JAGE_CHECK(project.open(s) && s.recoverable().size() == 2 && s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok);
    JAGE_CHECK(holds(s, "SecondCrash") && project.kept("FirstCrash") && s.recoverable().empty());
    // the kept one opens by its id, and the version it replaces is kept in turn
    const ed::CommandResult listed = s.run("project.recover");
    const j::Value* kept = listed.value.find("kept");
    JAGE_CHECK(kept != nullptr && kept->as_array().size() == 1);
    if (kept == nullptr || kept->as_array().empty()) return;
    JAGE_CHECK(s.run("project.recover", obj({{"from", *kept->as_array()[0].find("id")}})).ok && holds(s, "FirstCrash") && dirty(s) && project.kept("SecondCrash"));
}

// An object file with conflict markers was left out by Reload and deleted by the next save
JAGE_TEST(unsaved, m4_a_reload_of_a_merge_conflict_keeps_the_open_scene_and_the_conflict) {
    const jage::test::GitIsolation isolated;
    const Opened project;
    saved_by_another(project, "Shared");
    const std::string& repo = project.root;
    JAGE_CHECK(git(repo, {"init", "-q", "-b", "main"}) && git(repo, {"config", "user.email", "test@jage"}) && git(repo, {"config", "user.name", "jage test"}));
    JAGE_CHECK(git(repo, {"add", "project.json", "scenes"}) && git(repo, {"commit", "-q", "-m", "base"}));
    JAGE_CHECK(git(repo, {"checkout", "-q", "-b", "theirs"}) && rename_entity(project, "Shared", "Theirs") && git(repo, {"commit", "-q", "-am", "theirs"}));
    JAGE_CHECK(git(repo, {"checkout", "-q", "main"}) && rename_entity(project, "Shared", "Ours") && git(repo, {"commit", "-q", "-am", "ours"}));
    ed::Session s;
    Answers a;
    a.reload = kReload;
    JAGE_CHECK(project.open(s) && holds(s, "Ours"));
    a.bind(s);
    JAGE_CHECK(!git(repo, {"merge", "-q", "theirs"}) && project.on_disk("<<<<<<<"));
    s.check_disk();
    JAGE_CHECK(a.reloads == 1 && holds(s, "Ours"));
    // any edit and a save: the conflict stays for the person who resolves it
    s.ask_reload = nullptr;
    JAGE_CHECK(create(s, "Edit") && !s.run("scene.save").ok && project.on_disk("<<<<<<<") && project.on_disk("Theirs"));
    JAGE_CHECK(!s.run("scene.reload", obj({{"discard", j::Value(true)}})).ok && holds(s, "Edit") && dirty(s));
    // resolved, the reload takes it
    const std::string conflicted = project.file_with("<<<<<<<");
    JAGE_CHECK(git(repo, {"checkout", "-q", "--theirs", "--", "scenes"}) && !conflicted.empty());
    JAGE_CHECK(s.run("scene.reload", obj({{"discard", j::Value(true)}})).ok && holds(s, "Theirs") && project.kept("Edit"));
}

// Markers in scene.json failed the reload, and the next save overwrote the merge without a question
JAGE_TEST(unsaved, m4_a_failed_reload_leaves_the_next_save_asking) {
    const Opened project;
    ed::Session s;
    Answers a;
    a.reload = kReload;
    JAGE_CHECK(project.open(s) && create(s, "Mine"));
    a.bind(s);
    const std::string scene = p::join(project.root, "scenes/main/scene.json");
    std::string text;
    JAGE_CHECK(p::read_text(scene, text) && p::write_text(scene, "<<<<<<< HEAD\n" + text + "=======\n" + text + ">>>>>>> theirs\n"));
    s.check_disk();
    JAGE_CHECK(a.reloads == 1 && holds(s, "Mine") && dirty(s));
    s.ask_reload = nullptr;
    std::string after;
    JAGE_CHECK(!s.run("scene.save").ok && p::read_text(scene, after) && after.starts_with("<<<<<<<"));
}

// A scene opened with an object that cannot be read: a save would delete that file
JAGE_TEST(unsaved, m4_a_save_leaves_an_object_file_it_could_not_read_as_it_is_and_names_it) {
    const Opened project;
    saved_by_another(project, "Broken");
    const std::string file = project.file_with("Broken");
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && p::write_text(file, "<<<<<<< HEAD\n" + text));
    // a file the scene lists that is not there: no save has it to name
    saved_by_another(project, "Missing");
    const std::string missing = project.file_with("Missing");
    JAGE_CHECK(!missing.empty() && missing != file && p::remove_file(missing));
    ed::Session s;
    const auto as_it_was = [&] { std::string now; return p::read_text(file, now) && now == "<<<<<<< HEAD\n" + text; };
    const auto named = [&] {
        std::uint32_t times = 0;
        for (const ed::ConsoleEntry& e : s.console()) if (e.severity == jage::core::Severity::Warning && e.message.find("is saved, but not objects/" + std::string(p::file_name(file)) + ": ") != std::string::npos) times += e.count;
        return times;
    };
    JAGE_CHECK(project.open(s) && create(s, "Edit") && s.run("scene.save").ok && !dirty(s) && project.on_disk("Edit") && as_it_was() && named() == 1);
    // an attached client that overwrites
    JAGE_CHECK(create(s, "Second") && s.run("scene.save", overwriting()).ok && project.on_disk("Second") && as_it_was() && named() == 2);
    // repaired and loaded again, the object is back beside the edits
    JAGE_CHECK(p::write_text(file, text) && s.run("scene.reload").ok && holds(s, "Broken") && holds(s, "Second"));
}

// Bug: opened without the game's code, every object with one of its components was a line of its own
JAGE_TEST(unsaved, components_no_loaded_code_knows_are_one_line_per_type_and_a_save_keeps_every_byte) {
    const Opened project;
    constexpr int kObjects = 300;
    const std::string dir = std::string(p::parent_path(project.objects()));
    std::vector<jage::scene::Issue> issues;
    {
        jage::scene::Document d;
        JAGE_CHECK(d.load(dir, issues));
        j::Value ore, vein;
        j::ParseError e;
        JAGE_CHECK(j::parse(R"({"grade": 0.10000000149011612, "seed": 18446744073709551615, "offset": -9007199254740993, "tiny": 1e-30, "tags": [], "note": "K\u00f6nig \"A\"\n", "owner": null, "nested": {"z": 1.0, "a": [1, 2.5, true, {}]}})", ore, e));
        JAGE_CHECK(j::parse(R"({"depth": 3})", vein, e));
        for (int i = 0; i < kObjects; ++i) {
            jage::scene::Entity& o = d.create("Rock " + std::to_string(i), {});
            o.components["NobodysOre"] = ore;
            if (i % 3 == 0) o.components["NobodysVein"] = vein;
        }
        JAGE_CHECK(d.save(dir, issues));
    }
    const auto files = [&] {
        std::map<std::string, std::string> out;
        std::vector<p::FileInfo> list;
        JAGE_CHECK(p::list_directory(project.objects(), list));
        for (const p::FileInfo& f : list) JAGE_CHECK(p::read_text(p::join(project.objects(), f.name), out[f.name]));
        return out;
    };
    const std::map<std::string, std::string> before = files();
    const std::string touched(p::file_name(project.file_with("\"Rock 7\"")));
    ed::Session s;
    JAGE_CHECK(project.open(s));
    std::vector<std::string> lines;
    for (const ed::ConsoleEntry& e : s.console()) if (e.message.find("nknown component") != std::string::npos) lines.push_back(e.message);
    for (const std::string& l : lines) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(lines.size() == 2 && lines[0].find("NobodysOre on 300 objects") != std::string::npos && lines[1].find("NobodysVein on 100 objects") != std::string::npos);
    const jage::scene::Entity* rock = s.active()->doc->find_name("Rock 7");
    JAGE_CHECK(rock != nullptr && s.run("entity.rename", obj({{"id", j::Value(rock->id.str())}, {"name", j::Value("Stone 7")}})).ok && create(s, "Edit") && s.run("scene.save").ok);
    std::map<std::string, std::string> after = files();
    JAGE_CHECK(after.size() == before.size() + 1);
    std::size_t kept = 0;
    for (const auto& [name, text] : before) if (name != touched && after[name] == text) ++kept;
    JAGE_CHECK(kept == before.size() - 1);
    // of the renamed object only the name differs
    std::string renamed = before.at(touched);
    renamed.replace(renamed.find("Rock 7"), 6, "Stone 7");
    JAGE_CHECK(after[touched] == renamed);
}

// The recovery copy of a scene has no file the scene did not load: the save after it leaves such a file alone all the same
JAGE_TEST(unsaved, a_save_after_a_recovery_keeps_an_object_file_the_scene_did_not_load) {
    const Opened project;
    saved_by_another(project, "Original");
    const std::string copy = p::join(project.objects(), "copied.json");
    std::string text, now;
    JAGE_CHECK(p::read_text(project.file_with("Original"), text) && p::write_text(copy, text));
    crash_with(project, "Lost");
    ed::Session s;
    JAGE_CHECK(project.open(s) && s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(s, "Lost") && holds(s, "Original"));
    JAGE_CHECK(s.run("scene.save", overwriting()).ok && project.on_disk("Lost") && p::read_text(copy, now) && now == text);
}

// Bug: after a recovery the save removed a stale file whose object is under another one, and a drag to the top wrote over it
JAGE_TEST(unsaved, a_save_after_a_recovery_keeps_the_stale_file_of_an_object_under_another_one) {
    for (const bool from_kept : {false, true}) {
        const Opened project;
        saved_by_another(project, "Root");
        saved_by_another(project, "Child");
        const std::string stale = project.file_with("Child"), folder = p::join(project.root, "scenes/main");
        std::string text, now;
        jage::scene::LocalId child;
        {
            jage::scene::Document d;
            std::vector<jage::scene::Issue> issues;
            JAGE_CHECK(p::read_text(stale, text) && d.load(folder, issues));
            child = d.find_name("Child")->id;
            JAGE_CHECK(d.reparent(child, d.find_name("Root")->id, 0) && d.save(folder, issues) && !p::exists(stale) && p::write_text(stale, text));
        }
        crash_with(project, "Lost");
        ed::Session s;
        JAGE_CHECK(project.open(s));
        if (from_kept) {
            JAGE_CHECK(s.run("project.recover", obj({{"choice", j::Value("restore")}})).ok);
            const ed::CommandResult listed = s.run("project.recover");
            const j::Value* kept = listed.value.find("kept");
            JAGE_CHECK(kept != nullptr && !kept->as_array().empty() && s.run("project.recover", obj({{"from", *kept->as_array()[0].find("id")}})).ok);
        } else {
            JAGE_CHECK(s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok);
        }
        JAGE_CHECK(holds(s, "Lost") && holds(s, "Child"));
        const ed::CommandResult up = s.run("entity.reparent", obj({{"id", j::Value(child.str())}, {"parent", j::Value("")}}));
        JAGE_CHECK(!up.ok && up.error.find("objects/" + child.str() + ".json") != std::string::npos);
        JAGE_CHECK(s.run("scene.save", overwriting()).ok && project.on_disk("Lost") && p::read_text(stale, now) && now == text);
        JAGE_CHECK(std::ranges::any_of(s.console(), [&](const ed::ConsoleEntry& e) { return e.message.find("is saved, but not objects/" + child.str() + ".json") != std::string::npos; }));
        // beside such a file the scene still reloads; with it out of the way the object goes to the top
        JAGE_CHECK(s.run("scene.reload").ok && holds(s, "Lost") && p::remove_file(stale) && s.run("scene.reload").ok);
        JAGE_CHECK(s.run("entity.reparent", obj({{"id", j::Value(child.str())}, {"parent", j::Value("")}})).ok && s.run("scene.save").ok && p::exists(stale));
    }
}

// Bug: an object that a merge took from its parent's file into one that does not read was gone after a reload, and only the log said so
JAGE_TEST(unsaved, a_reload_that_would_lose_an_open_object_under_another_one_is_refused) {
    const Opened project;
    saved_by_another(project, "Root");
    saved_by_another(project, "Child");
    const std::string root_file = project.file_with("Root"), own_file = project.file_with("Child"), folder = p::join(project.root, "scenes/main");
    std::string alone, own;
    JAGE_CHECK(p::read_text(root_file, alone) && p::read_text(own_file, own));
    {
        jage::scene::Document d;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(d.load(folder, issues) && d.reparent(d.find_name("Child")->id, d.find_name("Root")->id, 0) && d.save(folder, issues) && !p::exists(own_file));
    }
    ed::Session s;
    JAGE_CHECK(project.open(s) && holds(s, "Child"));
    // the merge: the root without the child, and the child's file with conflict marks
    JAGE_CHECK(p::write_text(root_file, alone) && p::write_text(own_file, "<<<<<<< HEAD\n" + own));
    const ed::CommandResult refused = s.run("scene.reload");
    JAGE_CHECK(!refused.ok && refused.error.find(p::file_name(own_file)) != std::string::npos && holds(s, "Child"));
    JAGE_CHECK(p::write_text(own_file, own) && s.run("scene.reload").ok && holds(s, "Child"));
}

// Bug: after a recovery Keep Mine removed an object file that had been repaired since, and the question did not name it
JAGE_TEST(unsaved, the_questions_after_a_recovery_name_the_file_repaired_since) {
    const Opened project;
    saved_by_another(project, "Broken");
    const std::string file = project.file_with("Broken"), name = "objects/" + std::string(p::file_name(file));
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && p::write_text(file, "<<<<<<< HEAD\n" + text));
    crash_with(project, "Lost");
    JAGE_CHECK(p::write_text(file, text));
    ed::Session s;
    Answers a;
    a.recover = ed::RecoverAnswer::Keep;
    a.bind(s);
    JAGE_CHECK(project.open(s) && a.recovers == 1 && a.text.find(name + " changed after this copy") != std::string::npos && holds(s, "Lost"));
    (void)s.run("scene.save");
    std::printf("    %s\n", a.text.c_str());
    JAGE_CHECK(a.reloads >= 1 && a.text.find("removes " + name) != std::string::npos && p::exists(file));
}

// Bug: one copied file under objects/ made every reload impossible, and a file that broke after its object was deleted stayed without a word
JAGE_TEST(unsaved, a_reload_goes_beside_a_copied_file_and_a_save_names_a_file_that_broke_since) {
    const Opened project;
    saved_by_another(project, "Original");
    saved_by_another(project, "Doomed");
    std::string text;
    ed::Session s;
    JAGE_CHECK(project.open(s) && p::read_text(project.file_with("Original"), text) && p::write_text(p::join(project.objects(), "Original copy.json"), text));
    JAGE_CHECK(s.run("scene.reload").ok && holds(s, "Original") && holds(s, "Doomed"));
    const std::string doomed = project.file_with("Doomed");
    const jage::scene::Entity* e = s.active()->doc->find_name("Doomed");
    JAGE_CHECK(e != nullptr && s.run("entity.delete", obj({{"id", j::Value(e->id.str())}})).ok && p::write_text(doomed, "{ \"id\": "));
    JAGE_CHECK(s.run("scene.save", overwriting()).ok && p::exists(doomed));
    const std::string name(p::file_name(doomed));
    JAGE_CHECK(std::ranges::any_of(s.console(), [&](const ed::ConsoleEntry& c) { return c.message.find("is saved, but not ") != std::string::npos && c.message.find(name) != std::string::npos; }));
    JAGE_CHECK(s.run("scene.reload").ok && !holds(s, "Doomed"));
    // an open object whose file cannot be read is still no reload
    const std::string file = p::join(project.objects(), s.active()->doc->find_name("Original")->id.str() + ".json");
    JAGE_CHECK(p::write_text(file, "<<<<<<< HEAD\n" + text) && p::remove_file(p::join(project.objects(), "Original copy.json")));
    JAGE_CHECK(!s.run("scene.reload").ok && holds(s, "Original"));
}

// A save that cannot replace one file changes none, a recovery copy holds the edits, and its files are no change of another program
JAGE_TEST(unsaved, m6_a_save_that_stopped_half_way_is_no_change_of_another_program) {
#if defined(__APPLE__)
    const Opened project;
    ed::Session s;
    Answers a;
    a.reload = kReload;
    JAGE_CHECK(project.open(s) && create(s, "One") && create(s, "Two") && create(s, "Three") && s.run("scene.save").ok);
    a.bind(s);
    // the last object file cannot be replaced
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(project.objects(), files) && files.size() >= 3);
    const std::string locked = project.file_with("Three");
    for (const char* name : {"One", "Two", "Three"}) {
        const jage::scene::Entity* e = s.active()->doc->find_name(name);
        JAGE_CHECK(e != nullptr && s.run("entity.rename", obj({{"id", j::Value(e->id.str())}, {"name", j::Value(std::string(name) + "Edited")}})).ok);
    }
    JAGE_CHECK(!locked.empty() && ::chflags(locked.c_str(), UF_IMMUTABLE) == 0);
    const bool saved = s.run("scene.save").ok;
    JAGE_CHECK(::chflags(locked.c_str(), 0) == 0 && !saved && !project.on_disk("OneEdited") && !project.on_disk("ThreeEdited"));
    std::vector<p::FileInfo> copies;
    JAGE_CHECK(p::list_directory(p::join(project.root, "cache/recovery/documents"), copies) && copies.size() == 1);
    s.check_disk();
    JAGE_CHECK(a.reloads == 0 && dirty(s) && holds(s, "ThreeEdited"));
    JAGE_CHECK(s.run("scene.save").ok && project.on_disk("OneEdited") && project.on_disk("ThreeEdited") && a.reloads == 0);
#else
    std::printf("    needs a file that cannot be replaced (chflags): skipped\n");
#endif
}

// The editor's own saves, a touched file and a writer that changes nothing ask nothing; other content with the old size does
JAGE_TEST(unsaved, m6_files_are_compared_by_content) {
    const Opened project;
    saved_by_another(project, "Aaaa");
    ed::Session s;
    Answers a;
    JAGE_CHECK(project.open(s));
    a.bind(s);
    const std::string file = project.file_with("Aaaa");
    JAGE_CHECK(p::touch_modified_time(file));
    { Other other(project.root); JAGE_CHECK(other.run("scene.save")); }
    s.check_disk();
    JAGE_CHECK(a.reloads == 0 && create(s, "Edit") && s.run("scene.save").ok && a.reloads == 0);
    JAGE_CHECK(rename_entity(project, "Aaaa", "Bbbb"));
    s.check_disk();
    JAGE_CHECK(a.reloads == 1);
}

// Don't Save, then a folder that is no project: the edits stayed on screen without a mark and were gone at the next close
JAGE_TEST(unsaved, m7_a_project_that_does_not_open_gives_nothing_up) {
    const Opened project;
    ed::Session s;
    Answers a;
    s.autosave_quiet_seconds = 1;
    JAGE_CHECK(project.open(s) && create(s, "Edit"));
    s.tick(1.1f);
    a.bind(s);
    a.unsaved = ed::UnsavedAnswer::Discard;
    const std::string nowhere = p::join(project.dir.path(), "nowhere");
    JAGE_CHECK(!s.run("project.open", obj({{"folder", j::Value(nowhere)}})).ok && dirty(s) && project.sessions_with_copies() == 1);
    // project.new into a folder that holds files, and with a template nobody knows
    JAGE_CHECK(!s.run("project.new", obj({{"folder", j::Value(project.root)}, {"name", j::Value("Other")}})).ok && dirty(s));
    JAGE_CHECK(!s.run("project.new", obj({{"folder", j::Value(nowhere)}, {"name", j::Value("Other")}, {"template", j::Value("no-such-template")}})).ok && dirty(s));
    JAGE_CHECK(s.has_unsaved_changes() && a.unsaveds == 0 && s.run("scene.save-all").ok && project.on_disk("Edit"));
}

// Edit, Play within the quiet period, the game takes the process down
JAGE_TEST(unsaved, m8_play_starts_with_a_copy_of_the_unsaved_edits) {
    const Opened project;
    {
        Other other(project.root);
        JAGE_CHECK(other.run("entity.create", named("BeforePlay")) && other.run("play.start") && other.tick("0.1"));
    }
    ed::Session s;
    JAGE_CHECK(project.open(s) && s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(s, "BeforePlay") && !project.on_disk("BeforePlay"));
}

// Keep Mine on a scene without edits kept it in memory only, so a logout lost it
JAGE_TEST(unsaved, m8_a_version_kept_against_the_disk_gets_a_copy) {
    const Opened project;
    saved_by_another(project, "Kept");
    ed::Session s;
    Answers a;
    a.reload = kKeepMine;
    JAGE_CHECK(project.open(s));
    a.bind(s);
    JAGE_CHECK(rename_entity(project, "Kept", "Theirs"));
    s.check_disk();
    JAGE_CHECK(a.reloads == 1 && dirty(s));
    s.end_session();
    JAGE_CHECK(project.sessions_with_copies() == 1);
    // the answer holds until the files change again, and what the save replaces is kept
    s.check_disk();
    JAGE_CHECK(a.reloads == 1 && s.run("scene.save").ok && a.reloads == 1 && project.on_disk("Kept") && project.kept("Theirs"));
}

// One failed copy, and nothing tried again until the next edit
JAGE_TEST(unsaved, m8_a_copy_that_failed_is_tried_again) {
    const Opened project;
    ed::Session s;
    s.autosave_quiet_seconds = 1;
    JAGE_CHECK(project.open(s) && create(s, "Edit"));
    const std::string recovery = p::join(project.root, "cache/recovery");
    JAGE_CHECK((!p::exists(recovery) || p::remove_directory(recovery)) && p::write_text(recovery, "in the way"));
    s.tick(1.1f);
    JAGE_CHECK(p::remove_file(recovery));
    s.tick(1.1f);
    JAGE_CHECK(project.sessions_with_copies() == 1);
}

// The MCP server wrote no copy before stdin closed, so a killed one lost every edit
JAGE_TEST(unsaved, m8_a_killed_mcp_server_leaves_its_edits) {
    const Opened project;
    {
        p::Process server;
        std::string out;
        const std::string_view args[] = {"mcp", "--project", project.root};
        JAGE_CHECK(server.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args));
        const auto call = [&](const std::string& name, const std::string& arguments) {
            out.clear();
            return server.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"" + name + "\",\"arguments\":" + arguments + "}}\n") && server.read_until(out, "\n", 60000);
        };
        JAGE_CHECK(call("scene.open", "{\"name\":\"main\"}") && call("entity.create", "{\"name\":\"ByAgent\"}"));
        const jage::test::HangDeadline deadline(30);
        while (deadline.open() && project.sessions_with_copies() == 0) p::sleep_ns(100'000'000);
        p::sleep_ns(500'000'000);
        server.kill();
        (void)server.wait(10000);
    }
    ed::Session s;
    JAGE_CHECK(project.open(s) && s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(s, "ByAgent"));
}

// Bug: Close Scene and Close Project dropped unsaved changes without a word
JAGE_TEST(unsaved, closing_asks_save_discard_or_cancel_and_refuses_without_a_window) {
    const Opened project;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(project.open(s) && create(s, "Saved"));
    JAGE_CHECK(!s.run("scene.close").ok && !s.run("project.close").ok && s.active() != nullptr);
    Answers a;
    a.bind(s);
    JAGE_CHECK(!s.run("scene.close").ok && holds(s, "Saved") && a.unsaveds == 1 && a.text == "main");
    a.unsaved = ed::UnsavedAnswer::Save;
    JAGE_CHECK(s.run("scene.close").ok && s.active() == nullptr && project.on_disk("Saved"));
    JAGE_CHECK(s.run("scene.open", named("main")).ok && create(s, "Dropped"));
    a.unsaved = ed::UnsavedAnswer::Discard;
    JAGE_CHECK(s.run("project.close").ok && !s.has_project() && !project.on_disk("Dropped") && project.kept("Dropped") && a.unsaveds == 3);
}

// Bug: a scene git or another editor changed was overwritten by the next save
JAGE_TEST(unsaved, files_another_program_changed_are_never_overwritten_unasked) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    saved_by_another(project, "Theirs");
    JAGE_CHECK(create(s, "Mine") && !s.run("scene.save").ok && project.on_disk("Theirs") && dirty(s));
    JAGE_CHECK(!s.run("scene.reload").ok && s.run("scene.reload", obj({{"discard", j::Value(true)}})).ok && holds(s, "Theirs") && !holds(s, "Mine") && project.kept("Mine"));
}

// One question for every changed scene; no answer is no permission to overwrite
JAGE_TEST(unsaved, one_question_lists_every_changed_scene_and_no_answer_changes_nothing) {
    const Opened project;
    { Other other(project.root); JAGE_CHECK(other.run("scene.new", obj({{"name", j::Value("second")}}))); }
    ed::Session s;
    std::string error;
    Answers a;
    JAGE_CHECK(project.open(s) && s.open_scene("second", error) != nullptr);
    a.bind(s);
    {
        Other other(project.root);
        JAGE_CHECK(other.run("entity.create", named("InMain")) && other.run("scene.save") && other.run("scene.open", named("second")) && other.run("entity.create", named("InSecond")) && other.run("scene.save"));
    }
    s.check_disk();
    JAGE_CHECK(a.reloads == 1 && a.text.starts_with("main (keeping your version removes objects/") && a.text.find(".json), second (keeping your version removes objects/") != std::string::npos && !holds(s, "InMain"));
    JAGE_CHECK(s.run("scene.activate", named("main")).ok && create(s, "Mine") && !s.run("scene.save").ok && project.on_disk("InMain") && dirty(s));
    a.reload = kReload;
    s.check_disk();
    JAGE_CHECK(holds(s, "InMain") && holds(s, "InSecond", "second") && project.kept("Mine"));
    // the native box that cannot open answers Cancel
    p::MessageBoxDesc box;
    box.buttons = p::MessageButtons::Reload;
    p::set_batch_mode(true);
    JAGE_CHECK(p::message_box(box) == p::MessageResult::Cancel);
    p::set_batch_mode(false);
}

// One copy that does not load stopped every recovery after it
JAGE_TEST(unsaved, a_broken_copy_falls_back_to_the_one_before_and_blocks_nothing) {
    const Opened project;
    {
        Other other(project.root);
        JAGE_CHECK(other.run("entity.create", named("Earlier")) && other.tick("1.1") && other.run("entity.create", named("Newest")) && other.tick("1.1"));
    }
    std::vector<p::FileInfo> sessions, copies;
    JAGE_CHECK(p::list_directory(project.copies(), sessions) && sessions.size() == 1 && p::list_directory(p::join(project.copies(), sessions[0].name), copies));
    std::string newest;
    for (const p::FileInfo& c : copies) if (c.directory) newest = std::max(newest, c.name);
    JAGE_CHECK(p::write_text(p::join(project.copies(), sessions[0].name + "/" + newest + "/0/scene.json"), "{"));
    ed::Session s;
    JAGE_CHECK(project.open(s) && s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(s, "Earlier") && s.recoverable().empty());
}

// Bug: a recovery folder whose listing broke off passed for one without a copy, and every copy a crashed session had left was removed.
JAGE_TEST(unsaved, a_recovery_folder_that_is_not_read_whole_stays_and_is_offered_by_the_next_look) {
    const Opened project;
    crash_with(project, "Lost");
    const std::string copy = project.newest_copy();
    p::detail::set_listing_fault([](std::string_view folder) { const std::string_view up = p::parent_path(folder); return up.ends_with("/recovery/documents"); });
    {
        ed::Session s;
        JAGE_CHECK(project.open(s) && s.recoverable().empty());
        p::detail::set_listing_fault(nullptr);
    }
    JAGE_CHECK(!copy.empty() && p::exists(p::join(copy, "state.json")) && project.newest_copy() == copy);
    ed::Session next;
    JAGE_CHECK(project.open(next) && next.recoverable().size() == 1 && next.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(next, "Lost"));
}

// Bug: with one name in the recovery folder that could not be looked at, no copy of any session was offered, and nothing said so.
JAGE_TEST(unsaved, a_recovery_copy_is_offered_beside_a_name_that_cannot_be_read) {
    const Opened project;
    crash_with(project, "Lost");
    JAGE_CHECK(p::write_text(p::join(project.copies(), "stray"), "x"));
    // the seam is the listing's own look, which Windows does without
    p::detail::set_look_fault([](std::string_view path) { return path.ends_with("/recovery/documents/stray"); });
    ed::Session s;
    s.install_console_sink();
    const bool opened = project.open(s);
    p::detail::set_look_fault(nullptr);
    JAGE_CHECK(opened && s.recoverable().size() == 1);
#if !defined(_WIN32)
    JAGE_CHECK(std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& e) { return e.message.find("/recovery/documents cannot be read to its end") != std::string::npos; }));
#endif
    JAGE_CHECK(s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(s, "Lost"));
}

// Bug: a project whose scenes could not be listed opened without the world that a conversion had moved aside, and nothing said so.
JAGE_TEST(unsaved, a_project_whose_scenes_cannot_be_listed_is_not_opened_and_the_next_open_puts_a_world_back) {
    const Opened project;
    const std::string aside = p::join(project.root, "scenes/w.replaced"), back = p::join(project.root, "scenes/w");
    JAGE_CHECK(p::create_directories(aside) && p::write_text(p::join(aside, "scene.json"), "{\"format\":\"jage-scene\",\"version\":1,\"name\":\"w\",\"kind\":\"world\",\"objects\":[]}"));
    static int looks = 0;
    looks = 0;
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/game/scenes") && ++looks == 1; });
    std::string error;
    {
        ed::Session s;
        const bool cut = s.open_project(project.root, error);
        p::detail::set_listing_fault(nullptr);
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(!cut && error.find("/game/scenes to its end") != std::string::npos && p::exists(aside) && !p::exists(back));
    }
    ed::Session next;
    JAGE_CHECK(project.open(next) && p::exists(p::join(back, "scene.json")) && !p::exists(aside));
}

// Bug: a link whose target the user may not look at, in scenes/ or among a scene's objects, kept the project from opening and the scene from saving.
JAGE_TEST(unsaved, a_project_with_a_link_nobody_may_follow_opens_and_saves) {
    const Opened project;
    const std::string shut = p::join(project.dir.path(), "shut"), away = p::join(project.root, "scenes/away"), one = p::join(project.objects(), "zzzzzz.json");
    JAGE_CHECK(p::create_directories(p::join(shut, "scene")) && p::write_text(p::join(shut, "one.json"), "{}"));
    if (!p::create_directory_link(p::join(shut, "scene"), away) || !p::create_symlink(p::join(shut, "one.json"), one)) { std::printf("    skipped: this system makes no file link without a privilege\n"); return; }
    JAGE_CHECK(p::set_file_mode(shut, 0));
    const bool skipped = p::exists(away);
    bool opened = false, saved = false, told = false;
    if (!skipped) {
        ed::Session s;
        s.install_console_sink();
        opened = project.open(s);
        saved = opened && create(s, "First") && s.run("scene.save").ok && project.on_disk("First");
        told = std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& e) { return e.message.find("/scenes/away cannot be looked at") != std::string::npos; });
    }
    JAGE_CHECK(p::set_file_mode(shut, 0700));
    if (skipped) { std::printf("    skipped: this user, or this system, reads past the mode of a folder\n"); return; }
    std::string text;
    JAGE_CHECK(opened && saved && told && p::is_directory(away) && p::read_text(one, text) && text == "{}");
}

// Bug: objects on the disk that a broken-off listing did not name were replaced by a save without a kept version.
JAGE_TEST(unsaved, a_save_over_files_that_cannot_be_listed_is_refused_and_replaces_nothing) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s) && create(s, "First") && create(s, "Second") && s.run("scene.save").ok && create(s, "Third"));
    JAGE_CHECK(rename_entity(project, "First", "OutsideA") && rename_entity(project, "Second", "OutsideB"));
    const Below before(project.objects());
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/scenes/main/objects"); });
    const ed::CommandResult cut = s.run("scene.save", overwriting()), asked = s.run("scene.save");
    p::detail::set_listing_fault(nullptr);
    std::printf("    %s\n    %s\n", cut.error.c_str(), asked.error.c_str());
    // Bug: without overwrite it asked about another program's changes first, and named no folder
    JAGE_CHECK(!asked.ok && asked.error.find("/scenes/main/objects cannot be read to its end") != std::string::npos);
    JAGE_CHECK(!cut.ok && cut.error.find("cannot be read to its end") != std::string::npos && Below(project.objects()).files == before.files);
    JAGE_CHECK(s.run("scene.save", overwriting()).ok && project.on_disk("Third") && project.kept("OutsideA") && project.kept("OutsideB"));
}

// An agent's command is refused instead of waiting for a person
JAGE_TEST(unsaved, an_agents_command_never_asks) {
    const Opened project;
    ed::Session s;
    Answers a;
    a.unsaved = ed::UnsavedAnswer::Discard;
    JAGE_CHECK(project.open(s) && create(s, "Edit"));
    a.bind(s);
    {
        const ed::Session::Unattended agent(s);
        const ed::CommandResult closed = s.run("scene.close");
        JAGE_CHECK(!closed.ok && closed.error.find("discard=true") != std::string::npos && !s.run("window.quit").ok && s.window_request.empty() && a.unsaveds == 0);
    }
    JAGE_CHECK(s.run("scene.close").ok && a.unsaveds == 1);
}

JAGE_TEST(unsaved, registered_work_joins_the_mark_the_question_and_every_real_save) {
    const Opened project;
    ed::Session s;
    s.autosave_quiet_seconds = 1;
    JAGE_CHECK(project.open(s) && !s.has_unsaved_changes());
    Strokes& strokes = add_strokes(s);
    JAGE_CHECK(s.has_unsaved_changes() && create(s, "Beside"));
    s.tick(1.1f);
    JAGE_CHECK(strokes.saves == 0);  // an autosave copy is no save
    Answers a;
    a.unsaved = ed::UnsavedAnswer::Save;
    a.bind(s);
    ed::Closing closing;
    std::string error;
    JAGE_CHECK(s.settle_unsaved(ed::UnsavedScope::Project, {}, closing, error) && a.text == "main, terrain of 2 chunks" && strokes.saves == 1 && !s.has_unsaved_changes());
}

// Registered work outlived its project; no argument reached discard(true); one kind was gone when the next refused
JAGE_TEST(unsaved, registered_work_is_given_up_together_or_not_at_all_and_goes_with_its_project) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    Strokes& terrain = add_strokes(s);
    Strokes& other = add_strokes(s, "foliage");
    other.outside = {"foliage.bin"};
    JAGE_CHECK(!s.run("project.close", obj({{"discard", j::Value(true)}})).ok && terrain.discards == 0 && terrain.items == 2);
    other.readable = false;
    JAGE_CHECK(!s.run("project.close", obj({{"discard", j::Value(true)}, {"overwrite", j::Value(true)}})).ok && terrain.discards == 0);
    other.readable = true;
    const std::size_t before = s.unsaved_work().size();
    JAGE_CHECK(s.run("project.close", obj({{"discard", j::Value(true)}, {"overwrite", j::Value(true)}})).ok && before == 2 && s.unsaved_work().empty() && !s.has_unsaved_changes());
}

JAGE_TEST(unsaved, a_reported_write_is_known_only_on_top_of_what_the_editor_knew) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s) && create(s, "Edit"));
    const std::string scene = p::join(project.root, "scenes/main/scene.json");
    std::string before, text;
    JAGE_CHECK(p::read_text(scene, before) && p::write_text(scene, before + " "));
    s.note_own_write("main", "scene.json", jage::scene::file_hash("something else"), jage::scene::file_hash(before + " "));
    JAGE_CHECK(!s.run("scene.save").ok);
    s.note_own_write("main", "scene.json", jage::scene::file_hash(before), jage::scene::file_hash(before + " "));
    JAGE_CHECK(s.run("scene.save").ok && p::read_text(scene, text) && !text.ends_with(" "));
}

JAGE_TEST(unsaved, closing_a_project_leaves_only_the_other_process_holding_its_versions) {
    const Opened project;
    const std::string kept = p::join(project.root, "cache/recovery/kept");
    Other other(project.root);
    JAGE_CHECK(other.run("asset.folder.new", named("shapes")));
    ed::Session s;
    ed::FilePlan plan("Write");
    plan.write("other.txt", "made");
    ed::FileResult result;
    JAGE_CHECK(project.open(s) && s.apply_files(plan, result).ok);
    const auto owners = [&] {
        std::vector<p::FileInfo> files;
        const std::string folder = p::join(kept, "owners");
        JAGE_CHECK(p::list_directory(folder, files));
        unsigned count = 0;
        for (const p::FileInfo& file : files) {
            p::FileLock probe;
            bool busy = false;
            if (file.name.ends_with(".lock") && !probe.acquire(p::join(folder, file.name), &busy) && busy) ++count;
        }
        return count;
    };
    JAGE_CHECK(owners() == 2);
    s.close_project();
    JAGE_CHECK(owners() == 1);
    {
        const ed::KeptStore store(kept);
        std::string id, error;
        JAGE_CHECK(store.make("main", "large", id, error));
        store.describe(id, "large", ed::KeptStore::kNewestBytes * 2);
        store.clean();
    }
    JAGE_CHECK(other.run("edit.undo") && !p::exists(p::join(project.root, "assets/shapes")) && p::exists(p::join(project.root, "other.txt")));
    JAGE_CHECK(other.run("project.close") && owners() == 0);
    JAGE_CHECK(p::remove_directory(project.root));
}

// The shared store: one cleaning rule, which spares what an undo step still holds, and an entry of files is named as that
JAGE_TEST(unsaved, kept_entries_follow_the_stores_one_rule_and_files_are_no_scene) {
    const Opened project;
    ed::Session s;
    std::string error, held, oldest;
    JAGE_CHECK(project.open(s));
    const ed::KeptStore store(p::join(project.root, "cache/recovery/kept"));
    JAGE_CHECK(store.make("files", "moved crane.glb", held, error) && p::create_directories(p::join(store.path(held), "files")) && store.make("main", "old", oldest, error));
    store.hold(held);
    for (std::size_t i = 0; i < ed::KeptStore::kNewest; ++i) { std::string id; JAGE_CHECK(store.make("main", "filler", id, error)); }
    JAGE_CHECK(create(s, "Edit") && s.run("scene.close", obj({{"discard", j::Value(true)}})).ok && project.kept("Edit"));
    JAGE_CHECK(p::exists(store.path(held)) && !p::exists(store.path(oldest)));
    const ed::CommandResult files = s.run("project.recover", obj({{"from", j::Value(held)}}));
    JAGE_CHECK(!files.ok && files.error.find("holds files and no scene (moved crane.glb)") != std::string::npos);
    store.release(held);
}

// Play with unsaved edits plays them and leaves the scene files as they are
JAGE_TEST(unsaved, play_plays_the_unsaved_edits_without_writing_them) {
    const Opened project;
    ed::Session s;
    s.autosave_quiet_seconds = 1;
    JAGE_CHECK(project.open(s) && create(s, "Played"));
    std::string error;
    JAGE_CHECK(s.play(error) && s.playing() && s.play_document() != nullptr && s.play_document()->find_name("Played") != nullptr);
    s.tick(1.1f);
    s.stop();
    JAGE_CHECK(!project.on_disk("Played") && dirty(s));
}

JAGE_TEST(unsaved, work_given_up_at_a_quit_is_kept_aside_and_not_offered_again) {
    for (const bool asked : {true, false}) {
        const Opened project;
        {
            ed::Session s;
            std::string error;
            JAGE_CHECK(project.open(s) && create(s, "GivenUp") && s.write_recovery_copy(error));
            Answers a;
            a.unsaved = ed::UnsavedAnswer::Discard;
            ed::Closing closing;
            // Don't Save in the window's question, and an agent's command
            if (asked) { a.bind(s); JAGE_CHECK(s.settle_unsaved(ed::UnsavedScope::Project, {}, closing, error) && a.unsaveds == 1); }
            else JAGE_CHECK(s.run("window.quit", obj({{"discard", j::Value(true)}})).ok);
            s.shutdown();
        }
        ed::Session next;
        JAGE_CHECK(project.open(next));
        std::printf("    %s: %zu offered\n", asked ? "Don't Save" : "window.quit discard", next.recoverable().size());
        JAGE_CHECK(next.recoverable().empty() && project.kept("GivenUp") && !project.on_disk("GivenUp"));
        // The kept version opens via project.recover from=<id>.
        const ed::CommandResult list = next.run("project.recover");
        const j::Value* kept = list.ok ? list.value.find("kept") : nullptr;
        JAGE_CHECK(kept != nullptr && kept->type() == j::Type::Array && !kept->as_array().empty());
        if (kept != nullptr && !kept->as_array().empty()) {
            const j::Value* id = kept->as_array().front().find("id");
            JAGE_CHECK(id != nullptr && next.run("project.recover", obj({{"from", *id}})).ok && holds(next, "GivenUp"));
        }
        next.shutdown();
    }
    // window.quit without discard in an editor without a window keeps its recovery copy.
    const Opened kept_copy;
    {
        ed::Session s;
        std::string error;
        JAGE_CHECK(kept_copy.open(s) && create(s, "KeptCopy") && s.write_recovery_copy(error));
        JAGE_CHECK(s.run("window.quit").ok && s.window_request == "quit");
        s.shutdown();
    }
    ed::Session next;
    JAGE_CHECK(kept_copy.open(next) && next.recoverable().size() == 1);
    next.shutdown();
}

// Bug: Escape in a drag that a save was writing left the dragged place in the file under a scene without the unsaved mark
JAGE_TEST(unsaved, a_drag_taken_back_during_its_save_leaves_the_scene_unsaved) {
    const Opened project;
    ed::Session s;
    std::string error;
    JAGE_CHECK(project.open(s) && create(s, "Crate") && s.save_all(error) && !dirty(s));
    const std::string id = s.document("main")->doc->find_name("Crate")->id.str();
    s.frame_loop = s.watch_in_background = true;
    {
        const ed::test::HeldFlush flush;
        const ed::Session::EditMark press = s.edit_mark();
        JAGE_CHECK(s.run("entity.rename", obj({{"id", j::Value(id)}, {"name", j::Value("Dragged")}})).ok && s.run("scene.save").ok && s.saving("main"));
        s.take_back(press);
        JAGE_CHECK(holds(s, "Crate") && dirty(s));
        ed::test::HeldFlush::go = true;
        s.finish_save();
    }
    JAGE_CHECK(project.on_disk("Dragged") && dirty(s));
    s.frame_loop = s.watch_in_background = false;
    JAGE_CHECK(s.save_all(error) && project.on_disk("Crate") && !project.on_disk("Dragged"));
}

// Bug: a scene with unsaved edits followed the rename of a prefab, its recovery copy did not: after a crash the restored scene named a folder that was gone.
JAGE_TEST(unsaved, a_scene_restored_after_a_rename_names_the_prefab_where_it_is) {
    for (const bool undone : {false, true}) {
        const Opened project;
        {
            Other other(project.root);
            JAGE_CHECK(other.run("prefab.new", named("Box")) && other.run("prefab.instantiate", obj({{"name", j::Value("Placed")}, {"path", j::Value("prefabs/Box")}})) && other.run("scene.save"));
            JAGE_CHECK(other.run("entity.create", named("Loose")) && other.tick("1.1") && project.sessions_with_copies() == 1);
            JAGE_CHECK(other.run("asset.document.rename", obj({{"path", j::Value("prefabs/Box")}, {"name", j::Value("Chest")}})) && other.tick("1.1"));
            if (undone) JAGE_CHECK(other.run("edit.undo") && other.tick("1.1"));
        }
        ed::Session s;
        Answers a;
        a.bind(s);
        a.recover = ed::RecoverAnswer::Keep;
        JAGE_CHECK(project.open(s) && a.recovers == 1 && holds(s, "Loose") && holds(s, "Placed"));
        const jage::scene::Entity* placed = s.document("main")->doc->find_name("Placed");
        const std::string at = placed != nullptr && placed->prefab != nullptr ? placed->prefab->path : std::string();
        JAGE_CHECK(at == (undone ? "prefabs/Box" : "prefabs/Chest") && p::exists(p::join(project.root, at + "/scene.json")));
    }
}

// Bug: what another program put among a scene's files while the scene before it was written was deleted, or replaced, without a word
JAGE_TEST(unsaved, a_file_another_program_writes_during_a_save_is_neither_removed_nor_replaced) {
    struct Other {
        std::string file, text;
        std::thread::id caller = std::this_thread::get_id();
        std::atomic<bool> done{false}, wrote{false};
    };
    for (const std::string_view what : {"an object it adds", "an object it edits that is removed here", "a file at a new object's name"}) {
        const Opened project;
        ed::Session s;
        std::string error;
        JAGE_CHECK(project.open(s) && s.run("scene.new", obj({{"name", j::Value("second")}, {"camera_and_light", j::Value(false)}})).ok);
        s.set_active("second");
        JAGE_CHECK(create(s, "Keep") && create(s, "Gone") && s.save_all(error));
        const jage::scene::Document& second = *s.document("second")->doc;
        const std::string gone = second.find_name("Gone")->id.str();
        std::string text;
        JAGE_CHECK(p::read_text(project.file_with("Gone", "second"), text));
        JAGE_CHECK(s.run("entity.delete", obj({{"id", j::Value(gone)}})).ok && create(s, "New"));
        s.set_active("main");
        JAGE_CHECK(create(s, "First"));
        Other other;
        const std::string id = what == "an object it adds" ? jage::scene::LocalId{7777}.str() : what == "a file at a new object's name" ? second.find_name("New")->id.str() : gone;
        JAGE_CHECK(text.find(gone) != std::string::npos && text.find("Gone") != std::string::npos);
        text.replace(text.find(gone), gone.size(), id);
        text.replace(text.find("Gone"), 4, "Theirs");
        other.file = p::join(project.objects("second"), id + ".json");
        other.text = text;
        // the first flush is one of scene main's files: second waits for its turn
        p::detail::set_flush_pause([](void* user, std::string_view) {
            Other& o = *static_cast<Other*>(user);
            if (std::this_thread::get_id() != o.caller && !o.done.exchange(true)) o.wrote = p::write_text(o.file, o.text);
        }, &other);
        s.frame_loop = s.watch_in_background = true;
        ed::SaveResult r;
        s.save_beside({.all = true}, [&](ed::Session&, const ed::SaveResult& ended) { r = ended; });
        s.finish_save();
        s.frame_loop = s.watch_in_background = false;
        p::detail::set_flush_pause(nullptr, nullptr);
        std::printf("    %.*s: %s\n", static_cast<int>(what.size()), what.data(), r.error.c_str());
        std::string now;
        JAGE_CHECK(other.wrote && !r.ok && r.error.find("second changed on disk since it was opened") != std::string::npos);
        JAGE_CHECK(p::read_text(other.file, now) && now == other.text && dirty(s, "second") && !dirty(s) && project.on_disk("First"));
        // asked for once more it is refused as every file another program changed is, and the person may still replace it
        JAGE_CHECK(!s.save_all(error) && s.save_all(error, true) && !dirty(s, "second") && !project.on_disk("Theirs", "second") && project.kept("Theirs"));
    }
}

// The listing a save compares with leaves links out: a linked object file is no file another program added
JAGE_TEST(unsaved, a_linked_object_file_is_written_and_removed_as_any_other) {
    const Opened project;
    ed::Session s;
    std::string error;
    JAGE_CHECK(project.open(s) && create(s, "Crate") && create(s, "Lid") && s.save_all(error));
    s.close_scene("main");
    const std::string lid = project.file_with("Lid");
    for (const char* name : {"Crate", "Lid"}) {
        const std::string file = project.file_with(name), shared = p::join(project.root, std::string(name) + ".json");
        JAGE_CHECK(!file.empty() && p::rename(file, shared, &error));
        if (!p::create_symlink(shared, file)) { std::printf("    skipped: this system makes no file link without a privilege\n"); return; }
    }
    JAGE_CHECK(s.open_scene("main", error) != nullptr && holds(s, "Crate") && holds(s, "Lid"));
    const auto id = [&](const char* name) { return j::Value(s.document("main")->doc->find_name(name)->id.str()); };
    JAGE_CHECK(s.run("entity.rename", obj({{"id", id("Crate")}, {"name", j::Value("Barrel")}})).ok && s.run("entity.delete", obj({{"id", id("Lid")}})).ok);
    const bool saved = s.save_all(error);
    if (!saved) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(saved && project.on_disk("Barrel") && !p::exists(lid) && !p::is_link(lid));
    // and the next save knows what this one wrote
    JAGE_CHECK(create(s, "After") && s.save_all(error) && project.on_disk("After"));
}

namespace {
// What a window's command answers once its work beside the frames has ended.
ed::CommandResult answered(ed::Session& s, ed::CommandResult r) {
    const jage::test::HangDeadline deadline(300);
    while (r.later && deadline.open()) {
        s.tick(0);
        ed::CommandResult out;
        if (const auto later = r.later; later(s, out)) return out;
        p::sleep_ns(1'000'000);
    }
    return r;
}
}  // namespace

// Bug: a scene reloaded while its save was written was read from half old and half new files
JAGE_TEST(unsaved, a_scene_is_reloaded_after_its_save_not_during_it) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s) && create(s, "Crate"));
    s.frame_loop = s.watch_in_background = true;
    const j::Value discard = obj({{"name", j::Value("main")}, {"discard", j::Value(true)}});
    {
        const ed::test::HeldFlush flush;
        JAGE_CHECK(s.run("scene.save").ok && s.saving("main"));
        const ed::CommandResult r = s.run("scene.reload", discard);
        JAGE_CHECK(!r.ok && r.error.find("is being saved") != std::string::npos && holds(s, "Crate"));
        ed::test::HeldFlush::go = true;
        s.finish_save();
    }
    JAGE_CHECK(s.run("scene.reload", discard).ok);
    const jage::test::HangDeadline deadline(300);
    while (!s.background().empty() && deadline.open()) { s.tick(0); p::sleep_ns(1'000'000); }
    JAGE_CHECK(holds(s, "Crate") && !dirty(s));
    s.frame_loop = s.watch_in_background = false;
}

namespace {
// A window with a person before it, until everything it writes beside its frames has ended.
void as_window(ed::Session& s) { s.autosave_quiet_seconds = 1; s.frame_loop = s.watch_in_background = true; }
void settle(ed::Session& s) {
    const jage::test::HangDeadline deadline(300);
    while (!s.background().empty() && deadline.open()) { s.tick(0); p::sleep_ns(1'000'000); }
    JAGE_CHECK(s.background().empty());
}
std::ptrdiff_t said(const ed::Session& s, std::string_view text) {
    return std::ranges::count_if(s.console(), [&](const ed::ConsoleEntry& e) { return e.message.find(text) != std::string::npos; });
}
}  // namespace

// Bug: a save that had to ask first wrote the rest behind what was asked for after it, which then read the files as they were before
JAGE_TEST(unsaved, what_waits_for_a_save_waits_for_the_rest_it_asked_about_too) {
    const Opened project;
    ed::Session s;
    Answers a;
    a.bind(s);
    a.reload = kKeepMine;
    std::string error;
    JAGE_CHECK(project.open(s) && create(s, "Crate") && s.save_all(error) && create(s, "Lid"));
    const std::string file = project.file_with("Crate");
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && text.find("Crate") != std::string::npos && p::write_text(file, text.replace(text.find("Crate"), 5, "Theirs")));
    as_window(s);
    bool saved = false, looked = false, whole = false;
    s.save_beside({.scenes = {"main"}}, [&](ed::Session&, const ed::SaveResult& r) { saved = r.ok; });
    s.save_files({}, false, [&](ed::Session& to, const std::string& why) { looked = true; whole = why.empty() && !dirty(to) && project.on_disk("Lid"); });
    settle(s);
    std::printf("    asked %d times, saved %d, read %d, all of it there %d\n", a.reloads, saved, looked, whole);
    JAGE_CHECK(a.reloads == 1 && saved && looked && whole);
    s.frame_loop = s.watch_in_background = false;
}

// Bug: a copy that was still written when its work was saved stayed when the project closed, and was offered over files that came later
JAGE_TEST(unsaved, a_save_during_a_copy_leaves_no_older_copy_to_offer) {
    for (const bool closed : {false, true}) {
        const Opened project;
        ed::Session s;
        JAGE_CHECK(project.open(s));
        as_window(s);
        JAGE_CHECK(create(s, "Saved"));
        {
            const ed::test::HeldCopy copy;
            s.tick(1.1f);
            JAGE_CHECK(s.background_running("recovery-copy") && s.run("scene.save").ok);
            const jage::test::HangDeadline deadline(60);
            while (s.saving() && deadline.open()) { s.tick(0); p::sleep_ns(1'000'000); }
            JAGE_CHECK(!dirty(s) && project.on_disk("Saved") && s.background_running("recovery-copy"));
            ed::test::HeldCopy::go = true;
            if (closed) s.close_project();
        }
        settle(s);
        JAGE_CHECK(project.sessions_with_copies() == 0);
        s.shutdown();
        JAGE_CHECK(rename_entity(project, "Saved", "Pulled"));
        ed::Session next;
        JAGE_CHECK(project.open(next) && next.recoverable().empty() && holds(next, "Pulled"));
        next.shutdown();
    }
}

// Bug: each recovery copy built every panel of the editor as its job began and as it ended
JAGE_TEST(unsaved, a_recovery_copy_builds_no_panel) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    JAGE_CHECK(create(s, "Kept"));
    s.tick(0);
    s.finish_background();
    const std::uint64_t shown = s.version_beyond_values();
    s.tick(1.1f);
    JAGE_CHECK(s.background_running("recovery-copy"));
    settle(s);
    JAGE_CHECK(said(s, "autosaved a recovery copy") == 1 && !s.autosave_due() && s.version_beyond_values() == shown);
    s.shutdown();
}

// Bug: each try of a copy a drive refuses warned anew, since the message held the copy's number
JAGE_TEST(unsaved, a_drive_that_refuses_a_copy_is_named_once) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    JAGE_CHECK(create(s, "Kept"));
    s.tick(1.1f);
    settle(s);
    std::vector<p::FileInfo> sessions;
    JAGE_CHECK(p::list_directory(p::join(project.root, "cache/recovery/documents"), sessions) && sessions.size() == 1);
    const std::string session = p::join(p::join(project.root, "cache/recovery/documents"), sessions.front().name);
    JAGE_CHECK(p::exists(p::join(session, "00000001/state.json")));
    // a file where the next copies' objects would go
    for (const char* number : {"00000002", "00000003"}) {
        const std::string part = p::join(session, std::string(number) + ".partial/0");
        JAGE_CHECK(p::create_directories(part) && p::write_text(p::join(part, "objects"), "in the way"));
    }
    JAGE_CHECK(create(s, "Refused"));
    for (int i = 0; i < 2; ++i) { s.tick(1.1f); settle(s); }
    JAGE_CHECK(said(s, "no recovery copy of main") == 1 && s.autosave_due() && dirty(s) && p::exists(p::join(session, "00000001/state.json")));
    s.tick(1.1f);
    settle(s);
    JAGE_CHECK(p::exists(p::join(session, "00000004/state.json")) && !s.autosave_due());
    s.shutdown();
}

// Bug: `editor --run scene.save` and a command inside a command took a save that was still written for a saved one
JAGE_TEST(unsaved, a_drive_that_refuses_a_save_beside_the_frame_fails_the_command_and_keeps_the_mark) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    std::vector<std::string> told;
    s.tell_save_failed = [&](const std::string& error) { told.push_back(error); };
    JAGE_CHECK(create(s, "Refused"));
    const std::string journal(s.document("main")->undo->journal());
    const auto unsaved = [&] {
        std::string edits;
        return dirty(s) && !s.saving() && !project.on_disk("Refused") && p::read_text(journal, edits) && edits.find("Refused") != std::string::npos;
    };
    ed::McpServer mcp(s);
    const auto answer = [&](const char* tool) {
        std::string out = mcp.handle(std::string(R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":")") + tool + R"(","arguments":{}}})");
        const jage::test::HangDeadline deadline(60);
        while (out.empty() && deadline.open()) { s.tick(0); for (const std::string& line : mcp.poll()) out += line; p::sleep_ns(1'000'000); }
        return out;
    };
    ed::set_file_fault([](std::string_view at) { return at == "journal" ? ed::FileFault::Fail : ed::FileFault::None; });
    for (const char* tool : {"scene.save", "scene.save-all"}) {
        const std::string failed = answer(tool);
        JAGE_CHECK(failed.find("\"isError\":true") != std::string::npos && failed.find("cannot save main") != std::string::npos && unsaved() && told.empty());
    }
    {
        const ed::Session::AtOnce whole(s);
        const ed::CommandResult r = s.run("scene.save");
        JAGE_CHECK(!r.ok && r.error.find("cannot save main") != std::string::npos && unsaved());
    }
    // a person's command goes on at once, and the message comes with the end
    JAGE_CHECK(s.run("scene.save").ok && s.saving() && told.empty());
    settle(s);
    JAGE_CHECK(told.size() == 1 && told.front().find("cannot save main") != std::string::npos && said(s, "cannot save main") >= 1 && unsaved());
    ed::set_file_fault({});
    const std::string saved = answer("scene.save");
    JAGE_CHECK(saved.find("\"isError\":true") == std::string::npos && !dirty(s) && project.on_disk("Refused") && told.size() == 1);
    s.shutdown();
}

JAGE_TEST(unsaved, a_file_another_program_removes_during_a_save_is_not_written_again) {
    const Opened project;
    ed::Session s;
    std::string error;
    JAGE_CHECK(project.open(s) && s.run("scene.new", obj({{"name", j::Value("second")}, {"camera_and_light", j::Value(false)}})).ok);
    s.set_active("second");
    JAGE_CHECK(create(s, "Crate") && s.save_all(error));
    const std::string file = project.file_with("Crate", "second");
    JAGE_CHECK(!file.empty() && s.run("entity.rename", obj({{"id", j::Value(s.document("second")->doc->find_name("Crate")->id.str())}, {"name", j::Value("Barrel")}})).ok);
    s.set_active("main");
    JAGE_CHECK(create(s, "First"));
    as_window(s);
    s.autosave_enabled = false;
    ed::SaveResult r;
    {
        // main is written first, second waits for its turn
        const ed::test::HeldSave save;
        s.save_beside({.all = true}, [&](ed::Session&, const ed::SaveResult& ended) { r = ended; });
        JAGE_CHECK(ed::test::comes(ed::test::HeldSave::there) && p::remove_file(file));
        ed::test::HeldSave::go = true;
        s.finish_save();
    }
    JAGE_CHECK(!r.ok && r.error.find("second changed on disk since it was opened") != std::string::npos && !p::exists(file) && dirty(s, "second") && !dirty(s) && project.on_disk("First"));
    JAGE_CHECK(!s.save_all(error) && !p::exists(file) && s.save_all(error, true) && project.on_disk("Barrel", "second"));
    s.shutdown();
}

// Bug: a bake or the pack layout right behind Save All read the folder while the save replaced its files
JAGE_TEST(unsaved, a_command_that_reads_the_project_waits_for_the_save_and_fails_with_it) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    s.autosave_enabled = false;
    const j::Value main = obj({{"scene", j::Value("main")}});
    const std::pair<const char*, j::Value> commands[] = {{"build.run", obj({{"platform", j::Value(jage::build::host_platform())}})}, {"build.layout", j::Value(j::Object{})}, {"hlod.bake", main}, {"impostor.bake", main},
                                                         {"annotate.capture", j::Value(j::Object{})}, {"annotate.recapture", obj({{"id", j::Value("none")}})}};
    for (const auto& [command, args] : commands) {
        JAGE_CHECK(create(s, command));
        const ed::test::HeldSave save("contents", ed::FileFault::Fail);
        JAGE_CHECK(s.run("scene.save-all").ok && ed::test::comes(ed::test::HeldSave::there));
        const ed::test::GoesOn drive(ed::test::HeldSave::go);
        const ed::CommandResult r = answered(s, s.run(command, args));
        if (r.ok || r.error.find("cannot save main") == std::string::npos) std::printf("    %s: %s\n", command, r.ok ? "succeeded" : r.error.c_str());
        JAGE_CHECK(!r.ok && r.error.find("cannot save main") != std::string::npos && !s.saving() && dirty(s) && !project.on_disk(command));
    }
    {
        const ed::test::HeldSave save("contents");
        JAGE_CHECK(s.run("scene.save-all").ok && ed::test::comes(ed::test::HeldSave::there));
        const ed::test::GoesOn drive(ed::test::HeldSave::go);
        const ed::CommandResult r = answered(s, s.run("build.layout"));
        if (!r.ok) std::printf("    build.layout: %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && !s.saving() && !dirty(s) && project.on_disk("build.layout"));
    }
    s.shutdown();
}

JAGE_TEST(unsaved, a_scene_opened_while_a_cut_short_save_is_taken_back_is_read_after_it) {
    const Opened project;
    ed::Session s;
    std::string error;
    JAGE_CHECK(project.open(s) && s.run("scene.new", obj({{"name", j::Value("second")}, {"camera_and_light", j::Value(false)}})).ok && s.save_all(error));
    s.close_scene("main");
    s.set_active("second");
    {
        Other other(project.root);
        JAGE_CHECK(other.run("entity.create", named("Half")) && other.tell("window") && other.tell("hold-save") && other.run("scene.save"));
        JAGE_CHECK(project.lands("Half", 30));
    }
    as_window(s);
    s.autosave_enabled = false;
    JAGE_CHECK(create(s, "Mine"));
    {
        // nothing goes back while another holds the project's lock
        p::FileLock lock;
        JAGE_CHECK(lock.acquire(p::join(project.root, "cache/recovery/kept/running.lock")) && s.run("scene.save").ok && s.saving() && project.on_disk("Half"));
        std::thread later([&lock] { p::sleep_ns(50'000'000); lock.release(); });
        const bool opened = s.open_scene("main", error) != nullptr;
        later.join();
        JAGE_CHECK(opened && !holds(s, "Half") && !project.on_disk("Half"));
    }
    settle(s);
    JAGE_CHECK(project.on_disk("Mine", "second") && !dirty(s, "second") && !dirty(s));
    s.shutdown();
}

// Bug: an open waited two seconds for another program inside a save, and then read files that save could still take back.
JAGE_TEST(unsaved, a_scene_opened_while_another_program_saves_waits_beside_the_frames_and_is_read_after_it) {
    const Opened project;
    Other other(project.root);
    const std::string who = "(process " + std::to_string(other.process.pid()) + ")";
    const auto hold = [&](const char* name) { JAGE_CHECK(other.run("entity.create", named(name)) && other.tell("hold-save") && other.run("scene.save") && project.lands(name, 30)); };
    const auto as_shown = [](ed::Session& s) { as_window(s); s.open_world_in_background = true; s.autosave_enabled = false; };
    const auto says = [&](ed::Session& s) { return std::ranges::any_of(s.running_work(), [&](const ed::Session::RunningWork& w) { return w.step.find(who) != std::string::npos && w.step.find("Save") != std::string::npos; }); };
    // the longest of the frames a window draws for `seconds`, or until `done`
    const auto frames = [](ed::Session& s, double seconds, const std::function<bool()>& done) {
        double longest = 0;
        const jage::test::HangDeadline deadline(seconds);
        while (!done() && deadline.open()) {
            const std::int64_t t0 = p::monotonic_ns();
            s.tick(0);
            longest = std::max(longest, static_cast<double>(p::monotonic_ns() - t0) / 1e9);
            p::sleep_ns(5'000'000);
        }
        return longest;
    };
    const auto never = [] { return false; };
    std::string error;
    JAGE_CHECK(other.tell("window"));
    {
        ed::Session s;
        JAGE_CHECK(project.open(s) && s.run("scene.new", obj({{"name", j::Value("second")}, {"camera_and_light", j::Value(false)}})).ok && s.save_all(error));
        s.close_scene("main");
        as_shown(s);
        hold("Whole");
        bool asked = false, refused = false;
        (void)jage::test::timing_bound("an open and a reload while another program saves", jage::test::Bound::Below, 1, "s", [&] {
            const std::int64_t t0 = p::monotonic_ns();
            asked = s.run("scene.open", named("main")).ok;
            refused = !s.reload_scene("second", error);
            return static_cast<double>(p::monotonic_ns() - t0) / 1e9;
        });
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(asked && refused && error.find(who) != std::string::npos && s.document("main") == nullptr);
        // longer than a step waits for the lock
        (void)jage::test::timing_bound("the longest frame meanwhile", jage::test::Bound::Below, 1, "s", [&] { return frames(s, 2.5, never); });
        JAGE_CHECK(says(s) && s.document("main") == nullptr);
        JAGE_CHECK(other.tell("finish-save"));
        (void)frames(s, 60, [&] { return s.document("main") != nullptr; });
        JAGE_CHECK(holds(s, "Whole") && !says(s));
        s.shutdown();
    }
    {
        // a project opens the same way; batch mode opens one in place
        const bool batch = p::batch_mode();
        p::set_batch_mode(false);
        ed::Session s;
        as_shown(s);
        hold("Next");
        JAGE_CHECK(s.open_project_beside(project.root, error));
        (void)frames(s, 0.5, never);
        JAGE_CHECK(!s.has_project() && says(s) && other.tell("finish-save"));
        (void)frames(s, 60, [&] { return s.has_project(); });
        JAGE_CHECK(s.has_project() && s.open_scene("main", error) != nullptr && holds(s, "Next"));
        s.shutdown();
        p::set_batch_mode(batch);
    }
    // without a window it waits in place
    hold("Last");
    ed::Session bare;
    std::thread later([&other] { p::sleep_ns(300'000'000); (void)other.tell("finish-save"); });
    const bool opened = project.open(bare);
    later.join();
    JAGE_CHECK(opened && holds(bare, "Last"));
    bare.shutdown();
}

JAGE_TEST(unsaved, a_save_answers_with_the_hash_of_what_it_wrote) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    s.autosave_enabled = false;
    JAGE_CHECK(create(s, "Written"));
    const std::string written = std::to_string(s.document("main")->doc->content_hash());
    ed::CommandResult r;
    {
        const ed::test::HeldSave save;
        r = s.run("scene.save");
        JAGE_CHECK(r.ok && r.later && create(s, "Later"));
        ed::test::HeldSave::go = true;
        s.finish_save();
    }
    JAGE_CHECK(r.later && r.later(s, r) && r.ok && r.value.find("hash") != nullptr && r.value.find("hash")->as_string() == written);
    JAGE_CHECK(std::to_string(s.document("main")->doc->content_hash()) != written);
    s.shutdown();
}

// Bug: a save gave its session's lock back while copies still had a state.json, so a second editor was offered saved work
JAGE_TEST(unsaved, a_save_gives_its_lock_back_when_no_copy_can_be_offered_any_more) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    JAGE_CHECK(create(s, "Saved"));
    s.tick(1.1f);
    settle(s);
    std::vector<p::FileInfo> sessions;
    JAGE_CHECK(p::list_directory(project.copies(), sessions) && sessions.size() == 1);
    const std::string session = p::join(project.copies(), sessions.front().name);
    JAGE_CHECK(p::exists(p::join(session, "00000001/state.json")));
    // enough copies that whoever takes the lock too early still finds one
    for (int i = 0; i < 500; ++i) {
        const std::string copy = p::join(session, std::to_string(90'000'000 + i));
        JAGE_CHECK(p::create_directories(copy) && p::write_text(p::join(copy, "state.json"), "{}"));
    }
    std::atomic<bool> tries{false}, over{false}, taken{false};
    int offered = 0;
    std::thread second([&] {
        p::FileLock lock;
        while (!over && !lock.acquire(p::join(session, "lock"))) tries = true;
        if (!lock.held()) return;
        for (int i = 0; i < 500; ++i) offered += p::exists(p::join(p::join(session, std::to_string(90'000'000 + i)), "state.json")) ? 1 : 0;
        taken = true;
    });
    const bool waits = ed::test::comes(tries) && !taken;
    const bool saved = s.run("scene.save").ok && s.finish_save();
    settle(s);
    over = true;
    second.join();
    std::printf("    the lock was %s, %d of 500 copies could be offered then\n", taken ? "taken" : "not seen free", offered);
    JAGE_CHECK(waits && saved && offered == 0 && !dirty(s) && !p::exists(p::join(session, "00000001/state.json")));
    s.shutdown();
}

// Bug: a kill right after a save, while a copy of the time before it was still written, offered the copies older than the files
JAGE_TEST(unsaved, a_kill_after_a_save_with_a_copy_under_way_offers_nothing) {
    const Opened project;
    const auto copy_there = [&](std::string_view ending, const char* file) {
        std::vector<p::FileInfo> sessions, entries;
        (void)p::list_directory(project.copies(), sessions);
        for (const p::FileInfo& session : sessions) {
            const std::string folder = p::join(project.copies(), session.name);
            (void)p::list_directory(folder, entries);
            for (const p::FileInfo& e : entries) if (e.name.ends_with(ending) && p::exists(p::join(p::join(folder, e.name), file))) return true;
        }
        return false;
    };
    {
        Other other(project.root);
        JAGE_CHECK(other.tell("window") && other.run("entity.create", named("Old")) && other.tick("1.1") && other.tell("settle-copy") && copy_there("1", "state.json"));
        JAGE_CHECK(other.tell("hold-copy") && other.run("entity.create", named("New")) && other.tick("1.1"));
        const jage::test::HangDeadline deadline(30);
        while (!copy_there(".partial", "0/objects") && deadline.open()) p::sleep_ns(1'000'000);
        JAGE_CHECK(copy_there(".partial", "0/objects") && other.run("scene.save") && other.tell("settle-save") && project.on_disk("New"));
    }
    ed::Session s;
    JAGE_CHECK(project.open(s) && holds(s, "New") && s.recoverable().empty() && !dirty(s));
}

// Bug: Play pressed right behind a save was refused, since the save still changed files
JAGE_TEST(unsaved, a_play_pressed_during_a_save_starts_after_it) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    s.open_world_in_background = true;
    JAGE_CHECK(create(s, "BeforePlay"));
    {
        const ed::test::HeldFlush flush;
        JAGE_CHECK(s.run("scene.save").ok && s.saving() && s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
        for (int i = 0; i < 3; ++i) { s.tick(0.01f); JAGE_CHECK(!s.play_written() && !s.playing()); }
        JAGE_CHECK(s.saving());
    }
    const jage::test::HangDeadline deadline(60);
    while (!s.playing() && deadline.open()) { s.tick(0.01f); if (s.play_written()) (void)s.start_ready_play(); p::sleep_ns(1'000'000); }
    JAGE_CHECK(s.playing() && !s.saving() && !dirty(s) && project.on_disk("BeforePlay"));
    s.stop();
    s.shutdown();
}

// Bug: a copy that was due with nothing left unsaved failed on a folder nobody had made, after every pause again
JAGE_TEST(unsaved, a_due_copy_with_nothing_unsaved_is_no_copy_and_no_warning) {
    const Opened project;
    ed::Session s;
    s.autosave_quiet_seconds = 1;
    std::string error;
    JAGE_CHECK(project.open(s) && s.save_all(error));
    const ed::Session::EditMark press = s.edit_mark();
    JAGE_CHECK(create(s, "Dragged"));
    s.take_back(press);
    JAGE_CHECK(!dirty(s));
    for (int i = 0; i < 3; ++i) s.tick(1.1f);
    JAGE_CHECK(project.sessions_with_copies() == 0);
    JAGE_CHECK(std::ranges::none_of(s.console(), [](const ed::ConsoleEntry& e) { return e.message.find("recovery copy") != std::string::npos; }));
}

// Acceptance: a queued project.json save waiting on another process's lock counts as unsaved on close/switch and fails headless/batch/edit on stderr.
// The writer a queued save waited for was another engine's update: the file names that engine now, and the save writes nothing over it.
JAGE_TEST(unsaved, a_queued_project_save_leaves_a_project_another_engine_took_and_says_so_in_the_editor) {
    const Opened project;
    const std::string file = p::join(project.root, "project.json"), lock_file = p::join(project.root, std::string(jage::scene::kProjectLockFile));
    p::Process holder;
    std::string out, text, theirs, error;
    const std::string_view args[] = {"lock-hold", lock_file, "jage project update, process 7743"};
    JAGE_CHECK(holder.start(p::ProgramClass::Engine, p::executable_path(), args) && holder.read_until(out, "locked\n", 60000));
    ed::Session s;
    JAGE_CHECK(project.open(s));
    s.frame_loop = true;
    const ed::CommandResult queued = s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("Queued Company")}}));
    JAGE_CHECK(queued.ok && !s.project_save_state().empty());
    j::Value doc;
    j::ParseError perr;
    JAGE_CHECK(p::read_text(file, text) && j::parse(text, doc, perr));
    jage::core::set_project_engine(doc, obj({{"version", j::Value("0.1.0-dev")}, {"commit", j::Value("222233334444")}, {"revision", j::Value(1)}}));
    theirs = j::write(doc) + "\n";
    JAGE_CHECK(p::write_text(file, theirs));
    JAGE_CHECK(holder.write("release\n") && holder.wait(10000) == 0);
    JAGE_CHECK(!s.wait_project_save(error) && error.find("names another engine") != std::string::npos);
    JAGE_CHECK(p::read_text(file, text) && text == theirs);
    JAGE_CHECK(s.has_unsaved_changes() && s.project_save_state().find("project.json is not saved") == 0 && s.project_save_state().find("222233334444") != std::string::npos);
    // a save at once is refused the same way, before the change on disk is merged
    JAGE_CHECK(!s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("Second Try")}})).ok);
    JAGE_CHECK(p::read_text(file, text) && text == theirs && s.has_unsaved_changes());
    s.discard_project_save();
    s.frame_loop = false;
    s.shutdown();
}

JAGE_TEST(unsaved, a_queued_project_save_is_unsaved_on_close_switch_and_headless_exit) {
    struct LockHolder {
        p::Process process;
        std::string out;
        LockHolder(const std::string& project, const std::string& note) {
            const std::string lock_file = p::join(project, std::string(jage::scene::kProjectLockFile));
            const std::string_view args[] = {"lock-hold", lock_file, note};
            JAGE_CHECK(process.start(p::ProgramClass::Engine, p::executable_path(), args) && process.read_until(out, "locked\n", 60000));
        }
        void release() {
            if (!process.running()) return;
            (void)process.write("release\n");
            (void)process.wait(10000);
        }
        ~LockHolder() {
            release();
            if (process.running()) { process.kill(); (void)process.wait(10000); }
        }
    };
    const auto read_project = [](const std::string& root) {
        std::string text;
        return p::read_text(p::join(root, "project.json"), text) ? text : std::string();
    };
    const std::string note = "jage package add, process 7742";
    const Opened project;
    const std::string second = p::join(project.dir.path(), "second");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(second, "Second", error));
    {
        LockHolder holder(project.root, note);
        ed::Session s;
        JAGE_CHECK(project.open(s));
        s.frame_loop = true;
        Answers a;
        a.bind(s);
        const ed::CommandResult queued = s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("Queued Company")}}));
        JAGE_CHECK(queued.ok && !s.project_save_state().empty() && s.has_unsaved_changes());

        // Cancel on close and on project switch names project.json and the holder and keeps the save waiting.
        a.unsaved = ed::UnsavedAnswer::Cancel;
        ed::Closing closing;
        JAGE_CHECK(!s.settle_unsaved(ed::UnsavedScope::Project, {}, closing, error) && error == ed::kUnsavedCancelled);
        JAGE_CHECK(a.unsaveds == 1 && a.text.find("project.json") != std::string::npos && a.text.find(note) != std::string::npos);
        JAGE_CHECK(!s.project_save_state().empty());
        const ed::CommandResult switch_cancel = s.run("project.open", obj({{"folder", j::Value(second)}}));
        JAGE_CHECK(!switch_cancel.ok && a.unsaveds == 2 && a.text.find("project.json") != std::string::npos && a.text.find(note) != std::string::npos);
        JAGE_CHECK(!s.project_save_state().empty() && s.project_folder() == project.root);

        // Save while the lock stays held past the wait bound refuses with the reason and keeps the editor open with unsaved project.json.
        s.discard_project_save();
        s.project_save_wait_ns = 150'000'000;
        JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("Timed Out Company")}})).ok);
        a.unsaved = ed::UnsavedAnswer::Save;
        JAGE_CHECK(!s.settle_unsaved(ed::UnsavedScope::Project, {}, closing, error));
        JAGE_CHECK(error.find("project.json") != std::string::npos && error.find(note) != std::string::npos && s.has_unsaved_changes());
        JAGE_CHECK(read_project(project.root).find("Timed Out Company") == std::string::npos);

        // Save waits up to the bound and succeeds once the other process lets go of the lock.
        s.project_save_wait_ns = std::int64_t{10} * 1'000'000'000;
        JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("Saved After Wait")}})).ok);
        jage::test::Thread releaser([&] {
            p::sleep_ns(120'000'000);
            holder.release();
        });
        a.unsaved = ed::UnsavedAnswer::Save;
        JAGE_CHECK(s.settle_unsaved(ed::UnsavedScope::Project, {}, closing, error) && !s.has_unsaved_changes());
        releaser.join();
        JAGE_CHECK(read_project(project.root).find("Saved After Wait") != std::string::npos);

        // Don't Save gives the queued change up and lets project.close succeed.
        LockHolder second_holder(project.root, note);
        JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("Discarded Company")}})).ok && s.has_unsaved_changes());
        a.unsaved = ed::UnsavedAnswer::Discard;
        JAGE_CHECK(s.run("project.close").ok && !s.has_project() && read_project(project.root).find("Discarded Company") == std::string::npos);
        s.frame_loop = false;
        s.shutdown();
    }

    // Headless editor, batch mode and jage edit ask nothing, exit non-zero and write project.json and the holder to stderr.
    {
        LockHolder holder(project.root, note);
        p::ProcessResult r;
        const std::string_view headless_args[] = {"editor", "--headless", "--project", project.root, "--run", "app.set",
                                                  R"({"field":"company_name","value":"Headless"})", "--frames", "1"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, headless_args, r, 1));
        JAGE_CHECK(r.stderr_text.find("project.json") != std::string::npos && r.stderr_text.find(note) != std::string::npos);

        const std::string_view batch_args[] = {"editor", "--headless", "--batch-mode", "--project", project.root, "--run", "app.set",
                                               R"({"field":"company_name","value":"Batch"})", "--frames", "1"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, batch_args, r, 1));
        JAGE_CHECK(r.stderr_text.find("project.json") != std::string::npos && r.stderr_text.find(note) != std::string::npos);

        const std::string_view edit_args[] = {"edit", "app.set", "--project", project.root, "field=company_name", "value=CliEdit"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, edit_args, r, 1));
        JAGE_CHECK(r.stderr_text.find("project.json") != std::string::npos && r.stderr_text.find(note) != std::string::npos);
    }
}

JAGE_TEST(unsaved, a_window_saves_beside_the_frames_and_an_edit_meanwhile_stays_unsaved) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    JAGE_CHECK(create(s, "First"));
    std::vector<int> ended;
    {
        const ed::test::HeldSave save;
        JAGE_CHECK(s.run("scene.save").ok && s.saving("main") && dirty(s));
        JAGE_CHECK(create(s, "Second") && create(s, "Third") && s.run("edit.undo").ok && !holds(s, "Third"));
        // a second save waits for the first and writes what is open then
        s.save_beside({.all = true}, [&](ed::Session&, const ed::SaveResult& r) { ended.push_back(r.ok ? 1 : 0); });
        for (int i = 0; i < 3; ++i) s.tick(0.01f);
        JAGE_CHECK(s.saving("main") && ended.empty() && !project.on_disk("Second"));
        JAGE_CHECK(project.lands("First") && !project.on_disk("Second") && dirty(s));
    }
    settle(s);
    JAGE_CHECK(ended == std::vector<int>{1} && !s.saving() && !dirty(s) && project.on_disk("Second") && !project.on_disk("Third"));
    // closing the project ends a running save first
    JAGE_CHECK(create(s, "Last") && s.run("scene.save").ok && s.saving());
    s.close_project();
    settle(s);
    JAGE_CHECK(!s.saving() && project.on_disk("Last") && project.sessions_with_copies() == 0);
    s.shutdown();
}

JAGE_TEST(unsaved, the_save_of_four_thousand_objects_holds_no_frame) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    s.autosave_enabled = false;
    ed::OpenDocument& d = *s.document("main");
    for (int i = 0; i < 4'000; ++i) (void)d.doc->create("Object" + std::to_string(i), {});
    s.mark_unsaved(d);
    const std::int64_t from = p::monotonic_ns();
    JAGE_CHECK(s.run("scene.save").ok);
    const double took = static_cast<double>(p::monotonic_ns() - from) / 1e6;
    JAGE_CHECK(s.saving());
    std::int64_t longest = 0;
    const jage::test::HangDeadline deadline(300);
    while (s.saving() && deadline.open()) {
        const std::int64_t at = p::monotonic_ns();
        s.tick(0);
        longest = std::max(longest, p::monotonic_ns() - at);
        p::sleep_ns(1'000'000);
    }
    std::vector<p::FileInfo> files;
    JAGE_CHECK(!dirty(s) && p::list_directory(project.objects(), files) && files.size() >= 4'000);
    // the next save finds each file as this one left it and reads none of them again on the window's thread
    std::size_t again = 0;
    for (const auto& [file, hash] : d.known) if (const auto it = d.seen.find(file); it == d.seen.end() || it->second.hash != hash) ++again;
    if (again != 0) std::printf("    %zu of %zu files would be read again\n", again, d.known.size());
    JAGE_CHECK(again == 0 && create(s, "Second"));
    const std::int64_t second = p::monotonic_ns();
    JAGE_CHECK(s.run("scene.save").ok && s.saving());
    const double next = static_cast<double>(p::monotonic_ns() - second) / 1e6;
    settle(s);
    JAGE_CHECK(!dirty(s) && project.on_disk("Second"));
    jage::test::timing_bound("editor.unsaved the command that saves 4,000 objects", jage::test::Bound::Below, 25.0, "ms", [&] { return took; });
    jage::test::timing_bound("editor.unsaved the next save of 4,000 objects", jage::test::Bound::Below, 60.0, "ms", [&] { return next; });
    jage::test::timing_bound("editor.unsaved the longest frame during a save of 4,000 objects", jage::test::Bound::Below, 60.0, "ms", [&] { return static_cast<double>(longest) / 1e6; });
    s.shutdown();
}

JAGE_TEST(unsaved, a_kill_in_the_middle_of_a_save_takes_it_back_and_offers_the_work) {
    const Opened project;
    {
        Other other(project.root);
        JAGE_CHECK(other.tell("window") && other.run("entity.create", named("Half")) && other.tick("1.1") && other.tell("settle-copy"));
        JAGE_CHECK(other.tell("hold-save") && other.run("scene.save"));
        JAGE_CHECK(project.lands("Half", 30));
    }
    ed::Session s;
    JAGE_CHECK(project.open(s) && !project.on_disk("Half") && !holds(s, "Half") && s.recoverable().size() == 1);
    JAGE_CHECK(s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok && holds(s, "Half") && dirty(s));
    JAGE_CHECK(s.run("scene.save").ok && project.on_disk("Half") && project.sessions_with_copies() == 0);
}

JAGE_TEST(unsaved, a_clients_edit_waits_for_the_save_before_it) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    s.autosave_enabled = false;
    ed::McpServer mcp(s);
    const auto call = [&](int id, const char* tool, const char* arguments) {
        return mcp.handle(R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"tools/call","params":{"name":")" + tool + R"(","arguments":)" + arguments + "}}");
    };
    JAGE_CHECK(create(s, "Saved"));
    std::vector<std::string> answers;
    {
        const ed::test::HeldSave save;
        JAGE_CHECK(call(1, "scene.save", "{}").empty() && s.saving());
        JAGE_CHECK(call(2, "entity.create", R"({"name":"Behind"})").empty() && call(3, "entity.create", R"({"name":"Last"})").empty());
        for (int i = 0; i < 3; ++i) { s.tick(0); JAGE_CHECK(mcp.poll().empty()); }
        JAGE_CHECK(!holds(s, "Behind") && create(s, "Persons"));  // a person's edit waits for nothing
    }
    const jage::test::HangDeadline deadline(60);
    while (answers.size() < 3 && deadline.open()) { s.tick(0); for (std::string& line : mcp.poll()) answers.push_back(std::move(line)); p::sleep_ns(1'000'000); }
    JAGE_CHECK(answers.size() == 3);
    for (std::size_t i = 0; i < answers.size(); ++i) JAGE_CHECK(answers[i].find("\"id\":" + std::to_string(i + 1)) != std::string::npos && answers[i].find("\"isError\":true") == std::string::npos);
    JAGE_CHECK(holds(s, "Behind") && holds(s, "Last") && dirty(s) && project.on_disk("Saved") && !project.on_disk("Behind") && !project.on_disk("Persons"));
    s.shutdown();
}

JAGE_TEST(unsaved, a_window_writes_its_copy_beside_the_frames_and_an_edit_meanwhile_is_in_the_next) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    JAGE_CHECK(create(s, "First"));
    {
        const ed::test::HeldCopy copy;
        s.tick(1.1f);
        JAGE_CHECK(s.background_running("recovery-copy") && project.newest_copy().empty());
        JAGE_CHECK(create(s, "Second"));
        s.tick(1.1f);
        JAGE_CHECK(s.background_running("recovery-copy"));
    }
    const jage::test::HangDeadline deadline(60);
    while (project.newest_copy().empty() && deadline.open()) p::sleep_ns(1'000'000);
    const std::string first = project.newest_copy();
    JAGE_CHECK(!first.empty() && Opened::below(first, "First") && !Opened::below(first, "Second") && s.autosave_due());
    settle(s);  // the second edit's quiet time is over already
    const std::string second = project.newest_copy();
    JAGE_CHECK(second > first && Opened::below(second, "First") && Opened::below(second, "Second") && !s.autosave_due());
    JAGE_CHECK(dirty(s) && !project.on_disk("First"));
    s.shutdown();
}

JAGE_TEST(unsaved, the_copy_of_four_thousand_objects_holds_no_frame) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    ed::OpenDocument& d = *s.document("main");
    for (int i = 0; i < 4'000; ++i) (void)d.doc->create("Object" + std::to_string(i), {});
    s.mark_unsaved(d);
    const std::int64_t from = p::monotonic_ns();
    s.tick(1.1f);
    const double took = static_cast<double>(p::monotonic_ns() - from) / 1e6;
    JAGE_CHECK(s.background_running("recovery-copy"));
    settle(s);
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(p::join(project.newest_copy(), "0/objects"), files) && files.size() >= 4'000);
    jage::test::timing_bound("editor.unsaved the frame that takes a copy of 4,000 objects", jage::test::Bound::Below, 25.0, "ms", [&] { return took; });
    s.shutdown();
}

JAGE_TEST(unsaved, a_kill_in_the_middle_of_a_copy_leaves_the_one_before) {
    const auto half_written = [](const Opened& project) {
        const jage::test::HangDeadline deadline(30);
        while (project.newest_copy(true).empty() && deadline.open()) p::sleep_ns(1'000'000);
        return !project.newest_copy(true).empty();
    };
    const Opened project;
    {
        Other other(project.root);
        JAGE_CHECK(other.tell("window") && other.run("entity.create", named("Whole")) && other.tick("1.1") && other.tell("settle-copy"));
        JAGE_CHECK(other.tell("hold-copy") && other.run("entity.create", named("Half")) && other.tick("1.1") && half_written(project));
    }
    ed::Session s;
    JAGE_CHECK(project.open(s) && s.recoverable().size() == 1 && s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok);
    JAGE_CHECK(holds(s, "Whole") && !holds(s, "Half") && dirty(s) && !project.on_disk("Whole"));
    JAGE_CHECK(s.run("scene.save").ok && project.on_disk("Whole") && project.sessions_with_copies() == 0);
    // killed in its first copy, a session leaves nothing to offer, and nothing behind
    {
        Other other(project.root);
        JAGE_CHECK(other.tell("window") && other.tell("hold-copy") && other.run("entity.create", named("Never")) && other.tick("1.1") && half_written(project));
    }
    JAGE_CHECK(s.recoverable().empty() && project.sessions_with_copies() == 0);
}

JAGE_TEST(unsaved, a_windows_play_waits_beside_its_frames_for_the_copy_it_starts_with) {
    const Opened project;
    ed::Session s;
    JAGE_CHECK(project.open(s));
    as_window(s);
    s.open_world_in_background = true;
    JAGE_CHECK(create(s, "BeforePlay"));
    {
        const ed::test::HeldCopy copy;
        JAGE_CHECK(s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
        const jage::test::HangDeadline copying(60);
        while (!s.background_running("recovery-copy") && copying.open()) { s.tick(0); JAGE_CHECK(!s.play_written() && !s.playing()); p::sleep_ns(1'000'000); }
        for (int i = 0; i < 3; ++i) { s.tick(0.01f); JAGE_CHECK(!s.play_written() && !s.playing()); }
        JAGE_CHECK(s.background_running("recovery-copy") && project.newest_copy().empty());
    }
    const jage::test::HangDeadline deadline(60);
    while (!s.playing() && deadline.open()) { s.tick(0.01f); if (s.play_written()) (void)s.start_ready_play(); p::sleep_ns(1'000'000); }
    JAGE_CHECK(s.playing() && Opened::below(project.newest_copy(), "BeforePlay") && !project.on_disk("BeforePlay"));
    s.stop();
    s.shutdown();
}

// An object deleted here whose file another program wrote after the save looked: the file has the size and time it was seen with
JAGE_TEST(unsaved, a_save_removes_no_file_another_program_wrote_just_now) {
    const Opened project;
    saved_by_another(project, "Theirs");
    ed::Session s;
    Answers a;
    a.reload = kKeepMine;
    a.bind(s);
    JAGE_CHECK(project.open(s) && create(s, "Other") && s.run("scene.save").ok);
    const std::string file = project.file_with("Theirs");
    p::FileInfo was;
    std::string text, now;
    JAGE_CHECK(p::stat(file, was) && p::read_text(file, text) && text.find("Theirs") != std::string::npos);
    text.replace(text.find("Theirs"), 6, "Edited");
    const std::string id = std::string(p::file_name(file)).substr(0, p::file_name(file).size() - 5);
    JAGE_CHECK(s.run("entity.delete", obj({{"id", j::Value(id)}})).ok && !holds(s, "Theirs"));
    JAGE_CHECK(p::write_text(file, text) && p::set_modified_time(file, was.modified_ns));
    const ed::CommandResult saved = s.run("scene.save");
    std::printf("    %s\n", saved.error.c_str());
    JAGE_CHECK(!saved.ok && saved.error.find("just now") != std::string::npos && dirty(s) && p::read_text(file, now) && now == text);
    // the next save knows it and asks; kept over it, the other version stays in the kept files
    JAGE_CHECK(s.run("scene.save").ok && a.reloads == 1 && !dirty(s) && !p::exists(file) && project.kept("Edited"));
}

// Creating a scene refuses an unregistered folder already on disk (also in another letter case) and leaves its files untouched.
JAGE_TEST(unsaved, create_scene_refuses_an_existing_folder_on_disk_and_leaves_its_files_alone) {
    const Opened project;
    const std::string orphan = p::join(project.root, "scenes/orphan");
    const std::string orphan_scene = p::join(orphan, "scene.json");
    const std::string orphan_obj = p::join(orphan, "objects/aaaaab.json");
    const std::string scene_body = "{\"format\":\"jage-scene\",\"version\":4,\"name\":\"orphan\",\"note\":\"keep\"}\n";
    const std::string obj_body = "{\"id\":\"aaaaab\",\"name\":\"OrphanKeep\"}\n";
    JAGE_CHECK(p::create_directories(p::join(orphan, "objects")) && p::write_text(orphan_scene, scene_body) && p::write_text(orphan_obj, obj_body));
    const std::string upper = p::join(project.root, "scenes/UpperCase");
    const std::string upper_scene = p::join(upper, "scene.json");
    const std::string upper_body = "{\"format\":\"jage-scene\",\"version\":4,\"name\":\"UpperCase\"}\n";
    JAGE_CHECK(p::create_directories(upper) && p::write_text(upper_scene, upper_body));

    ed::Session s;
    JAGE_CHECK(project.open(s));
    const ed::CommandResult exact = s.run("scene.new", obj({{"name", j::Value("orphan")}}));
    std::string now_scene, now_obj;
    JAGE_CHECK(!exact.ok && s.project()->document("orphan") == nullptr);
    JAGE_CHECK(p::read_text(orphan_scene, now_scene) && now_scene == scene_body);
    JAGE_CHECK(p::read_text(orphan_obj, now_obj) && now_obj == obj_body);

    const ed::CommandResult folded = s.run("scene.new", obj({{"name", j::Value("uppercase")}}));
    std::string now_upper;
    JAGE_CHECK(!folded.ok && s.project()->document("uppercase") == nullptr);
    JAGE_CHECK(p::read_text(upper_scene, now_upper) && now_upper == upper_body);
}

// A queued save of project.json merges non-conflicting external edits, refuses corrupt or conflicting edits, and keeps replaced content on approval.
JAGE_TEST(unsaved, save_project_keeps_external_edits_and_refuses_conflicts_also_on_queued_retry) {
    const Opened project;
    const std::string file = p::join(project.root, "project.json");
    const std::string lock_file = p::join(project.root, std::string(jage::scene::kProjectLockFile));
    const auto hold_lock = [&](p::Process& holder) {
        std::string out;
        const std::string_view args[] = {"lock-hold", lock_file, "jage package add, process 7840"};
        return holder.start(p::ProgramClass::Engine, p::executable_path(), args) && holder.read_until(out, "locked\n", 60000);
    };
    const auto release_lock = [](p::Process& holder) { return holder.write("release\n") && holder.wait(10000) == 0; };

    ed::Session s;
    JAGE_CHECK(project.open(s));
    s.frame_loop = true;
    std::string error, text;
    // Non-conflicting edits made on disk while the lock is held survive the queued retry.
    {
        p::Process holder;
        JAGE_CHECK(hold_lock(holder));
        const ed::CommandResult queued = s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("EditorCo")}}));
        JAGE_CHECK(queued.ok && !s.project_save_state().empty());
        j::Value doc;
        j::ParseError pe;
        JAGE_CHECK(p::read_text(file, text) && j::parse(text, doc, pe));
        doc.set("name", j::Value("RenamedByGit"));
        j::Value settings = doc.find("settings") != nullptr ? *doc.find("settings") : j::Value(j::Object{});
        j::Value player = settings.find("player") != nullptr ? *settings.find("player") : j::Value(j::Object{});
        player.set("version", j::Value("9.1"));
        settings.set("player", std::move(player));
        doc.set("settings", std::move(settings));
        j::Array docs = doc.find("documents") != nullptr ? doc.find("documents")->as_array() : j::Array{};
        docs.emplace_back(j::Object{{"name", j::Value("extra")}, {"kind", j::Value("scene")}, {"path", j::Value("scenes/extra")}, {"boot", j::Value(false)}, {"persistent", j::Value(false)}});
        doc.set("documents", j::Value(std::move(docs)));
        JAGE_CHECK(p::write_text(file, j::write(doc) + "\n"));
        JAGE_CHECK(release_lock(holder));
        JAGE_CHECK(s.wait_project_save(error));
        JAGE_CHECK(p::read_text(file, text) && text.find("EditorCo") != std::string::npos && text.find("RenamedByGit") != std::string::npos &&
                   text.find("9.1") != std::string::npos && text.find("\"extra\"") != std::string::npos);
        JAGE_CHECK(s.project()->name() == "RenamedByGit" && s.project()->document("extra") != nullptr);
    }
    const std::string clean_text = text;
    // A corrupt project.json written while locked is refused and left untouched.
    {
        p::Process holder;
        JAGE_CHECK(hold_lock(holder));
        JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("AfterCorrupt")}})).ok);
        const std::string corrupt = "<<<<<<< ours\n" + clean_text;
        JAGE_CHECK(p::write_text(file, corrupt) && release_lock(holder));
        JAGE_CHECK(!s.wait_project_save(error) && p::read_text(file, text) && text == corrupt && s.has_unsaved_changes());
        JAGE_CHECK(p::write_text(file, clean_text));
        s.discard_project_save();
        // Reset in-memory company_name back to EditorCo to match clean_text.
        JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("EditorCo")}})).ok);
    }
    // A conflicting external edit on the same key while locked is refused, and approval keeps the disk file in cache/recovery/kept.
    {
        p::Process holder;
        JAGE_CHECK(hold_lock(holder));
        JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("QueuedConflict")}})).ok);
        j::Value doc;
        j::ParseError pe;
        JAGE_CHECK(p::read_text(file, text) && j::parse(text, doc, pe));
        j::Value settings = *doc.find("settings");
        j::Value player = *settings.find("player");
        player.set("company_name", j::Value("ExternalCo"));
        settings.set("player", std::move(player));
        doc.set("settings", std::move(settings));
        const std::string external_text = j::write(doc) + "\n";
        JAGE_CHECK(p::write_text(file, external_text) && release_lock(holder));
        JAGE_CHECK(!s.wait_project_save(error) && error.find("company_name") != std::string::npos);
        JAGE_CHECK(p::read_text(file, text) && text == external_text && s.has_unsaved_changes());
        // Unattended retry refuses the conflict as well.
        JAGE_CHECK(!s.wait_project_save(error) && p::read_text(file, text) && text == external_text);
        // Approving overwrite writes the editor value and keeps ExternalCo's project.json in cache/recovery/kept.
        bool asked = false;
        s.ask_overwrite = [&](const std::string& msg) { asked = msg.find("company_name") != std::string::npos; return true; };
        JAGE_CHECK(s.wait_project_save(error) && asked);
        JAGE_CHECK(p::read_text(file, text) && text.find("QueuedConflict") != std::string::npos && project.kept("ExternalCo"));
    }
    s.frame_loop = false;
    s.shutdown();
}

// A recovery copy whose state.json is corrupt is neither deleted nor silently skipped: it is kept in cache/recovery/kept with a warning.
JAGE_TEST(unsaved, a_corrupt_state_json_in_a_recovery_copy_is_kept_and_suppresses_deletions) {
    // Only copy has a corrupt state.json: recoverable() keeps the session folder and project.recover moves it into KeptStore.
    {
        const Opened project;
        {
            Other other(project.root);
            JAGE_CHECK(other.run("entity.create", named("OnlyCopy")) && other.tick("1.1"));
        }
        const std::string copy = project.newest_copy();
        JAGE_CHECK(!copy.empty() && p::write_text(p::join(copy, "state.json"), "{ corrupt"));
        ed::Session s;
        JAGE_CHECK(project.open(s));
        JAGE_CHECK(s.recoverable().size() == 1 && project.sessions_with_copies() == 1);
        const ed::CommandResult rec = s.run("project.recover", obj({{"choice", j::Value("keep")}}));
        JAGE_CHECK(!rec.ok && project.kept("OnlyCopy"));
        JAGE_CHECK(std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& e) {
            return e.severity == jage::core::Severity::Warning && e.message.find("unreadable state.json") != std::string::npos;
        }));
    }
    // Older valid copy plus newer corrupt state.json: older copy opens and newer copy is moved into KeptStore with a warning.
    {
        const Opened project;
        {
            Other other(project.root);
            JAGE_CHECK(other.run("entity.create", named("FirstCopy")) && other.tick("1.1"));
            JAGE_CHECK(other.run("entity.create", named("SecondCopy")) && other.tick("1.1"));
        }
        const std::string newest = project.newest_copy();
        JAGE_CHECK(!newest.empty() && p::write_text(p::join(newest, "state.json"), "{ broken"));
        ed::Session s;
        JAGE_CHECK(project.open(s));
        JAGE_CHECK(s.recoverable().size() == 1);
        JAGE_CHECK(s.run("project.recover", obj({{"choice", j::Value("keep")}})).ok);
        JAGE_CHECK(holds(s, "FirstCopy") && project.kept("SecondCopy"));
        JAGE_CHECK(std::ranges::any_of(s.console(), [](const ed::ConsoleEntry& e) {
            return e.severity == jage::core::Severity::Warning && e.message.find("unreadable state.json") != std::string::npos;
        }));
    }
}

// A third change joining a running project save keeps the external edit that round 1 already merged.
JAGE_TEST(unsaved, save_project_third_joined_change_keeps_first_round_external_edit) {
    const Opened project;
    const std::string file = p::join(project.root, "project.json");
    const std::string lock_file = p::join(project.root, std::string(jage::scene::kProjectLockFile));
    const auto hold_lock = [&](p::Process& holder) {
        std::string out;
        const std::string_view args[] = {"lock-hold", lock_file, "jage package add, process 7841"};
        return holder.start(p::ProgramClass::Engine, p::executable_path(), args) && holder.read_until(out, "locked\n", 60000);
    };
    const auto release_lock = [](p::Process& holder) { return holder.write("release\n") && holder.wait(10000) == 0; };

    ed::Session s;
    JAGE_CHECK(project.open(s));
    s.frame_loop = true;

    std::mutex mu;
    std::condition_variable cv;
    int rounds = 0;
    bool round1_entered = false, round1_go = false;
    bool round2_entered = false, round2_go = false;
    ed::set_file_fault([&](std::string_view at) {
        if (at != "write project.json") return ed::FileFault::None;
        std::unique_lock lock(mu);
        const int r = ++rounds;
        if (r == 1) {
            round1_entered = true;
            cv.notify_all();
            cv.wait(lock, [&] { return round1_go; });
        } else if (r == 2) {
            round2_entered = true;
            cv.notify_all();
            cv.wait(lock, [&] { return round2_go; });
        }
        return ed::FileFault::None;
    });

    std::string error, text;
    p::Process holder;
    JAGE_CHECK(hold_lock(holder));
    // Round 1 edit queued while another process holds the project lock.
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("product_name")}, {"value", j::Value("Edit1")}})).ok);
    JAGE_CHECK(!s.project_save_state().empty());

    // External non-conflicting edit arrives on disk before round 1 acquires the lock.
    j::Value doc;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(file, text) && j::parse(text, doc, pe));
    j::Value settings = doc.find("settings") != nullptr ? *doc.find("settings") : j::Value(j::Object{});
    j::Value player = settings.find("player") != nullptr ? *settings.find("player") : j::Value(j::Object{});
    player.set("company_name", j::Value("ExternalCo"));
    settings.set("player", std::move(player));
    doc.set("settings", std::move(settings));
    JAGE_CHECK(p::write_text(file, j::write(doc) + "\n"));
    JAGE_CHECK(release_lock(holder));

    // Wait for round 1 to reach write project.json, then join Edit2 so round 2 runs.
    {
        std::unique_lock lock(mu);
        JAGE_CHECK(cv.wait_for(lock, std::chrono::seconds(10), [&] { return round1_entered; }));
    }
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("product_name")}, {"value", j::Value("Edit2")}})).ok);
    {
        std::lock_guard lock(mu);
        round1_go = true;
    }
    cv.notify_all();

    // Wait for round 2 to reach write project.json, then join Edit3 so round 3 runs.
    {
        std::unique_lock lock(mu);
        JAGE_CHECK(cv.wait_for(lock, std::chrono::seconds(10), [&] { return round2_entered; }));
    }
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("product_name")}, {"value", j::Value("Edit3")}})).ok);
    {
        std::lock_guard lock(mu);
        round2_go = true;
    }
    cv.notify_all();

    JAGE_CHECK(s.wait_project_save(error));
    ed::set_file_fault({});
    JAGE_CHECK(rounds == 3);
    JAGE_CHECK(p::read_text(file, text));
    JAGE_CHECK(text.find("Edit3") != std::string::npos);
    JAGE_CHECK(text.find("ExternalCo") != std::string::npos);
    s.frame_loop = false;
    s.shutdown();
}
