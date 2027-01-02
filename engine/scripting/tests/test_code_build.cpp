// A project's C# through scripting::build_project_code (manual 39).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "jage/scripting/component_sources.hpp"
#include "jage/core/code_files.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/test.hpp"
#include "compile_log.hpp"
#include "file_digests.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cwchar>
#endif

namespace {
namespace p = jage::platform;
using namespace jage::scripting;

// A case's builds run as its job, ahead of the case on a bounded set of workers; the case replays the job's checks and lines alone.
enum class Kind { Parallel, Serial };
struct Event {
    bool check = false;
    bool ok = true;
    std::string text;
    std::source_location where;
};
struct Job {
    const char* name = nullptr;
    void (*work)() = nullptr;
    Kind kind = Kind::Parallel;
    void (*setup)() = nullptr;
    std::vector<Event> events;
    std::vector<std::pair<jage::core::Severity, std::string>> info;
    bool done = false;
};
std::deque<Job>& jobs() {
    static std::deque<Job> all;
    return all;
}
constinit thread_local Job* t_job = nullptr;

struct JobRegistration {
    JobRegistration(const char* name, void (*work)(), Kind kind) {
        Job& j = jobs().emplace_back();
        j.name = name;
        j.work = work;
        j.kind = kind;
    }
};

// a step of a parallel job that writes this process's environment: it runs before any worker starts
struct JobSetup {
    JobSetup(const char* name, void (*setup)()) {
        for (Job& j : jobs())
            if (std::string_view(j.name) == name) j.setup = setup;
    }
};

void job_check(bool ok, std::string_view expression, std::source_location where = std::source_location::current()) {
    if (t_job == nullptr) {
        jage::test::check(ok, expression, where);
        return;
    }
    t_job->events.push_back(Event{true, ok, std::string(expression), where});
}

#if defined(__clang__) || defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
void job_print(const char* format, ...) {
    va_list args;
    va_start(args, format);
    va_list sized;
    va_copy(sized, args);
    const int n = std::vsnprintf(nullptr, 0, format, sized);
    va_end(sized);
    std::string text(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) (void)std::vsnprintf(text.data(), text.size() + 1, format, args);
    va_end(args);
    if (t_job == nullptr) std::fputs(text.c_str(), stdout);
    else t_job->events.push_back(Event{false, true, std::move(text), {}});
}

// the scripting messages its own thread emitted since `mark`, of one severity or all
std::size_t info_mark() { return t_job == nullptr ? 0 : t_job->info.size(); }
std::vector<std::string> info_since(std::size_t mark, int severity = -1) {
    std::vector<std::string> out;
    if (t_job == nullptr) return out;
    for (std::size_t i = mark; i < t_job->info.size(); ++i)
        if (severity < 0 || static_cast<int>(t_job->info[i].first) == severity) out.push_back(t_job->info[i].second);
    return out;
}
std::vector<std::string> info_since(std::size_t mark, jage::core::Severity severity) { return info_since(mark, static_cast<int>(severity)); }

// a job's diagnostics go into the job, in order with its lines; every other thread's to the harness's sink
struct HeldSink {
    jage::core::DiagnosticSink sink = nullptr;
    void* user = nullptr;
};
void job_sink(const jage::core::Diagnostic& d, void* user) {
    if (t_job == nullptr) {
        const HeldSink* held = static_cast<const HeldSink*>(user);
        if (held->sink != nullptr) held->sink(d, held->user);
        return;
    }
    static constexpr const char* kNames[] = {"trace", "info", "warning", "error", "fatal"};
    if (d.subsystem == "scripting") t_job->info.emplace_back(d.severity, std::string(d.message));
    t_job->events.push_back(Event{false, true, "    [" + std::string(kNames[static_cast<int>(d.severity)]) + "] " + std::string(d.subsystem) + ": " + std::string(d.message) + "\n", {}});
}

// the jobs of cmake/JageTestJobs.cmake: each build runs MSBuild and a compiler process (manual 39, "Tests")
unsigned build_workers() {
    unsigned jobs = 4;
    for (const char* name : {"JAGE_TEST_BUILD_JOBS", "CTEST_PARALLEL_LEVEL", "CMAKE_BUILD_PARALLEL_LEVEL"}) {
        std::string value;
        const int given = jage::platform::get_env(name, value) ? std::atoi(value.c_str()) : 0;
        if (given > 0) jobs = std::string_view(name) == "JAGE_TEST_BUILD_JOBS" ? static_cast<unsigned>(given) : std::min(jobs, static_cast<unsigned>(given));
    }
    return jobs;
}

struct Pool {
    std::mutex mutex;
    std::condition_variable changed;
    bool started = false, finished = false;
    std::vector<Job*> queue;
    std::size_t next = 0, parallel_done = 0, selected = 0, replayed = 0;
    std::vector<jage::test::Thread> workers;
    HeldSink held;
    std::vector<jage::test::TempDir> fixtures;
    ~Pool() {
        for (jage::test::Thread& w : workers) w.join();
    }
};
Pool& pool() {
    static Pool one;
    return one;
}

void run_job(Job& j) {
    // live, unbuffered: a crash inside the job leaves its name in the log
    std::printf("    code_build: job %s starts\n", j.name);
    t_job = &j;
    j.work();
    t_job = nullptr;
}

void drain(Pool& pl) {
    for (;;) {
        Job* j = nullptr;
        {
            const std::lock_guard lock(pl.mutex);
            if (pl.next >= pl.queue.size()) return;
            j = pl.queue[pl.next++];
        }
        run_job(*j);
        {
            const std::lock_guard lock(pl.mutex);
            j->done = true;
            ++pl.parallel_done;
        }
        pl.changed.notify_all();
    }
}

// the selected cases' jobs on the workers; a job that sets this process's environment runs in its case, once the workers are done
void start_jobs() {
    Pool& pl = pool();
    if (pl.started) return;
    pl.started = true;
    pl.held.sink = jage::core::diagnostic_sink(&pl.held.user);
    jage::core::replace_diagnostic_sink(&job_sink, &pl.held);
    std::size_t serial = 0;
    for (Job& j : jobs()) {
        if (!jage::test::selected("code_build", j.name)) continue;
        ++pl.selected;
        if (j.kind == Kind::Serial) ++serial;
        else pl.queue.push_back(&j);
        if (j.kind == Kind::Parallel && j.setup != nullptr) j.setup();
    }
    const unsigned workers = static_cast<unsigned>(std::min<std::size_t>(build_workers(), pl.queue.size()));
    std::printf("    code_build: %zu jobs on %u workers (%u cores), then %zu alone\n", pl.queue.size(), workers, std::thread::hardware_concurrency(), serial);
    pl.workers.reserve(workers);
    for (unsigned i = 0; i < workers; ++i) pl.workers.emplace_back([&pl] { drain(pl); });
    if (std::none_of(pl.workers.begin(), pl.workers.end(), [](const jage::test::Thread& w) { return w.started(); })) drain(pl);
}

void finish_jobs(Pool& pl) {
    for (jage::test::Thread& w : pl.workers) w.join();
    jage::core::replace_diagnostic_sink(pl.held.sink, pl.held.user);
    pl.fixtures.clear();
    pl.finished = true;
}

void replay(const char* name) {
    start_jobs();
    Pool& pl = pool();
    Job* job = nullptr;
    for (Job& j : jobs())
        if (std::string_view(j.name) == name) job = &j;
    if (job == nullptr || pl.finished) {
        jage::test::check(false, "the case's job is registered and the jobs are not finished");
        return;
    }
    {
        std::unique_lock lock(pl.mutex);
        pl.changed.wait(lock, [&] { return job->done || (job->kind == Kind::Serial && pl.parallel_done == pl.queue.size()); });
    }
    if (!job->done) {
        run_job(*job);
        job->done = true;
    }
    for (const Event& e : job->events) {
        if (e.check) jage::test::check(e.ok, e.text, e.where);
        else std::fputs(e.text.c_str(), stdout);
    }
    if (++pl.replayed == pl.selected) finish_jobs(pl);
}

// one build of a case: a line with what it built and its seconds whenever a compiler ran
std::string build_label(const CodeBuild& b) {
    std::string what = b.csproj.empty() ? std::string(p::file_name(b.project)) : "--csproj " + std::string(p::file_name(b.csproj));
    what += b.server ? " server" : " client";
    if (b.tests) what += " tests";
    if (b.force) what += " forced";
    return what;
}
double seconds_since(std::chrono::steady_clock::time_point t0) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); }
bool timed_build(const CodeBuild& b, CodeResult& r, std::string& error) {
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = build_project_code(b, r, error);
    if (r.built) job_print("    build %s: %.2f s\n", build_label(b).c_str(), seconds_since(t0));
    return ok;
}
bool timed_hash(std::string_view project, std::string& hash, std::string& why) {
    const auto t0 = std::chrono::steady_clock::now();
    const std::size_t mark = info_mark();
    const bool ok = sources_hash(project, hash, why);
    const std::vector<std::string> lines = info_since(mark);
    if (std::any_of(lines.begin(), lines.end(), [](const std::string& l) { return l.starts_with("compiled "); }))
        job_print("    build %s client (sources hash): %.2f s\n", std::string(p::file_name(project)).c_str(), seconds_since(t0));
    return ok;
}
}  // namespace

#define CB_CHECK(expr) job_check(static_cast<bool>(expr), #expr)
#define CODE_BUILD_CASE(name, kind)                                                                      \
    static void code_build_work_##name();                                                                \
    static const JobRegistration code_build_job_##name{#name, &code_build_work_##name, kind};            \
    JAGE_TEST(code_build, name) { replay(#name); }                                                       \
    static void code_build_work_##name()

namespace {
jage::test::TempDir code_project(const char* tag, const char* project_json) {
    jage::test::TempDir dir(std::string("jage-code-") + tag, false);
    CB_CHECK(p::create_directories(p::join(dir.path(), "source")) && p::write_text(p::join(dir.path(), "project.json"), project_json));
    return dir;
}
// a system whose update calls what allocates: Fill, or Trade, which is marked as an event's
std::string reaching(const std::string& name, const char* call) {
    return "using Jage;\n[assembly: GameSystem(typeof(" + name + ".Reach))]\nnamespace " + name + "\n{\n    public sealed class Bag { }\n    public sealed class Reach : ISystem\n    {\n        public static object? Last;\n"
           "        static void Fill() => Last = new Bag();\n        [PerEvent(\"a trade ends\")] static void Trade() => Last = new Bag();\n"
           "        public void Declare(SystemBuilder b) => b.Name(\"" + name + ".Reach\");\n        public void OnUpdate(ref SystemContext ctx) { " + call + " }\n    }\n}\n";
}
}  // namespace

// the project files are written once from the name, an unchanged project starts no compiler, a changed file does, the refusals say why
CODE_BUILD_CASE(a_project_compiles_once_and_again_only_when_a_file_changes, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("stamp", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Stamp Game\"}\n");
    const std::string& dir = dir_dir.path();
    const std::string file = p::join(dir, "source/Thing.cs");
    CB_CHECK(p::write_text(file, "namespace StampGame { public static class Thing { public static int Two() => 2; } }\nnamespace StampGame { [Jage.Component(\"Crate\")] public partial struct CrateRow { public float weight; } }\n"));
    CodeBuild build;
    build.project = dir;
    CodeResult first, again, changed;
    std::string error;
    // the compiler's variables are its own: a thread that reads this process's environment through the whole build never sees them
    std::atomic<bool> done{false}, seen{false};
    std::thread watcher([&] {
        std::string value;
        while (!done.load()) {
            if (p::get_env("DOTNET_CLI_HOME", value) || p::get_env("NUGET_PACKAGES", value)) seen = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    const bool built = timed_build(build, first, error);
    if (!built) job_print("%s\n", error.c_str());
    done = true;
    watcher.join();
    CB_CHECK(built && !seen.load());
    CB_CHECK(error.empty() && first.built && p::exists(first.assembly) && first.assembly.ends_with("/StampGame.dll"));
    CB_CHECK(p::exists(p::join(dir, "source/StampGame.csproj")) && p::exists(p::join(dir, "Directory.Build.props")) && p::exists(p::join(dir, "cache/code/Jage.Engine.props")));
    // the build names where each component stands, and a current build writes a list that is missing again
    const std::string components = p::join(dir, "cache/code/components.txt");
    const auto crate = [&] { const auto found = jage::scripting::component_sources(dir); return found.size() == 1 && found[0].type == "Crate" && found[0].file == "source/Thing.cs" && found[0].line == 2; };
    CB_CHECK(crate() && p::remove_file(components));
    CB_CHECK(timed_build(build, again, error) && !again.built && again.assembly == first.assembly && crate());
    CB_CHECK(p::write_text(file, "namespace StampGame { public static class Thing { public static int Two() => 1 + 1; } }\n"));
    CB_CHECK(timed_build(build, changed, error) && changed.built);
    // a compile error names its file and line; a second project file is refused before any compiler starts
    CB_CHECK(p::write_text(file, "namespace StampGame { public static class Thing { public static int Two() => missing; } }\n"));
    CB_CHECK(!timed_build(build, changed, error) && error.find("Thing.cs(1,") != std::string::npos && error.find("CS0103") != std::string::npos);
    CB_CHECK(p::write_text(p::join(dir, "source/Other.csproj"), "<Project />\n"));
    CB_CHECK(!timed_build(build, changed, error) && error.find("several project files") != std::string::npos);
    (void)p::remove_directory(dir);
}

// The analyser's count of reached allocations is a note of the compile that ran and an Info; a call that breaks a mark is a warning.
CODE_BUILD_CASE(the_count_of_reached_allocations_is_a_note_and_no_warning, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("notes", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Note Game\"}\n");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Reach.cs"), reaching("NoteGame", "Fill();")));
    CodeBuild build;
    build.project = dir;
    CodeResult counted, reused, warned;
    std::string error;
    const auto of = [](std::size_t from, jage::core::Severity severity, std::string_view id) {
        const std::vector<std::string> lines = info_since(from, severity);
        return std::count_if(lines.begin(), lines.end(), [&](const std::string& l) { return l.find(id) != std::string::npos; });
    };
    std::size_t mark = info_mark();
    CB_CHECK(timed_build(build, counted, error) && counted.built && counted.notes.size() == 1);
    CB_CHECK(!counted.notes.empty() && counted.notes[0].find("JAGE0016: NoteGame: 1 allocation reached through calls from per-frame entries in 1 method") != std::string::npos && counted.notes[0].find(" [") == std::string::npos);
    CB_CHECK(of(mark, jage::core::Severity::Info, "JAGE0016") == 1 && of(mark, jage::core::Severity::Warning, "JAGE") == 0);
    mark = info_mark();
    CB_CHECK(timed_build(build, reused, error) && !reused.built && reused.notes.empty() && of(mark, jage::core::Severity::Info, "JAGE0016") == 0);
    CB_CHECK(p::write_text(p::join(dir, "source/Reach.cs"), reaching("NoteGame", "Trade();")));
    mark = info_mark();
    CB_CHECK(timed_build(build, warned, error) && warned.built && warned.notes.empty() && of(mark, jage::core::Severity::Warning, "JAGE0017") == 1);
    (void)p::remove_directory(dir);
}

// Windows' log ends its lines in CR LF and names each project file; the summary says every warning again.
JAGE_TEST(code_build, an_analyser_line_loses_its_project_file_under_either_line_end) {
    const std::vector<std::string> want{"CSC : warning JAGE0016: Game: 1 allocation", "C:\\g\\A.cs(3,5): warning JAGE0017: PerEvent A.Trade() is called on every run"};
    for (const char* const line_end : {"\n", "\r\n"}) {
        const std::string end = line_end;
        const std::string once = want[0] + " [C:\\g\\Game.csproj]" + end + "C:\\g\\A.cs(4,1): warning CS0168: unused [C:\\g\\Game.csproj]" + end + want[1] + " [C:\\g\\Game.csproj]" + end;
        JAGE_CHECK(detail::analyzer_lines(once + "Build succeeded." + end + once) == want);
    }
    JAGE_CHECK(detail::analyzer_lines("").empty());
}

// a relative project path (`jage script build .`) is made absolute first: the compiler writes into the project's own cache; serial, it moves the working directory
CODE_BUILD_CASE(a_relative_project_path_builds_into_the_projects_cache_and_returns_absolute_paths, Kind::Serial) {
    const jage::test::TempDir dir_dir = code_project("relative", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Relative Game\"}\n");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace RelativeGame { public static class Thing { public static int One() => 1; } }\n"));
    const std::string leaf(p::file_name(dir)), was = p::current_directory();
    // a parallel case's spawn may have left the process in a folder that is gone: then it returns to the executable's
    const std::string before = !was.empty() && p::is_directory(was) ? was : p::executable_directory();
    CB_CHECK(p::set_current_directory(p::parent_path(dir)));
    CodeBuild build;
    build.project = leaf;
    CodeResult first, again;
    std::string error, own, own_error;
    const bool built = timed_build(build, first, error);
    const bool unchanged = built && timed_build(build, again, error);
    const bool found = project_code_assembly(leaf, own, own_error);
    CB_CHECK(p::set_current_directory(before));
    if (!built || !unchanged) job_print("%s\n", error.c_str());
    CB_CHECK(built && unchanged && !again.built && found && own == first.assembly);
    const std::string real = p::normalize(p::canonical_path(first.assembly)), cache = p::normalize(p::canonical_path(p::join(dir, "cache/code"))) + "/";
    CB_CHECK(p::absolute_path(first.assembly) == first.assembly && real.starts_with(cache) && real.ends_with("/RelativeGame.dll"));
    CB_CHECK(!p::exists(p::join(dir, "source/cache")) && p::exists(p::join(dir, "cache/code/Jage.Engine.props")));
    (void)p::remove_directory(dir);
}

namespace {
bool copy_project(const std::string& from, const std::string& to) {
    std::vector<p::FileInfo> entries;
    if (!p::create_directories(to) || !p::list_directory(from, entries)) return false;
    for (const p::FileInfo& e : entries) {
        const std::string a = p::join(from, e.name), b = p::join(to, e.name);
        if (e.directory ? !copy_project(a, b) : !p::copy_file(a, b)) return false;
    }
    return true;
}
}  // namespace

// Bug: a renamed or moved project compiled its C# again, its compile lists keyed by the old folder; the assembly is never named by the folder
CODE_BUILD_CASE(a_renamed_and_moved_project_and_a_copy_beside_it_start_no_compiler, Kind::Parallel) {
    const jage::test::TempDir root("jage-code-moved", false);
    const std::string first = p::join(root.path(), "Folder Name");
    CB_CHECK(p::create_directories(p::join(first, "source")) && p::write_text(p::join(first, "project.json"), "{\"format\": \"jage-project\", \"version\": 1}\n"));
    CB_CHECK(p::write_text(p::join(first, "source/Thing.cs"), "namespace Moved { public static class Thing { public static int One() => 1; } }\n"));
    CodeBuild build;
    build.project = first;
    CodeResult built, moved_again, copied, changed;
    std::string error;
    CB_CHECK(timed_build(build, built, error) && built.built && built.assembly.ends_with("/Game.dll") && p::exists(p::join(first, "source/Game.csproj")));
    const std::string moved = p::join(root.path(), "Other Parent \xC3\xA4/Moved G\xC3\xA4m\xC3\xA9");
    CB_CHECK(p::create_directories(p::parent_path(moved)) && p::rename(first, moved));
    build.project = moved;
    const bool moved_ok = timed_build(build, moved_again, error);
    if (!moved_ok) job_print("%s\n", error.c_str());
    CB_CHECK(moved_ok && !moved_again.built && p::exists(moved_again.assembly) && moved_again.assembly.find("/Moved G\xC3\xA4m\xC3\xA9/cache/") != std::string::npos);
    const std::string copy = p::join(root.path(), "side/Copy Two");
    CB_CHECK(copy_project(moved, copy));
    build.project = copy;
    CB_CHECK(timed_build(build, copied, error) && !copied.built && copied.assembly.find("/side/Copy Two/cache/") != std::string::npos);
    // the copy's own change compiles the copy alone
    CB_CHECK(p::write_text(p::join(copy, "source/Thing.cs"), "namespace Moved { public static class Thing { public static int One() => 2 - 1; } }\n"));
    CB_CHECK(timed_build(build, changed, error) && changed.built);
    build.project = moved;
    CB_CHECK(timed_build(build, moved_again, error) && !moved_again.built);
    (void)p::remove_directory(root.path());
}

static void unset_compiler_variables() {
    (void)p::unset_env("DOTNET_CLI_HOME");
    (void)p::unset_env("NUGET_PACKAGES");
}
static const JobSetup code_build_setup_a_project_compiles_once{"a_project_compiles_once_and_again_only_when_a_file_changes", &unset_compiler_variables};

// a props file of the game's own that leaves the engine's out is named, with the line it lacks, before any compiler starts
JAGE_TEST(code_build, the_components_of_a_source_are_found_past_comments_strings_and_directives) {
    const auto found = jage::scripting::declared_components(R"cs(using Jage;
// [Component("Comment")] struct Comment {}
/* [Component] struct
   Block {} */
#region [Component] struct Region {}
[assembly: Game(typeof(Game))]
static class Text { const string A = "[Component] struct Quoted {}", B = @"c:\", C = $"{(true ? "}" : "\"")} [Component]", D = """[Component] struct "Raw" {}"""; char q = '"'; int x = a[b[1]]; }
[Component("Named"), Serializable]
public partial struct Row
{
}
[Jage.ComponentAttribute] internal partial struct Plain { }
[Component(version: 2, name: "Second")] [Other(1, "x")]
public
partial struct Late { }
[Component(nameof(Outer.Kept))] struct K { }
[Component(Names.Computed)] struct Unknown { }
[SharedComponent] readonly partial record struct Shared(int A);
[Component(Enableable = true)] partial struct Bits { }
[Component] public int not_a_struct;
struct Bare { }
)cs");
    const std::vector<std::pair<std::string, int>> want = {{"Named", 9}, {"Plain", 12}, {"Second", 15}, {"Kept", 16}, {"Shared", 18}, {"Bits", 19}};
    bool same = found.size() == want.size();
    for (std::size_t i = 0; same && i < want.size(); ++i) same = found[i].type == want[i].first && found[i].line == want[i].second && found[i].file.empty();
    if (!same) for (const auto& s : found) std::printf("    %s %d\n", s.type.c_str(), s.line);
    JAGE_CHECK(same);
}

JAGE_TEST(code_build, a_props_file_without_the_engine_import_is_refused_by_name) {
    const jage::test::TempDir dir_dir = code_project("props", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Props\"}\n");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "public static class Thing { }\n") && p::write_text(p::join(dir, "Directory.Build.props"), "<Project />\n"));
    CodeBuild build;
    build.project = dir;
    CodeResult result;
    std::string error;
    CB_CHECK(!timed_build(build, result, error));
    CB_CHECK(error.find("jage-code-props") != std::string::npos && error.find("/Directory.Build.props does not import the engine's properties") != std::string::npos);
    CB_CHECK(error.find("<Import Project=\"$(JageCSharpDir)Directory.Build.props\" />") != std::string::npos);
    CB_CHECK(!result.built && !p::exists(p::join(dir, "cache")));
    // the name a folder gives a project is what an assembly and a namespace can carry
    CB_CHECK(code_name("my-game 2.d") == "mygame2.d" && code_name("3d.2x") == "d.x" && code_name("---") == "Game" && code_name("Stamp Game") == "StampGame");
    (void)p::remove_directory(dir);
}

// an SDK this machine has saves the download of the engine's own: the same feature band, never an older patch or one without its reference pack
JAGE_TEST(dotnet_environment, a_machine_sdk_of_the_pinned_feature_band_is_used_and_another_is_not) {
    const jage::test::TempDir tmp("machine-sdk");
#if defined(_WIN32)
    const char* const program = "dotnet.exe";
#else
    const char* const program = "dotnet";
#endif
    Toolchain own;
    std::string ignored;
    (void)find_toolchain(own, ignored);
    const auto sdk = [&](const char* folder, const char* version, const char* runtime, bool pack = true, std::string system = {}) {
        const std::string root = p::join(tmp.path(), folder);
        JAGE_CHECK(p::create_directories(p::join(root, std::string("sdk/") + version)) && p::create_directories(p::join(root, std::string("shared/Microsoft.NETCore.App/") + runtime)));
        JAGE_CHECK((!pack || p::create_directories(p::join(root, "packs/Microsoft.NETCore.App.Ref"))) && p::write_text(p::join(root, program), "stand-in"));
        JAGE_CHECK(p::write_text(p::join(root, std::string("sdk/") + version + "/.version"), "e34a38d2ae1f\n" + std::string(version) + "\n" + (system.empty() ? own.rid : system) + "\n"));
        return root;
    };
    const auto found = [](std::vector<std::string> roots) {
        MachineSdk out;
        return find_machine_sdk(roots, "10.0.401", "10.0.12", out) ? out.home + " " + out.version + " " + out.runtime : std::string();
    };
    const std::string older = sdk("older", "10.0.400", "10.0.12"), band = sdk("band", "10.0.500", "10.0.13"), major = sdk("major", "11.0.401", "11.0.0");
    const std::string runtime = sdk("runtime", "10.0.401", "10.0.11"), bare = sdk("bare", "10.0.401", "10.0.12", false), preview = sdk("preview", "10.0.450-preview.1", "10.0.12");
    const std::string other = sdk("other", "10.0.401", "10.0.12", true, own.rid.ends_with("-arm64") ? "osx-x64" : "win-arm64");
    for (const std::string& root : {older, band, major, runtime, bare, preview, other, tmp.child("nowhere")}) {
        if (found({root}).empty()) continue;
        std::printf("    taken: %s\n", found({root}).c_str());
        JAGE_CHECK(false);
    }
    const std::string same = sdk("same", "10.0.401", "10.0.12"), later = sdk("later", "10.0.405", "10.0.16");
    JAGE_CHECK(found({older, same}) == same + " 10.0.401 10.0.12" && found({same, later, band}) == later + " 10.0.405 10.0.16");
    // two of one version: the folder named first
    JAGE_CHECK(found({same, sdk("twin", "10.0.401", "10.0.12")}) == same + " 10.0.401 10.0.12");
}

// an MCP call reads the SDK of a .NET folder outside its own folders, and nothing its user keeps beside it
JAGE_TEST(dotnet_environment, a_confined_call_reads_the_sdk_of_a_dotnet_folder_and_nothing_beside_it) {
    const jage::test::TempDir tmp("confined-dotnet"), project("confined-dotnet-project");
    const std::string version = tmp.child("sdk/10.0.401/.version"), key = tmp.child("corefx/cryptography/x509stores/my/key.pfx");
    JAGE_CHECK(p::create_directories(p::parent_path(version)) && p::write_text(version, "v") && p::create_directories(p::parent_path(key)) && p::write_text(key, "k"));
    std::string before, text;
    const bool had = p::get_env("JAGE_DOTNET_ROOT", before);
    JAGE_CHECK(p::set_env("JAGE_DOTNET_ROOT", tmp.path()));
    {
        const p::ConfinementScope held(p::Confinement{{project.path()}, {}, false, {}});
        JAGE_CHECK(!p::read_text(version, text));
        JAGE_CHECK(find_dotnet_root() == tmp.path() && p::read_text(version, text) && text == "v");
        JAGE_CHECK(!p::read_text(key, text) && !p::exists(key));
    }
    JAGE_CHECK(had ? p::set_env("JAGE_DOTNET_ROOT", before) : p::unset_env("JAGE_DOTNET_ROOT"));
}

// JAGE_DOTNET_ROOT names a folder without the SDK: its answer is the refusal, never a download beside it
JAGE_TEST(code_build, a_named_dotnet_folder_without_the_sdk_is_refused_and_fetches_nothing) {
    const jage::test::TempDir tmp("named-dotnet", false);
    static std::atomic<int> asked{0};
    asked = 0;
    std::string before, error;
    const bool had = p::get_env("JAGE_DOTNET_ROOT", before);
    JAGE_CHECK(p::set_env("JAGE_DOTNET_ROOT", tmp.path()));
    jage::core::set_engine_part_provider({[](std::string_view) { return true; }, [](std::string_view, std::string& why) { ++asked; why = "fetched"; return false; }, [](std::string_view part) { return "the way back of " + std::string(part); }});
    Toolchain t;
    const bool found = need_toolchain(t, error);
    jage::core::set_engine_part_provider({});
    if (had) (void)p::set_env("JAGE_DOTNET_ROOT", before);
    else (void)p::unset_env("JAGE_DOTNET_ROOT");
    JAGE_CHECK(!found && asked == 0 && error.find(tmp.path()) != std::string::npos);
    JAGE_CHECK(error.find("(the engine's part dotnet: the way back of dotnet)") != std::string::npos && error.find("jage engine") == std::string::npos);
}

// what a run loads when it names no assembly: nothing without code, nothing when project.json names the assemblies itself
JAGE_TEST(code_build, a_project_without_code_or_with_named_assemblies_starts_no_compiler) {
    const jage::test::TempDir bare_dir = code_project("bare", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Bare\"}\n");
    const std::string& bare = bare_dir.path();
    std::string assembly = "unset", error;
    CodeBuild build;
    build.project = bare;
    CodeResult result;
    CB_CHECK(!project_has_code(bare) && project_code_assembly(bare, assembly, error) && assembly.empty());
    CB_CHECK(!timed_build(build, result, error) && error.find("no C#") != std::string::npos);
    const jage::test::TempDir named_dir = code_project("named", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Named\", \"settings\": {\"player\": {\"assemblies\": [\"bin/Named.dll\"]}}}\n");
    const std::string& named = named_dir.path();
    CB_CHECK(p::write_text(p::join(named, "source/Thing.cs"), "public static class Thing { }\n"));
    assembly = "unset";
    CB_CHECK(project_has_code(named) && project_code_assembly(named, assembly, error) && assembly.empty() && !p::exists(p::join(named, "cache")));
    // Bug: a code folder that could not be read to its end passed for one without C#, and a second project file could be written beside the game's
    CB_CHECK(p::write_text(p::join(named, "source/Notes.txt"), "x"));
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/source"); });
    const bool code = project_has_code(named), written = write_project_files(named, error);
    p::detail::set_listing_fault(nullptr);
    CB_CHECK(code && !written && error.find("source to its end") != std::string::npos && !p::exists(p::join(named, "source/Named.csproj")));
    (void)p::remove_directory(bare);
    (void)p::remove_directory(named);
}

namespace {
JAGE_CODE_FILE("test/things.xsd", jage::core::CodeFileUse::Schema, [](std::string& out) { out = "<things/>\n"; });
}  // namespace

// What a library registers for code editors stands below cache/code after a build, without C# in the project too, and the project files name the schema.
JAGE_TEST(code_build, a_project_gets_the_files_of_a_code_editor) {
    const jage::test::TempDir dir = code_project("editor-files", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Screens\"}\n");
    const std::string& root = dir.path();
    const std::string schema = p::join(root, "cache/code/test/things.xsd");
    std::string error, text;
    CodeBuild build;
    build.project = root;
    CodeResult result;
    CB_CHECK(!timed_build(build, result, error) && error.find("no C#") != std::string::npos);
    CB_CHECK(p::read_text(schema, text) && text == "<things/>\n");
    CB_CHECK(p::write_text(schema, "an older engine's") && p::write_text(p::join(root, "source/Thing.cs"), "public static class Thing { }\n"));
    CB_CHECK(write_project_files(root, error) && p::read_text(schema, text) && text == "<things/>\n");
    CB_CHECK(p::read_text(p::join(root, "cache/code/Jage.Engine.props"), text) && text.find("<None Include=\"$(MSBuildThisFileDirectory)test/things.xsd\" Link=\"cache/things.xsd\" />") != std::string::npos);
    for (const char* file : {"source/Screens.csproj", "Directory.Build.props"}) CB_CHECK(p::read_text(p::join(root, file), text) && text.find("things") == std::string::npos && text.find(root) == std::string::npos);
}

JAGE_TEST(code_build, a_game_with_tests_or_editor_code_gets_a_solution_of_its_projects) {
    const jage::test::TempDir dir = code_project("solution", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Lamps\"}\n");
    std::string error, text;
    CB_CHECK(p::write_text(p::join(dir.path(), "source/Lamp.cs"), "public static class Lamp { }\n") && write_project_files(dir.path(), error) && code_solution(dir.path()).empty());
    CB_CHECK(p::create_directories(p::join(dir.path(), "editor")) && p::write_text(p::join(dir.path(), "editor/Tools.cs"), "public static class Tools { }\n") && write_project_files(dir.path(), error));
    const std::string solution = code_solution(dir.path());
    CB_CHECK(solution == p::join(dir.path(), "cache/code/Lamps.slnx") && p::read_text(solution, text));
    CB_CHECK(text == "<Solution>\n  <Project Path=\"../../source/Lamps.csproj\" />\n  <Project Path=\"../../editor/Lamps.Editor.csproj\" />\n</Solution>\n");
    CB_CHECK(p::read_text(p::join(dir.path(), "editor/Lamps.Editor.csproj"), text) && text.contains("<JageEditor>true</JageEditor>") && text.contains("../source/Lamps.csproj"));
    CB_CHECK(p::remove_directory(p::join(dir.path(), "editor")) && write_project_files(dir.path(), error) && code_solution(dir.path()).empty());
}

#if !defined(_WIN32)
// Bug: a project reached through a link to the folder "a\\b" was built in "a/b"; MSBuild reads that name so too, so it is refused.
JAGE_TEST(code_build, a_project_in_a_folder_with_a_backslash_in_its_name_is_refused_by_name) {
    const jage::test::TempDir dir("code-backslash");
    const std::string named = dir.path() + "/a\\b", other = dir.path() + "/a/b", link = dir.path() + "/link";
    const std::string document = "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Bare\"}\n";
    CB_CHECK(p::create_directories(named) && p::create_directories(other) && p::write_text(named + "/project.json", document) && p::write_text(other + "/project.json", document));
    CB_CHECK(p::write_text(named + "/Tool.csproj", "<Project />") && p::write_text(other + "/Tool.csproj", "<Project />") && p::create_symlink(named, link));
    std::string error;
    CodeBuild build;
    build.project = link;
    CodeResult result;
    CB_CHECK(!timed_build(build, result, error));
    std::printf("    %s\n", error.c_str());
    CB_CHECK(error.find("holds a backslash") != std::string::npos);
    build.project = named;  // the folder as typed, not through a link
    CB_CHECK(!timed_build(build, result, error) && error.find("holds a backslash") != std::string::npos);
    CodeBuild file;
    file.csproj = named + "/Tool.csproj";
    CB_CHECK(!timed_build(file, result, error) && error.find("holds a backslash") != std::string::npos);
    file.csproj = link + "/Tool.csproj";
    CB_CHECK(!timed_build(file, result, error) && error.find("holds a backslash") != std::string::npos);
}
#endif

CODE_BUILD_CASE(development_and_shipping_keep_both_assemblies_warm, Kind::Parallel) {
    const auto tmp = code_project("development", R"({"format":"jage-project","version":1,"name":"Choice"})");
    const auto project = p::join(tmp.path(), "source/Choice.csproj");
    const std::string existing = R"xml(<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup Condition="'$(JageDevelopment)' == 'true'"><DefineConstants>$(DefineConstants);REVIEW</DefineConstants></PropertyGroup>
  <PropertyGroup Condition="'$(JageDevelopment)' == 'false'"><DefineConstants>$(DefineConstants);SHIP</DefineConstants></PropertyGroup>
  <Import Project="$(JageCSharpDir)Jage.Game.targets" />
</Project>
)xml";
    CB_CHECK(p::write_text(project, existing));
    CB_CHECK(p::write_text(p::join(tmp.path(), "source/Choice.cs"), R"(namespace Choice;
#if JAGE_DEVELOPMENT && REVIEW
public sealed class ReviewOnlyTool { }
#elif !JAGE_DEVELOPMENT && SHIP
public sealed class ShippingOnlyType { }
#else
#error The build property and constant disagree
#endif
)"));
    CodeBuild build;
    build.project = tmp.path();
    std::string error, original;
    const auto check = [&](bool development, bool cold, auto& request) {
        if constexpr (requires { request.development; }) request.development = development;
        CodeResult r;
        CB_CHECK(timed_build(request, r, error) && r.built == cold);
        std::vector<std::uint8_t> bytes;
        CB_CHECK(p::read_file(r.assembly, bytes));
        if (bytes.empty()) return std::string();
        const std::string_view image(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        CB_CHECK(image.contains("ReviewOnlyTool") == development && image.contains("ShippingOnlyType") != development);
        CB_CHECK(image.contains("JAGE-DEVELOPMENT-ASSEMBLY") == development);
        return r.assembly;
    };
    const auto play = check(true, true, build);
    const auto ship = check(false, true, build);
    CB_CHECK(play != ship && play.contains("/csharp/out/"));
    CB_CHECK(check(true, false, build) == play);
    CB_CHECK(check(false, false, build) == ship);
    CB_CHECK(p::read_text(project, original) && original == existing);
}

// the server role defines JAGE_SERVER and compiles into its own folder with its own stamp, never the client's IL
CODE_BUILD_CASE(the_server_role_compiles_its_own_branch_beside_the_client, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("role", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Role Game\"}\n");
    const std::string& dir = dir_dir.path();
    const std::string file = p::join(dir, "source/Thing.cs");
    CB_CHECK(p::write_text(file, "namespace RoleGame { public static class Thing {\n#if JAGE_SERVER\n    public static int Role() => missing;\n#else\n    public static int Role() => 1;\n#endif\n} }\n"));
    CodeBuild client, server;
    client.project = server.project = dir;
    server.server = true;
    CodeResult c, s, again;
    std::string error;
    const bool built = timed_build(client, c, error);
    if (!built) job_print("%s\n", error.c_str());
    CB_CHECK(built && c.built && c.assembly.find("/csharp/out/") != std::string::npos && p::exists(p::join(dir, "cache/code/game.stamp")));
    // a project file that names the server role still compiles the client's branch into the client's folder
    const std::string csproj = p::join(dir, "source/RoleGame.csproj");
    std::string text;
    CB_CHECK(p::read_text(csproj, text) && text.find("</Project>") != std::string::npos);
    CB_CHECK(p::write_text(csproj, text.substr(0, text.find("</Project>")) + "  <PropertyGroup><JageTargetRole>server</JageTargetRole><JageTargetOs>linux</JageTargetOs><JageObjSuffix>-x</JageObjSuffix></PropertyGroup>\n</Project>\n"));
    const bool overridden = timed_build(client, c, error);
    if (!overridden) job_print("%s\n", error.c_str());
    CB_CHECK(overridden && c.built && c.assembly.find("/csharp/out/") != std::string::npos && p::exists(c.assembly));
    CB_CHECK(!timed_build(server, s, error) && s.built && error.find("Thing.cs(3,") != std::string::npos && error.find("CS0103") != std::string::npos);
    CB_CHECK(p::write_text(file, "namespace RoleGame { public static class Thing {\n#if JAGE_SERVER\n    public static int Role() => 2;\n#else\n    public static int Role() => 1;\n#endif\n} }\n"));
    error.clear();
    CB_CHECK(timed_build(server, s, error) && s.built && s.assembly.find("/csharp/out-server-") != std::string::npos && p::exists(s.assembly) && s.assembly != c.assembly);
    CB_CHECK(timed_build(server, again, error) && !again.built && again.assembly == s.assembly);
    CB_CHECK(timed_build(client, again, error) && again.built && again.assembly == c.assembly);
    CB_CHECK(timed_build(client, again, error) && !again.built);
    CodeBuild file_server;
    file_server.csproj = p::join(dir, "source/RoleGame.csproj");
    file_server.server = true;
    const bool built_file = timed_build(file_server, again, error);
    if (!built_file) job_print("%s\n", error.c_str());
    CB_CHECK(built_file && again.assembly.find("/csharp/out-server-") != std::string::npos && p::exists(again.assembly));
    (void)p::remove_directory(dir);
}

namespace {
// `jage script build` as the command line runs it, in this process: its exit code, and its error lines through the job's diagnostics
int script_command(std::initializer_list<std::string_view> args, std::vector<std::string>& errors) {
    const jage::core::Command* script = jage::core::find_command("script");
    CB_CHECK(script != nullptr);
    if (script == nullptr) return -1;
    const std::vector<std::string_view> argv(args);
    const std::size_t mark = info_mark();
    const int status = jage::core::run_command(*script, argv);
    errors = info_since(mark, jage::core::Severity::Error);
    for (const std::string& e : errors) job_print("    %s\n", e.c_str());
    return status;
}
bool any_names(const std::vector<std::string>& errors, std::string_view text) {
    return std::any_of(errors.begin(), errors.end(), [&](const std::string& e) { return e.find(text) != std::string::npos; });
}
bool names_the_three(const std::vector<std::string>& errors, std::string_view also) {
    return errors.size() == 1 && errors[0].find("macos, windows or linux") != std::string::npos && errors[0].find(also) != std::string::npos;
}
// a project file whose code compiles only for the OS it names as JageTargetOs
constexpr const char* kOsProject =
    "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup>\n    <AssemblyName>OsGame</AssemblyName>\n  </PropertyGroup>\n"
    "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n"
    "  <PropertyGroup Condition=\"'$(JageTargetOs)' == 'linux'\"><DefineConstants>$(DefineConstants);OS_GAME_LINUX</DefineConstants></PropertyGroup>\n</Project>\n";
}  // namespace

#if !defined(_WIN32)
// Bug: `jage script build` turned the backslash of a typed folder's name into a separator before the build saw it.
CODE_BUILD_CASE(the_build_command_refuses_a_typed_folder_with_a_backslash_in_its_name, Kind::Parallel) {
    const jage::test::TempDir dir("code-backslash-command");
    const std::string named = dir.path() + "/a\\b", other = dir.path() + "/a/b", document = "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Bare\"}\n";
    CB_CHECK(p::create_directories(named) && p::create_directories(other) && p::write_text(named + "/project.json", document) && p::write_text(other + "/project.json", document));
    CB_CHECK(p::write_text(named + "/Tool.csproj", "<Project />") && p::write_text(other + "/Tool.csproj", "<Project />"));
    const auto refused = [](const std::vector<std::string>& errors) { return !errors.empty() && errors.back().find("holds a backslash") != std::string::npos; };
    std::vector<std::string> errors;
    CB_CHECK(script_command({"build", named}, errors) != 0 && refused(errors));
    CB_CHECK(script_command({"build", "--project", named}, errors) != 0 && refused(errors));
    CB_CHECK(script_command({"build", "--csproj", named + "/Tool.csproj"}, errors) != 0 && refused(errors));
}
#endif

// `jage script build --server --platform linux` compiles the Linux server's IL on any host, into its own folder and stamp
CODE_BUILD_CASE(the_command_compiles_a_projects_server_for_the_platform_it_names, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("os-server", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Os Game\"}\n");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/OsGame.csproj"), kOsProject));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace OsGame { public static class Thing {\n#if OS_GAME_LINUX && JAGE_SERVER\n    public static int Os() => 3;\n#else\n    public static int Os() => missing;\n#endif\n} }\n"));
    std::vector<std::string> errors;
    CB_CHECK(script_command({"build", dir, "--server", "--platform", "linux"}, errors) == 0 && errors.empty());
    CB_CHECK(p::exists(p::join(dir, "cache/code/game-server-linux.stamp")) && p::exists(p::join(dir, "cache/code/csharp/out-server-linux/OsGame/Release/net10.0/OsGame.dll")));
    CB_CHECK(script_command({"build", dir, "--platform", "linux"}, errors) == 1 && any_names(errors, "CS0103"));
    (void)p::remove_directory(dir);
}

// `jage script build --csproj <file> --platform linux` passes JageTargetOs linux to the one project file
CODE_BUILD_CASE(the_command_compiles_a_project_file_for_the_platform_it_names, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("os-csproj", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Os Game\"}\n");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "Directory.Build.props"), "<Project>\n  <Import Project=\"$(JageCSharpDir)Directory.Build.props\" />\n</Project>\n"));
    const std::string csproj = p::join(dir, "source/OsGame.csproj");
    CB_CHECK(p::write_text(csproj, kOsProject));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace OsGame { public static class Thing {\n#if OS_GAME_LINUX\n    public static int Os() => 3;\n#else\n    public static int Os() => missing;\n#endif\n} }\n"));
    std::vector<std::string> errors;
    CB_CHECK(script_command({"build", "--csproj", csproj, "--platform", "linux"}, errors) == 0 && errors.empty());
    CB_CHECK(script_command({"build", "--csproj", csproj, "--platform", "windows"}, errors) == 1 && any_names(errors, "CS0103"));
    (void)p::remove_directory(dir);
}

// an OS the engine does not compile for is refused by its name with the three it takes, before any compiler starts
CODE_BUILD_CASE(the_command_refuses_a_platform_it_does_not_know_and_names_the_three, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("os-unknown", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Os Game\"}\n");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace OsGame { public static class Thing { public static int Os() => 3; } }\n"));
    std::vector<std::string> errors;
    CB_CHECK(script_command({"build", dir, "--server", "--platform", "beos"}, errors) == 1 && names_the_three(errors, "not beos"));
    CB_CHECK(script_command({"build", "--csproj", p::join(dir, "source/OsGame.csproj"), "--platform", "Linux"}, errors) == 1 && names_the_three(errors, "not Linux"));
    CB_CHECK(!p::exists(p::join(dir, "cache/code")) && !p::exists(p::join(dir, "source/OsGame.csproj")));
    (void)p::remove_directory(dir);
}

// `--platform` without a value is refused, also when an option follows it
CODE_BUILD_CASE(the_command_refuses_a_platform_option_without_a_value, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("os-missing", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Os Game\"}\n");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace OsGame { public static class Thing { public static int Os() => 3; } }\n"));
    std::vector<std::string> errors;
    CB_CHECK(script_command({"build", dir, "--platform"}, errors) == 1 && names_the_three(errors, "--platform needs the target OS"));
    CB_CHECK(script_command({"build", dir, "--platform", "--server"}, errors) == 1 && names_the_three(errors, "--platform needs the target OS"));
    CB_CHECK(!p::exists(p::join(dir, "cache/code")));
    (void)p::remove_directory(dir);
}

namespace {
// `text` as an assembly holds a string of the code
std::string string_of_code(std::string_view text) {
    std::string wide;
    for (const char c : text) wide += {c, '\0'};
    return wide;
}
}  // namespace

// Debug code has an output, a stamp and an intermediate folder of its own. It holds its symbols and the sources' own paths, whatever the project file
// says, and Release keeps every byte.
CODE_BUILD_CASE(debug_code_lies_beside_release_code_and_moves_no_byte_of_it, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("debug", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Debug Game\"}\n");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/DebugGame.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><Optimize>true</Optimize><DebugType>portable</DebugType></PropertyGroup>\n"
                                                                    "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"),
                           "using System.Runtime.CompilerServices;\nnamespace DebugGame { public static class Thing {\n#if DEBUG\n    public static string Kind() => \"kind-debug\";\n#else\n"
                           "    public static string Kind() => \"kind-release\";\n#endif\n    public static string Here() => File();\n    static string File([CallerFilePath] string file = \"\") => file;\n} }\n"));
    CodeBuild release, debug;
    release.project = debug.project = dir;
    debug.debug = true;
    CodeResult r, d, again;
    std::string error;
    const auto built = [&](const CodeBuild& build, CodeResult& result) {
        const bool ok = timed_build(build, result, error);
        if (!ok) job_print("%s\n", error.c_str());
        return ok;
    };
    const auto file_text = [](const std::string& file) {
        std::string text;
        CB_CHECK(p::read_text(file, text) && !text.empty());
        return text;
    };
    CB_CHECK(built(release, r) && r.built && r.assembly == p::join(dir, "cache/code/csharp/out/DebugGame/Release/net10.0/DebugGame.dll"));
    const std::string pdb = r.assembly.substr(0, r.assembly.size() - 4) + ".pdb", stamp = p::join(dir, "cache/code/game.stamp");
    const std::vector<std::string> files = {r.assembly, pdb, r.assembly + ".inputs", stamp};
    std::vector<std::string> before;
    for (const std::string& f : files) before.push_back(file_text(f));
    CB_CHECK(built(debug, d) && d.built && d.assembly == p::join(dir, "cache/code/csharp/out-debug/DebugGame/Debug/net10.0/DebugGame.dll"));
    CB_CHECK(!p::exists(d.assembly.substr(0, d.assembly.size() - 4) + ".pdb") && p::exists(p::join(dir, "cache/code/game-debug.stamp")));
    for (std::size_t i = 0; i < files.size(); ++i) CB_CHECK(file_text(files[i]) == before[i]);
    const std::string debug_image = file_text(d.assembly);
    const std::string_view release_image = before[0];
    // MPDB begins the symbols a compiler puts into the assembly
    CB_CHECK(debug_image.contains("MPDB") && debug_image.contains("JAGE-DEBUG-ASSEMBLY") && debug_image.contains(string_of_code("kind-debug")));
    CB_CHECK((debug_image.contains(string_of_code("source/Thing.cs")) || debug_image.contains(string_of_code("source\\Thing.cs"))) && !debug_image.contains(string_of_code("/_/")));
    // DebuggableAttribute's value for code that is not optimised, although the project asks for it
    constexpr std::string_view kUnoptimised("\x01\0\x07\x01\0\0\0\0", 8);
    CB_CHECK(debug_image.contains(kUnoptimised) && !release_image.contains(kUnoptimised));
    CB_CHECK(!release_image.contains("MPDB") && !release_image.contains("JAGE-DEBUG-ASSEMBLY") && release_image.contains(string_of_code("kind-release")) && release_image.contains(string_of_code("/_/")));
    CB_CHECK(assembly_is_debug(d.assembly) && !assembly_is_debug(r.assembly) && before[2].find("\ncode ") == std::string::npos);
    CB_CHECK(r.sources.size() == 64 && d.sources.size() == 64 && r.sources != d.sources);
    CB_CHECK(find_built_project_assembly(dir) == r.assembly && find_built_project_assembly(dir, true) == d.assembly);
    // each stays warm beside the other, and a compile made anew writes the same Release bytes
    CB_CHECK(built(release, again) && !again.built && again.sources == r.sources);
    CB_CHECK(built(debug, again) && !again.built && again.sources == d.sources && again.assembly == d.assembly);
    release.force = true;
    CB_CHECK(built(release, again) && again.built && file_text(r.assembly) == before[0] && file_text(pdb) == before[1]);
    (void)p::remove_directory(dir);
}

// `--code` takes release or debug and refuses any other word before a compiler starts
CODE_BUILD_CASE(the_command_refuses_a_code_that_is_neither_release_nor_debug, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("debug-unknown", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Debug Game\"}\n");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace DebugGame { public static class Thing { public static int Two() => 2; } }\n"));
    std::vector<std::string> errors;
    CB_CHECK(script_command({"build", dir, "--code", "Debug"}, errors) == 1 && errors.size() == 1 && any_names(errors, "--code takes release or debug, not Debug"));
    CB_CHECK(script_command({"build", dir, "--code"}, errors) == 1 && errors.size() == 1 && any_names(errors, "--code takes release or debug"));
    CB_CHECK(script_command({"test", "--project", dir, "--code", "fast"}, errors) == 2 && any_names(errors, "--code takes release or debug, not fast"));
    CB_CHECK(script_command({"test", "--assembly", p::join(dir, "Tests.dll"), "--code", "debug"}, errors) == 2 && any_names(errors, "--assembly names compiled ones"));
    CB_CHECK(!p::exists(p::join(dir, "cache/code")));
    (void)p::remove_directory(dir);
}

namespace {
ProjectInputs read_inputs(const std::string& dir);
}  // namespace

// The stamp covers every project the build compiles: a change in a project the game references (assemblies/) rebuilds the client,
// the server profile and the tests; an unchanged build reuses its stamp and says what it compared.
CODE_BUILD_CASE(a_change_in_a_referenced_project_rebuilds_the_client_the_server_and_the_tests, Kind::Parallel) {
    const jage::test::TempDir dir_dir = code_project("closure", "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Closure Game\"}\n");
    const std::string& dir = dir_dir.path();
    const std::string lib = p::join(dir, "assemblies/Lib");
    CB_CHECK(p::create_directories(lib) && p::create_directories(p::join(dir, "tests")));
    CB_CHECK(p::write_text(p::join(lib, "Lib.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>Lib</AssemblyName></PropertyGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(lib, "Value.cs"), "namespace Lib { public static class Value { public static int Get() => 1; } }\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/ClosureGame.csproj"),
                             "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>ClosureGame</AssemblyName></PropertyGroup>\n"
                             "  <ItemGroup><ProjectReference Include=\"..\\assemblies\\Lib\\Lib.csproj\" /></ItemGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace ClosureGame { public static class Thing { public static int Get() => Lib.Value.Get(); } }\n"));
    CB_CHECK(p::write_text(p::join(dir, "tests/Check.cs"), "namespace ClosureGame.Tests { public static class Check { public static int Get() => ClosureGame.Thing.Get(); } }\n"));
    CodeBuild client, server, tests;
    client.project = server.project = tests.project = dir;
    server.server = true;
    tests.tests = true;
    std::string error;
    const auto built = [&](const CodeBuild& b, const char* what) {
        CodeResult r;
        const bool ok = timed_build(b, r, error);
        if (!ok) job_print("    %s: %s\n", what, error.c_str());
        CB_CHECK(ok && r.inputs.size() == 64 && r.content.size() == 16 && assembly_inputs(r.assembly) == (b.tests ? assembly_inputs(r.assembly) : r.inputs));
        return ok && r.built;
    };
    CB_CHECK(built(client, "client") && built(server, "server") && built(tests, "tests"));
    const std::size_t mark = info_mark();
    CB_CHECK(!built(client, "client again") && !built(server, "server again") && !built(tests, "tests again"));
    const std::vector<std::string> seen = info_since(mark);
    const auto compared = std::count_if(seen.begin(), seen.end(), [](const std::string& l) { return l.find("is current: inputs ") != std::string::npos && l.find("Lib.csproj") != std::string::npos; });
    CB_CHECK(compared == 3);
    // the reader's value is the stamp's own: the inputs hash the client build records
    CodeResult current;
    CB_CHECK(timed_build(client, current, error) && !current.built && current.inputs.size() == 64 && read_inputs(dir).value == current.inputs);
    CB_CHECK(p::write_text(p::join(lib, "Value.cs"), "namespace Lib { public static class Value { public static int Get() => 2; } }\n"));
    CB_CHECK(built(client, "client after the change") && built(server, "server after the change") && built(tests, "tests after the change"));
    (void)p::remove_directory(dir);
}

namespace {
// a game whose project references assemblies/Lib, with a test folder; the project's own Directory.Build.props comes from the first build
jage::test::TempDir closure_project(const char* tag) {
    jage::test::TempDir dir_dir = code_project(tag, "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Closure Game\"}\n");
    const std::string& dir = dir_dir.path();
    const std::string lib = p::join(dir, "assemblies/Lib");
    CB_CHECK(p::create_directories(lib) && p::create_directories(p::join(dir, "tests")));
    CB_CHECK(p::write_text(p::join(lib, "Lib.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>Lib</AssemblyName></PropertyGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(lib, "Value.cs"), "namespace Lib { public static class Value { public static int Get() => 1; } }\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/ClosureGame.csproj"),
                             "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>ClosureGame</AssemblyName></PropertyGroup>\n"
                             "  <ItemGroup><ProjectReference Include=\"..\\assemblies\\Lib\\Lib.csproj\" /></ItemGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace ClosureGame { public static class Thing { public static int Get() => Lib.Value.Get(); } }\n"));
    CB_CHECK(p::write_text(p::join(dir, "tests/Check.cs"), "namespace ClosureGame.Tests { public static class Check { public static int Get() => ClosureGame.Thing.Get(); } }\n"));
    return dir_dir;
}

// The compiler prints a path in the system's own form.
bool names_file(std::string text, std::string_view file) {
    std::replace(text.begin(), text.end(), '\\', '/');
    return text.contains(file);
}

bool compiled(const CodeBuild& b, CodeResult& r) {
    std::string error;
    const bool ok = timed_build(b, r, error);
    if (!ok) job_print("    %s\n", error.c_str());
    return ok && r.built;
}
}  // namespace

namespace {
jage::test::TempDir editor_project(const char* tag) {
    jage::test::TempDir dir = code_project(tag, "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Lamps\"}\n");
    CB_CHECK(p::create_directories(p::join(dir.path(), "editor")) && p::write_text(p::join(dir.path(), "source/Lamp.cs"), "namespace Lamps { public static class Lamp { public static int Watts() => 40; } }\n"));
    CB_CHECK(p::write_text(p::join(dir.path(), "editor/LampTools.cs"), "using Jage.Editor;\nnamespace Lamps.Editor\n{\n    [EditorExtension(\"Lamp tools\")]\n    public sealed class LampTools : EditorExtension\n    {\n"
                                                                "        public static int Seen;\n        public override void Start(EditorContext context) => Seen = Lamps.Lamp.Watts() + context.ProjectFolder.Length;\n    }\n}\n"));
    return dir;
}
std::int64_t written(const std::string& file) {
    p::FileInfo info;
    return p::stat(file, info) ? info.modified_ns : -1;
}
}  // namespace

CODE_BUILD_CASE(editor_code_compiles_after_the_game_and_its_faults_leave_the_game_built, Kind::Parallel) {
    const jage::test::TempDir dir = editor_project("editor-C#-code");
    CB_CHECK(p::create_directories(p::join(dir.path(), "editor/UI")));
    CB_CHECK(p::write_text(p::join(dir.path(), "editor/UI/Lamp.uss"), ".lamp { color: var(--text); }"));
    CodeBuild b;
    b.project = dir.path();
    CodeResult game, first, again, edited, broken, moved;
    std::string error;
    CB_CHECK(compiled(b, game) && game.editor_assembly.empty() && !p::exists(p::join(dir.path(), "editor/Lamps.Editor.csproj")) && find_built_editor_assembly(b.project).empty());
    const std::int64_t game_written = written(game.assembly);
    b.editor = true;
    CB_CHECK(compiled(b, first) && first.editor_error.empty() && p::exists(first.editor_assembly) && first.editor_assembly.ends_with("/Lamps.Editor.dll"));
    CB_CHECK(find_built_editor_assembly(b.project) == first.editor_assembly && written(game.assembly) == game_written);
    std::vector<std::uint8_t> image;
    CB_CHECK(p::read_file(first.editor_assembly, image));
    // The string literal starts with the byte length including its final flag (ECMA-335 II.24.2.4).
    constexpr char16_t sheet[] = u"UI/Lamp.uss";
    const auto length = sizeof(sheet) - 2;
    const auto literal = std::string(1, static_cast<char>(length + 1)) + std::string(reinterpret_cast<const char*>(sheet), length);
    CB_CHECK(!image.empty() && std::string_view(reinterpret_cast<const char*>(image.data()), image.size()).contains(literal));
    CB_CHECK(timed_build(b, again, error) && !again.built && again.editor_assembly == first.editor_assembly);
    // a fault of the editor code names its file, and the game's own build stands
    const std::string tools = p::join(dir.path(), "editor/LampTools.cs");
    std::string text;
    CB_CHECK(p::read_text(tools, text) && p::write_text(tools, text + "class Broken { int Get() => Missing; }\n"));
    CB_CHECK(timed_build(b, broken, error) && broken.editor_assembly.empty() && names_file(broken.editor_error, "editor/LampTools.cs") && broken.editor_error.contains("Missing"));
    CB_CHECK(written(game.assembly) == game_written && p::write_text(tools, text + "class Mended { }\n") && compiled(b, edited) && written(game.assembly) == game_written);
    // the editor code of an older game is not offered: its types are not the game's any more
    b.editor = false;
    CB_CHECK(p::write_text(p::join(dir.path(), "source/Lamp.cs"), "namespace Lamps { public static class Lamp { public static int Watts() => 40; public static int Lumens() => 470; } }\n") && compiled(b, moved));
    CB_CHECK(find_built_editor_assembly(b.project).empty());
    b.editor = true;
    CB_CHECK(compiled(b, moved) && find_built_editor_assembly(b.project) == first.editor_assembly);
}

CODE_BUILD_CASE(editor_classes_report_the_constructor_rule_at_the_declaration, Kind::Parallel) {
    const auto dir = editor_project("editor-classes");
    CodeBuild b;
    b.project = dir.path();
    b.editor = true;
    CodeResult result;
    std::string error;
    CB_CHECK(p::write_text(p::join(dir.path(), "editor/Classes.cs"), R"(using Jage.Editor;
[EditorPanel("nodot")] public class MissingPrefix : EditorPanel {
    public override void Build(Jage.UI.Element root) {}
}
[EditorExtension("Missing")] public abstract class AbstractTool : EditorExtension {}
[EditorExtension("Arg")] public class WithArg : EditorExtension { public WithArg(int n) {} }
[InspectorSection(typeof(int))] public class PlainClass {}
public class Container {
    [GizmoDrawer(typeof(int))] public static void BadDrawer() {}
    [InspectorSection(typeof(int))] private class Hidden : InspectorSection {
        public override void Build(InspectorBuilder b) {}
    }
}
)"));
    CB_CHECK(timed_build(b, result, error) && result.editor_error.contains("Classes.cs(") && result.editor_error.contains("JAGE0028"));
    for (const char* name : {"AbstractTool", "WithArg", "PlainClass", "Hidden"}) CB_CHECK(result.editor_error.contains(name));
    CB_CHECK(result.editor_error.contains("JAGE0029") && result.editor_error.contains("nodot"));
    CB_CHECK(result.editor_error.contains("JAGE0030") && result.editor_error.contains("BadDrawer"));
    CB_CHECK(!result.editor_error.contains("EditorEntries.g.cs"));
}

CODE_BUILD_CASE(an_editor_command_has_typed_arguments_and_a_project_name, Kind::Parallel) {
    const jage::test::TempDir dir = editor_project("editor-command");
    CodeBuild b;
    b.project = dir.path();
    b.editor = true;
    CodeResult result;
    std::string error;
    const auto path = p::join(dir.path(), "editor/Commands.cs");
    CB_CHECK(p::write_text(path, R"(using Jage.Editor;
public static class Commands {
    [System.Runtime.CompilerServices.ModuleInitializer] public static void Initialize() {}
    [BakeStep("lights.bake")] public static void Bake(EditorContext c) {}
    [EditorCommand("cli.open")] public static void Open(EditorContext c) {}
    [EditorCommand("lights.set")] public static void Set(EditorContext c, object value) {}
    [EditorCommand("lights.read")] public static int Read() => 5;
}
)"));
    CB_CHECK(timed_build(b, result, error) && !result.assembly.empty() && result.editor_error.contains("JAGE0027"));
    for (const char* reason : {"project prefix", "string, bool, int", "static void method", "taking BakeContext", "module initializer"}) CB_CHECK(result.editor_error.contains(reason));
    CB_CHECK(p::write_text(path, R"(using Jage.Editor;
public static class Commands {
    [EditorCommand("lights.set")] public static void Set(EditorContext c, int watts, bool on, float red, double green, string @class) {}
}
)"));
    CB_CHECK(compiled(b, result) && !result.editor_assembly.empty());
}

CODE_BUILD_CASE(editor_work_ends_with_the_callback_and_instance_events_are_allowed, Kind::Parallel) {
    const jage::test::TempDir dir = editor_project("editor-lifetime");
    CodeBuild b;
    b.project = dir.path();
    b.editor = true;
    CodeResult result;
    std::string error;
    const auto path = p::join(dir.path(), "editor/Work.cs");
    CB_CHECK(p::write_text(path, R"(using Worker = System.Threading.Thread;
using Clock = System.Threading.Timer;
public static class Work {
    public static void Begin() {
        _ = new Worker(() => {});
        _ = new Clock(_ => {});
        _ = System.Threading.Tasks.Task.Run(() => {});
        System.AppDomain.CurrentDomain.ProcessExit += Exit;
        System.Console.CancelKeyPress += Cancel;
        System.Runtime.Loader.AssemblyLoadContext.Default.Unloading += _ => {};
        _ = new System.IO.FileSystemWatcher();
        _ = new System.Diagnostics.Process();
    }
    private static void Exit(object? sender, System.EventArgs args) {}
    private static void Cancel(object? sender, System.ConsoleCancelEventArgs args) {}
}
)"));
    CB_CHECK(timed_build(b, result, error) && !result.assembly.empty() && result.editor_error.contains("JAGE0026"));
    std::size_t reports = 0;
    for (std::size_t pos = 0; (pos = result.editor_error.find("JAGE0026", pos)) != std::string::npos; pos += 8) ++reports;
    CB_CHECK(reports == 8);
    for (const char* reason : {"Thread can keep", "Timer can keep", "Task.Run can keep", "static event subscription",
                               "AppDomain.ProcessExit", "AssemblyLoadContext.Unloading", "FileSystemWatcher can keep", "Process can keep"})
        CB_CHECK(result.editor_error.contains(reason));
    CB_CHECK(p::write_text(path, R"(public sealed class Work {
    public event System.Action? Changed;
    public void Begin() { Changed += Handle; Changed?.Invoke(); Changed -= Handle; }
    private static void Handle() {}
}
)"));
    CB_CHECK(timed_build(b, result, error) && result.editor_error.empty() && !result.editor_assembly.empty());
}

CODE_BUILD_CASE(game_code_that_takes_editor_code_in_is_refused_with_its_file, Kind::Parallel) {
    const jage::test::TempDir dir = editor_project("editor-wall");
    CodeBuild b;
    b.project = dir.path();
    CodeResult r;
    std::string error;
    const std::string inside = p::join(dir.path(), "source/Wrong.cs");
    CB_CHECK(p::write_text(inside, "using Jage.Editor;\nnamespace Lamps { public sealed class Wrong : EditorExtension { } }\n"));
    CB_CHECK(!timed_build(b, r, error) && error.contains("JAGE0024") && names_file(error, "source/Wrong.cs") && error.contains("editor folder"));
    CB_CHECK(p::write_text(inside, "namespace Lamps { public static class Right { public static object? Make() => null; } }\n"));
    b.editor = true;
    CB_CHECK(compiled(b, r) && r.editor_error.empty());
    // a reference of the game's project to the editor folder's
    const std::string project = p::join(dir.path(), "source/Lamps.csproj");
    std::string text;
    CB_CHECK(p::read_text(project, text));
    const std::string before = text;
    const std::size_t at = text.find("  <Import Project=");
    CB_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    text.insert(at, "  <ItemGroup><Reference Include=\"Lamps.Editor\"><HintPath>" + r.editor_assembly + "</HintPath></Reference></ItemGroup>\n");
    b.editor = false;
    CB_CHECK(p::write_text(project, text) && !timed_build(b, r, error) && error.contains("JAGE0024") && error.contains("Lamps.csproj"));
    // a component only the editor would know
    b.editor = true;
    CB_CHECK(p::write_text(project, before) && p::write_text(p::join(dir.path(), "editor/Glow.cs"), "namespace Lamps.Editor { [Jage.Component(\"Glow\")] public partial struct Glow { public float watts; } }\n"));
    CB_CHECK(timed_build(b, r, error) && r.editor_error.contains("JAGE0025") && names_file(r.editor_error, "editor/Glow.cs"));
}

// The sources hash is one value for one game's code: a client and a server build, another checkout folder and CRLF line ends give the
// same, a change under tests/ leaves it, a change of the game's code moves it; the inputs hash names the role.
CODE_BUILD_CASE(the_sources_hash_is_one_value_for_both_roles_and_every_checkout, Kind::Parallel) {
    const jage::test::TempDir dir_dir = closure_project("sources");
    const std::string& dir = dir_dir.path();
    CodeBuild client, server;
    client.project = server.project = dir;
    server.server = true;
    CodeResult c, s;
    CB_CHECK(compiled(client, c) && compiled(server, s));
    CB_CHECK(c.sources.size() == 64 && c.sources == s.sources && c.inputs != s.inputs);
    CB_CHECK(assembly_sources(c.assembly) == c.sources && assembly_sources(s.assembly) == c.sources);
    CodeBuild shipping = client;
    shipping.development = false;
    CodeResult finished;
    CB_CHECK(compiled(shipping, finished) && finished.sources == c.sources && finished.inputs != c.inputs);
    const jage::test::TempDir other_dir("sources-elsewhere", false);
    const std::string& other = other_dir.path();
    (void)p::remove_directory(other);
    for (const char* f : {"project.json", "Directory.Build.props", "source/ClosureGame.csproj", "source/Thing.cs", "assemblies/Lib/Lib.csproj", "assemblies/Lib/Value.cs", "tests/Check.cs"}) {
        std::string text;
        CB_CHECK(p::read_text(p::join(dir, f), text) && p::create_directories(std::string(p::parent_path(p::join(other, f)))) && p::write_text(p::join(other, f), text));
    }
    CB_CHECK(p::write_text(p::join(other, "source/Thing.cs"), "namespace ClosureGame { public static class Thing { public static int Get() => Lib.Value.Get(); } }\r\n"));
    std::string moved, why;
    CB_CHECK(timed_hash(other, moved, why) && moved == c.sources);
    CB_CHECK(p::write_text(p::join(other, "tests/Check.cs"), "namespace ClosureGame.Tests { public static class Check { public static int Get() => 2; } }\n"));
    CB_CHECK(timed_hash(other, moved, why) && moved == c.sources);
    CB_CHECK(p::write_text(p::join(other, "assemblies/Lib/Value.cs"), "namespace Lib { public static class Value { public static int Get() => 3; } }\n"));
    CB_CHECK(timed_hash(other, moved, why) && moved != c.sources);
    (void)p::remove_directory(other);
    (void)p::remove_directory(dir);
}

namespace {
// the closure game with a server-only project, assemblies/Online, which only the server's branch of Thing.cs calls
jage::test::TempDir server_only_project(const char* tag, const char* reference = "JageRole=\"server\" ") {
    jage::test::TempDir dir_dir = closure_project(tag);
    const std::string& dir = dir_dir.path();
    const std::string online = p::join(dir, "assemblies/Online");
    CB_CHECK(p::create_directories(online));
    CB_CHECK(p::write_text(p::join(online, "Online.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>Online</AssemblyName></PropertyGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(online, "Directory.cs"), "namespace Online { public static class Directory { public static string Name() => \"zone-online-1\"; } }\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/ClosureGame.csproj"),
                             "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>ClosureGame</AssemblyName></PropertyGroup>\n"
                             "  <ItemGroup><ProjectReference Include=\"..\\assemblies\\Lib\\Lib.csproj\" />\n"
                             "    <ProjectReference Include=\"..\\assemblies\\Online\\Online.csproj\" " + std::string(reference) + "/></ItemGroup>\n"
                             "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace ClosureGame { public static class Thing {\n    public static int Get() => Lib.Value.Get();\n"
                                                            "#if JAGE_SERVER\n    public static string Zone() => global::Online.Directory.Name();\n#endif\n} }\n"));
    return dir_dir;
}
// the server's own sources hash its build left beside the assembly, empty without one
std::string server_line(const std::string& assembly) {
    std::string text;
    if (!p::read_text(assembly + ".inputs", text)) return {};
    const std::size_t at = text.find("\nserver ");
    return at == std::string::npos ? std::string() : text.substr(at + 8, 64);
}
}  // namespace

// A server-only project (JageRole="server") stays out of the client's compile and output; the server ships it, and both send one code.
CODE_BUILD_CASE(a_server_only_project_stays_out_of_the_client_and_both_roles_send_one_code, Kind::Parallel) {
    const jage::test::TempDir dir_dir = server_only_project("server-only");
    const std::string& dir = dir_dir.path();
    CodeBuild client, server;
    client.project = server.project = dir;
    server.server = true;
    CodeResult c, s, again;
    CB_CHECK(compiled(client, c) && compiled(server, s));
    CB_CHECK(c.sources.size() == 64 && s.sources == c.sources && assembly_sources(s.assembly) == c.sources);
    CB_CHECK(!p::exists(p::join(std::string(p::parent_path(c.assembly)), "Online.dll")) && p::exists(p::join(std::string(p::parent_path(s.assembly)), "Online.dll")));
    CB_CHECK(!p::exists(p::join(dir, "cache/code/compile/Online.inputs")));
    const std::string own = server_line(s.assembly);
    CB_CHECK(own.size() == 64 && own != c.sources);
    CB_CHECK(!compiled(server, again) && again.sources == c.sources && server_line(again.assembly) == own);
    (void)p::remove_directory(dir);
}

CODE_BUILD_CASE(a_client_only_edit_moves_the_servers_code_but_not_its_own_sources, Kind::Parallel) {
    const jage::test::TempDir dir_dir = closure_project("client-only");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/ClosureGame.csproj"),
                           "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                           "  <ItemGroup><ProjectReference Include=\"../assemblies/Lib/Lib.csproj\" JageRole=\"client\" /></ItemGroup>\n"
                           "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "#if !JAGE_SERVER\nnamespace ClosureGame { public static class Thing { public static int Get() => Lib.Value.Get(); } }\n#endif\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Reach.cs"), reaching("ClosureGame", "Fill();")));
    CodeBuild server, client;
    client.project = server.project = dir;
    server.server = true;
    CodeResult s, c, changed, fresh;
    // the server's compile and its client's find the same: one note
    CB_CHECK(compiled(server, s) && s.notes.size() == 1 && s.server_sources.size() == 64 && s.sources.size() == 64 && s.server_sources != s.sources);
    std::string error;
    CB_CHECK(timed_build(client, c, error) && !c.built && c.sources == s.sources && assembly_sources(s.assembly) == c.sources);
    CB_CHECK(p::exists(p::join(std::string(p::parent_path(c.assembly)), "Lib.dll")) && !p::exists(p::join(std::string(p::parent_path(s.assembly)), "Lib.dll")));
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Lib/Value.cs"), "namespace Lib { public static class Value { public static int Get() => 2; } }\n"));
    CB_CHECK(compiled(server, changed) && changed.inputs != s.inputs && changed.server_sources == s.server_sources && server_line(changed.assembly) == s.server_sources);
    CB_CHECK(timed_build(client, fresh, error) && !fresh.built && fresh.sources.size() == 64 && changed.sources == fresh.sources && code_of_sources(fresh.sources) != code_of_sources(c.sources));
    (void)p::remove_directory(dir);
}

CODE_BUILD_CASE(a_game_with_both_role_references_ships_each_assembly_only_in_its_role, Kind::Parallel) {
    const jage::test::TempDir dir_dir = server_only_project("both-roles");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/ClosureGame.csproj"),
                           "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <ItemGroup>\n"
                           "    <ProjectReference Include=\"../assemblies/Lib/Lib.csproj\" JageRole=\"client\" />\n"
                           "    <ProjectReference Include=\"../assemblies/Online/Online.csproj\" JageRole=\"server\" />\n"
                           "  </ItemGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace ClosureGame { public static class Thing {\n#if JAGE_SERVER\n"
                                                            "    public static string Zone() => global::Online.Directory.Name();\n#else\n"
                                                            "    public static int Get() => Lib.Value.Get();\n#endif\n} }\n"));
    CodeBuild server, client;
    client.project = server.project = dir;
    server.server = true;
    CodeResult s, c;
    CB_CHECK(compiled(client, c) && compiled(server, s) && c.sources.size() == 64 && s.sources == c.sources);
    const std::string client_dir(p::parent_path(c.assembly)), server_dir(p::parent_path(s.assembly));
    CB_CHECK(p::exists(p::join(client_dir, "Lib.dll")) && !p::exists(p::join(client_dir, "Online.dll")));
    CB_CHECK(p::exists(p::join(server_dir, "Online.dll")) && !p::exists(p::join(server_dir, "Lib.dll")));
    (void)p::remove_directory(dir);
}

CODE_BUILD_CASE(a_reference_with_conflicting_roles_is_refused_by_name, Kind::Parallel) {
    const jage::test::TempDir dir = server_only_project("role-conflict", "JageRole=\"server\" />\n    <ProjectReference Include=\"..\\assemblies\\Online\\Online.csproj\" JageRole=\"client\" ");
    CodeBuild client;
    client.project = dir.path();
    CodeResult c;
    std::string error;
    CB_CHECK(!timed_build(client, c, error) && error.find("assemblies/Online/Online.csproj has both JageRole=\"client\" and JageRole=\"server\"") != std::string::npos);
    (void)p::remove_directory(dir.path());
}

CODE_BUILD_CASE(a_server_closure_that_compiles_a_client_only_project_is_refused_by_name, Kind::Parallel) {
    const jage::test::TempDir dir_dir = server_only_project("client-only-leak", "JageRole=\"client\" ");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Lib/Lib.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                                                                     "  <ItemGroup><ProjectReference Include=\"../Online/Online.csproj\" /></ItemGroup>\n"
                                                                     "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CodeBuild server;
    server.project = dir;
    server.server = true;
    CodeResult s;
    std::string error;
    CB_CHECK(!timed_build(server, s, error) && error.find("compiled the client-only project assemblies/Online/Online.csproj") != std::string::npos);
    (void)p::remove_directory(dir);
}

// A one-line change in the server-only project rebuilds the server and moves its own sources hash; the code it sends stays the old client's.
CODE_BUILD_CASE(a_change_in_a_server_only_project_rebuilds_the_server_and_keeps_its_code, Kind::Parallel) {
    const jage::test::TempDir dir_dir = server_only_project("server-only-change");
    const std::string& dir = dir_dir.path();
    CodeBuild client, server;
    client.project = server.project = dir;
    server.server = true;
    CodeResult c, s, changed;
    CB_CHECK(compiled(client, c) && compiled(server, s) && s.sources == c.sources);
    const std::string own = server_line(s.assembly);
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Online/Directory.cs"), "namespace Online { public static class Directory { public static string Name() => \"zone-online-2\"; } }\n"));
    CB_CHECK(compiled(server, changed) && changed.sources == c.sources && code_of_sources(changed.sources) == code_of_sources(c.sources));
    CB_CHECK(server_line(changed.assembly).size() == 64 && server_line(changed.assembly) != own);
    (void)p::remove_directory(dir);
}

// A change in code both roles compile moves the code the server sends: the old client's no longer matches it.
CODE_BUILD_CASE(a_change_in_shared_code_moves_the_code_a_server_with_a_server_only_project_sends, Kind::Parallel) {
    const jage::test::TempDir dir_dir = server_only_project("server-only-shared");
    const std::string& dir = dir_dir.path();
    CodeBuild client, server;
    client.project = server.project = dir;
    server.server = true;
    CodeResult c, s, changed, fresh;
    CB_CHECK(compiled(client, c) && compiled(server, s) && s.sources == c.sources && !p::exists(p::join(std::string(p::parent_path(c.assembly)), "Online.dll")));
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Lib/Value.cs"), "namespace Lib { public static class Value { public static int Get() => 2; } }\n"));
    CB_CHECK(compiled(server, changed) && changed.sources.size() == 64 && code_of_sources(changed.sources) != code_of_sources(c.sources));
    // the server's build compiled the new client already: reused, it names the same code
    std::string error;
    CB_CHECK(timed_build(client, fresh, error) && !fresh.built && fresh.sources == changed.sources);
    (void)p::remove_directory(dir);
}

// A server-only project that another project of the client's closure references without JageRole would ship in the client: refused by name.
CODE_BUILD_CASE(a_client_closure_that_compiles_a_server_only_project_is_refused_by_name, Kind::Parallel) {
    const jage::test::TempDir dir_dir = server_only_project("server-only-leak");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Lib/Lib.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>Lib</AssemblyName></PropertyGroup>\n"
                                                                     "  <ItemGroup><ProjectReference Include=\"..\\Online\\Online.csproj\" /></ItemGroup>\n"
                                                                     "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CodeBuild client;
    client.project = dir;
    CodeResult c;
    std::string error;
    CB_CHECK(!timed_build(client, c, error) && error.find("compiled the server-only project assemblies/Online/Online.csproj") != std::string::npos);
    (void)p::remove_directory(dir);
}

// Two server builds of one tree with a server-only project at once: the second waits for the first's whole result, its client's code
// included, and the server's assembly never has code 0 beside it, which a run loading it then would send.
CODE_BUILD_CASE(two_server_builds_of_a_tree_with_a_server_only_project_at_once_share_one_result, Kind::Parallel) {
    const jage::test::TempDir dir_dir = server_only_project("server-only-twice");
    const std::string& dir = dir_dir.path();
    CodeBuild client, server;
    client.project = server.project = dir;
    server.server = true;
#if defined(_WIN32)
    const char* os = "windows";
#elif defined(__APPLE__)
    const char* os = "macos";
#else
    const char* os = "linux";
#endif
    const std::string assembly = p::join(dir, std::string("cache/code/csharp/out-server-") + os + "/ClosureGame/Release/net10.0/ClosureGame.dll");
    std::atomic<bool> done{false};
    std::atomic<int> zero{0};
    std::thread reader([&] {
        while (!done.load()) {
            if (assembly_sources(assembly) == "untrusted") ++zero;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    CodeResult first, second, c;
    std::string first_error, second_error;
    bool second_ok = false;
    std::thread other([&] { second_ok = build_project_code(server, second, second_error); });
    const bool first_ok = build_project_code(server, first, first_error);
    other.join();
    done = true;
    reader.join();
    CB_CHECK(zero.load() == 0 && first.assembly == assembly);
    if (!first_ok || !second_ok) job_print("    %s %s\n", first_error.c_str(), second_error.c_str());
    std::string error;
    CB_CHECK(first_ok && second_ok && first.built != second.built);
    CB_CHECK(timed_build(client, c, error) && !c.built && c.sources.size() == 64);
    CB_CHECK(first.sources == c.sources && second.sources == c.sources && assembly_sources(first.assembly) == c.sources);
    (void)p::remove_directory(dir);
}

// A JageRole reference after the import of Jage.Game.targets stays in the client: the client's build fails and says where it must stand.
CODE_BUILD_CASE(a_server_only_reference_after_the_engine_targets_is_refused_in_the_client, Kind::Parallel) {
    const jage::test::TempDir dir_dir = server_only_project("server-only-late");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/ClosureGame.csproj"),
                             "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>ClosureGame</AssemblyName></PropertyGroup>\n"
                             "  <ItemGroup><ProjectReference Include=\"..\\assemblies\\Lib\\Lib.csproj\" /></ItemGroup>\n"
                             "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n"
                             "  <ItemGroup><ProjectReference Include=\"..\\assemblies\\Online\\Online.csproj\" JageRole=\"server\" /></ItemGroup>\n</Project>\n"));
    CodeBuild client;
    client.project = dir;
    CodeResult c;
    std::string error;
    CB_CHECK(!timed_build(client, c, error) && error.find("source/ClosureGame.csproj keeps its JageRole=\"server\" reference to assemblies/Online/Online.csproj in the client") != std::string::npos);
    (void)p::remove_directory(dir);
}

// The server-only project's assembly referenced as a file (a HintPath to its DLL) would ship it in the client: refused by name.
CODE_BUILD_CASE(a_server_only_assembly_referenced_as_a_file_is_refused_in_the_client, Kind::Parallel) {
    const jage::test::TempDir dir_dir = server_only_project("server-only-file");
    const std::string& dir = dir_dir.path();
    CodeBuild client, server;
    client.project = server.project = dir;
    server.server = true;
    CodeResult s, c;
    CB_CHECK(compiled(server, s));
    std::vector<std::uint8_t> online;
    CB_CHECK(p::read_file(p::join(std::string(p::parent_path(s.assembly)), "Online.dll"), online) && p::create_directories(p::join(dir, "assemblies/Prebuilt")) &&
             p::write_file(p::join(dir, "assemblies/Prebuilt/Online.dll"), online));
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Lib/Lib.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>Lib</AssemblyName></PropertyGroup>\n"
                                                                     "  <ItemGroup><Reference Include=\"Online\"><HintPath>..\\Prebuilt\\Online.dll</HintPath></Reference></ItemGroup>\n"
                                                                     "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    std::string error;
    CB_CHECK(!timed_build(client, c, error) && error.find("references Online.dll, the assembly of a server-only project, as a file") != std::string::npos);
    (void)p::remove_directory(dir);
}

// Inputs outside the project folders that a project or build file names: a prebuilt DLL by HintPath, a props file by Import, the
// .editorconfig above the code, and an assembly project.json names: a change to any of them rebuilds or moves the sources hash.
CODE_BUILD_CASE(inputs_a_project_names_outside_its_folders_rebuild_when_they_change, Kind::Parallel) {
    const jage::test::TempDir dir_dir = closure_project("outside");
    const std::string& dir = dir_dir.path();
    const std::string pre = p::join(dir, "assemblies/Prebuilt"), shared = p::join(dir, "shared");
    CB_CHECK(p::create_directories(pre) && p::create_directories(shared));
    std::vector<std::uint8_t> dep, other;
    CB_CHECK(p::read_file(find_script_file("depgame/DepGame.dll"), dep) && p::read_file(find_script_file("TestGame.dll"), other));
    CB_CHECK(p::write_file(p::join(pre, "Prebuilt.dll"), dep));
    CB_CHECK(p::write_text(p::join(shared, "extra.props"), "<Project>\n  <PropertyGroup><ClosureExtra>1</ClosureExtra></PropertyGroup>\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, ".editorconfig"), "root = true\n[*.cs]\nindent_size = 4\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/ClosureGame.csproj"),
                             "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>ClosureGame</AssemblyName></PropertyGroup>\n"
                             "  <Import Project=\"..\\shared\\extra.props\" />\n"
                             "  <ItemGroup><ProjectReference Include=\"..\\assemblies\\Lib\\Lib.csproj\" />\n"
                             "    <Reference Include=\"Prebuilt\"><HintPath>..\\assemblies\\Prebuilt\\Prebuilt.dll</HintPath></Reference></ItemGroup>\n"
                             "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CodeBuild client;
    client.project = dir;
    CodeResult r;
    CB_CHECK(compiled(client, r));
    CB_CHECK(!compiled(client, r) && r.inputs.size() == 64);
    CB_CHECK(p::write_file(p::join(pre, "Prebuilt.dll"), other));
    CB_CHECK(compiled(client, r));
    CB_CHECK(p::write_text(p::join(shared, "extra.props"), "<Project>\n  <PropertyGroup><ClosureExtra>2</ClosureExtra></PropertyGroup>\n</Project>\n"));
    CB_CHECK(compiled(client, r));
    CB_CHECK(p::write_text(p::join(dir, ".editorconfig"), "root = true\n[*.cs]\nindent_size = 2\n"));
    CB_CHECK(compiled(client, r));
    std::string before, after, why;
    CB_CHECK(p::write_text(p::join(dir, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Closure Game\", \"settings\": {\"player\": {\"assemblies\": [\"assemblies/Prebuilt/Named.dll\"]}}}\n"));
    CB_CHECK(p::write_file(p::join(pre, "Named.dll"), dep) && timed_hash(dir, before, why));
    CB_CHECK(p::write_file(p::join(pre, "Named.dll"), other) && timed_hash(dir, after, why) && before != after);
    (void)p::remove_directory(dir);
}

// An input named through an MSBuild property is never trusted: every build compiles and says why, for the stamp and the sources hash;
// a --csproj build drops the hashes a stamped build left beside the assembly, so the loader names them unknown.
CODE_BUILD_CASE(an_input_it_cannot_follow_compiles_every_time_and_a_csproj_build_leaves_no_stale_hashes, Kind::Parallel) {
    const jage::test::TempDir dir_dir = closure_project("untrusted");
    const std::string& dir = dir_dir.path();
    CodeBuild client;
    client.project = dir;
    CodeResult r;
    CB_CHECK(compiled(client, r) && assembly_inputs(r.assembly).size() == 64);
    CodeBuild file;
    file.csproj = p::join(dir, "source/ClosureGame.csproj");
    std::string error;
    CB_CHECK(timed_build(file, r, error) && assembly_inputs(r.assembly) == "unknown");
    const std::size_t mark = info_mark();
    CB_CHECK(p::write_text(p::join(dir, "source/ClosureGame.csproj"),
                             "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>ClosureGame</AssemblyName></PropertyGroup>\n"
                             "  <ItemGroup><ProjectReference Include=\"$(ClosureLibs)Lib.csproj\" /></ItemGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace ClosureGame { public static class Thing { public static int Get() => 1; } }\n"));
    CB_CHECK(compiled(client, r) && compiled(client, r) && r.inputs.empty() && assembly_inputs(r.assembly) == "untrusted");
    const std::vector<std::string> seen = info_since(mark);
    const auto told = std::count_if(seen.begin(), seen.end(), [](const std::string& l) { return l.find("compiles every time:") != std::string::npos && l.find("$(ClosureLibs)Lib.csproj") != std::string::npos; });
    CB_CHECK(told == 2);
    const auto sources_told = std::count_if(seen.begin(), seen.end(), [](const std::string& l) { return l.starts_with("compiled ") && l.find("sources untrusted (") != std::string::npos && l.find("$(ClosureLibs)Lib.csproj") != std::string::npos; });
    CB_CHECK(sources_told == 2 && r.sources.empty() && assembly_sources(r.assembly) == "untrusted");
    (void)p::remove_directory(dir);
}

namespace {
// a game for the sources hash: source/FormGame.csproj holds `items`, assemblies/Lib and assemblies/Prebuilt beside it
std::string form_project(const std::string& dir, const std::string& items) {
    (void)p::remove_directory(dir);
    CB_CHECK(p::create_directories(p::join(dir, "source")) && p::create_directories(p::join(dir, "assemblies/Lib")) && p::create_directories(p::join(dir, "assemblies/Prebuilt")));
    CB_CHECK(p::write_text(p::join(dir, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Form Game\"}\n"));
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Lib/Lib.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Lib/Value.cs"), "namespace Lib { public static class Value { public static int Get() => 1; } }\n"));
    // a real assembly: the compiler is given only a file the reference resolves to
    Toolchain tc;
    std::string none;
    std::vector<std::uint8_t> dll;
    CB_CHECK(find_toolchain(tc, none) && p::read_file(p::join(tc.csharp, "Jage.Testing.dll"), dll) && p::write_file(p::join(dir, "assemblies/Prebuilt/Prebuilt.dll"), dll));
    CB_CHECK(p::write_text(p::join(dir, "source/Thing.cs"), "namespace FormGame { public static class Thing { } }\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/FormGame.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <ItemGroup>\n" + items + "\n  </ItemGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    return dir;
}
jage::test::TempDir form_dir(const char* tag) { return jage::test::TempDir(std::string("form-") + tag, false); }
// whether a change of `file` below the project moves its sources hash (the reference that names it is followed)
// the project-file reader's view of a project, without a build
ProjectInputs read_inputs(const std::string& dir) {
    ProjectInputs in;
    std::string error;
    if (!project_inputs(dir, in, error)) job_print("    %s\n", error.c_str());
    return in;
}
// whether the reader follows `file` below the project: it is an input and a change of it moves the reader's value
bool reader_follows(const std::string& dir, const char* file) {
    const ProjectInputs before = read_inputs(dir);
    if (!before.why.empty()) job_print("    untrusted: %s\n", before.why.c_str());
    std::string text;
    CB_CHECK(p::read_text(p::join(dir, file), text) && p::write_text(p::join(dir, file), text + "\n"));
    const ProjectInputs after = read_inputs(dir);
    const bool named = std::find(before.names.begin(), before.names.end(), file) != before.names.end();
    if (!named) job_print("    the reader does not name %s\n", file);
    return before.why.empty() && named && before.value.size() == 64 && after.value != before.value;
}
bool reader_distrusts(const std::string& dir, const char* reason) {
    const ProjectInputs in = read_inputs(dir);
    if (!in.why.empty()) job_print("    %s\n", in.why.c_str());
    return in.value.empty() && in.why.find(reason) != std::string::npos;
}
bool followed(const std::string& dir, const char* file) {
    std::string before, after, why;
    if (!timed_hash(dir, before, why)) { job_print("    untrusted: %s\n", why.c_str()); return false; }
    std::string text;
    CB_CHECK(p::read_text(p::join(dir, file), text) && p::write_text(p::join(dir, file), text + "\n"));
    return timed_hash(dir, after, why) && after != before;
}
bool distrusted(const std::string& dir, const char* reason) {
    std::string hash, why;
    const bool trusted = timed_hash(dir, hash, why);
    if (!trusted) job_print("    %s\n", why.c_str());
    return !trusted && hash.empty() && why.find(reason) != std::string::npos;
}
}  // namespace

// The sources hash stops at the project root: a checkout one folder deeper with an .editorconfig above it gives the other checkout's
// hash, and the build stamp of such a checkout still rebuilds when that file changes; a Directory.Build.targets above makes it untrusted.
CODE_BUILD_CASE(the_sources_hash_stops_at_the_project_root_and_the_stamp_does_not, Kind::Parallel) {
    const jage::test::TempDir base_dir = form_dir("deep");
    const std::string& base = base_dir.path();
    (void)p::remove_directory(base);
    const std::string one = p::join(base, "one/game"), two = p::join(base, "two/deeper/game");
    const std::string items = "    <ProjectReference Include=\"..\\assemblies\\Lib\\Lib.csproj\" />";
    (void)form_project(one, items);
    (void)form_project(two, items);
    CB_CHECK(p::write_text(p::join(base, "two/.editorconfig"), "[*.cs]\nindent_size = 3\n"));
    std::string a, b, why;
    CB_CHECK(timed_hash(one, a, why) && timed_hash(two, b, why) && a == b);
    CB_CHECK(p::write_text(p::join(base, "two/.editorconfig"), "[*.cs]\nindent_size = 5\n") && timed_hash(two, b, why) && a == b);
    const jage::test::TempDir game_dir = closure_project("deep-stamp");
    const std::string& game = game_dir.path();
    const std::string moved = p::join(p::join(base, "two/deeper"), "stamped");
    CB_CHECK(p::create_directories(moved));
    for (const char* f : {"project.json", "source/ClosureGame.csproj", "source/Thing.cs", "assemblies/Lib/Lib.csproj", "assemblies/Lib/Value.cs", "tests/Check.cs"}) {
        std::string text;
        CB_CHECK(p::read_text(p::join(game, f), text) && p::create_directories(std::string(p::parent_path(p::join(moved, f)))) && p::write_text(p::join(moved, f), text));
    }
    CodeBuild client;
    client.project = moved;
    CodeResult r;
    CB_CHECK(compiled(client, r) && !compiled(client, r));
    const std::string sources = r.sources;
    CB_CHECK(sources.size() == 64 && p::write_text(p::join(base, "two/.editorconfig"), "[*.cs]\nindent_size = 4\n") && compiled(client, r) && r.sources == sources);
    const std::string targets = p::join(base, "two/deeper/Directory.Build.targets");
    CB_CHECK(p::write_text(targets, "<Project />\n"));
    CB_CHECK(distrusted(two, "Directory.Build.targets lies above the project root") && distrusted(two, "two/deeper/Directory.Build.targets"));
    (void)p::remove_directory(game);
    (void)p::remove_directory(base);
}

namespace {
// what a game's compiler was given: every file of its compile lists, by path
std::vector<std::string> listed_paths(const std::string& project) {
    std::vector<std::string> out;
    std::vector<p::FileInfo> entries;
    const std::string lists = p::join(project, "cache/code/compile");
    if (!p::list_directory(lists, entries)) return out;
    for (const p::FileInfo& e : entries) {
        std::string text;
        if (e.directory || !e.name.ends_with(".inputs") || !p::read_text(p::join(lists, e.name), text)) continue;
        for (std::size_t at = 0; at < text.size();) {
            const std::size_t end = std::min(text.find('\n', at), text.size());
            std::string line = text.substr(at, end - at);
            at = end + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const std::size_t space = line.find(' ');
            const std::string kind = line.substr(0, space);
            if (space == std::string::npos) continue;
            for (const char* k : {"compile", "analyzer", "additional", "config", "keyfile", "resource", "reference"})
                if (kind == k) out.push_back(line.substr(space + 1, line.find('|') == std::string::npos ? std::string::npos : line.find('|') - space - 1));
        }
    }
    return out;
}
bool below_folder(const std::string& path, const std::string& dir) {
    const std::string a = p::normalize(p::canonical_path(path)), d = p::normalize(p::canonical_path(dir));
    return !d.empty() && (a == d || a.starts_with(d.ends_with("/") ? d : d + "/"));
}
std::size_t warning_lines(const std::string& log) {
    std::size_t n = 0;
    for (std::size_t at = log.find(": warning "); at != std::string::npos; at = log.find(": warning ", at + 1)) ++n;
    return n;
}
}  // namespace

// A game's build reads nothing above its project root: inside a git repository whose .editorconfig and .globalconfig raise CA1822 to an
// error it compiles as in a clean folder, to one sources hash; an .editorconfig inside the project is the game's own.
CODE_BUILD_CASE(an_analyser_configuration_above_the_project_root_changes_neither_the_compile_nor_the_sources_hash, Kind::Parallel) {
    // the OS spelling of the folder: the compiler resolves a source by its real path, and an .editorconfig applies to the files below its spelling
    const jage::test::TempDir base_dir("form-above-config");
    const std::string base = p::canonical_path(base_dir.path());
    const std::string clean = p::join(base, "clean/game"), below = p::join(base, "repo/tests/game");
    for (const std::string& d : {clean, below})
        CB_CHECK(p::create_directories(p::join(d, "source")) && p::write_text(p::join(d, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Above Game\"}\n") &&
                   p::write_text(p::join(d, "source/Thing.cs"), "namespace AboveGame { public sealed class Thing { private int _seed; public int One() => 1; public int Seed() => _seed++; } }\n"));
    // CA1822, a member that could be static, is a suggestion by default
    CB_CHECK(p::write_text(p::join(base, "repo/.editorconfig"), "root = true\n[*.cs]\ndotnet_diagnostic.CA1822.severity = error\n"));
    CB_CHECK(p::write_text(p::join(base, "repo/.globalconfig"), "is_global = true\ndotnet_diagnostic.CA1822.severity = error\n"));
    // and a git repository: the SDK's Source Link reads its commit into the assembly's informational version
    CB_CHECK(p::create_directories(p::join(base, "repo/.git/refs/heads")) && p::create_directories(p::join(base, "repo/.git/objects")) &&
               p::write_text(p::join(base, "repo/.git/HEAD"), "ref: refs/heads/main\n") && p::write_text(p::join(base, "repo/.git/config"), "[core]\n\trepositoryformatversion = 0\n\tbare = false\n") &&
               p::write_text(p::join(base, "repo/.git/refs/heads/main"), "74b97ffc9f58c6c29d57647001e6ed758c1ab56a\n"));
    CodeBuild a, b;
    a.project = clean;
    b.project = below;
    CodeResult ra, rb;
    CB_CHECK(compiled(a, ra) && compiled(b, rb));
    job_print("    clean %s, below the configuration %s; warnings %zu and %zu\n", ra.sources.c_str(), rb.sources.c_str(), warning_lines(ra.log), warning_lines(rb.log));
    CB_CHECK(ra.sources.size() == 64 && ra.sources == rb.sources && warning_lines(ra.log) == warning_lines(rb.log));
    // what the compiler was given lies in the project, the engine or the toolchain, and names neither file above
    Toolchain tc;
    std::string error;
    CB_CHECK(find_toolchain(tc, error));
    const std::vector<std::string> paths = listed_paths(below);
    CB_CHECK(!paths.empty());
    for (const std::string& path : paths)
        if (!below_folder(path, below) && !below_folder(path, tc.csharp) && !below_folder(path, tc.dotnet_home)) {
            job_print("    outside the project, the engine and the toolchain: %s\n", path.c_str());
            CB_CHECK(false);
        }
    // inside the project the file is applied and is part of the game's sources
    CB_CHECK(p::write_text(p::join(below, ".editorconfig"), "[*.cs]\ndotnet_diagnostic.CA1822.severity = error\n"));
    CodeResult rc;
    CB_CHECK(!timed_build(b, rc, error) && error.find("CA1822") != std::string::npos);
    CB_CHECK(p::write_text(p::join(below, ".editorconfig"), "[*.cs]\ndotnet_diagnostic.CA1822.severity = none\n"));
    CB_CHECK(compiled(b, rc) && rc.sources.size() == 64 && rc.sources != ra.sources);
    // a configuration the project file names above the root reaches the compiler: the sources hash is untrusted and says why
    CB_CHECK(p::write_text(p::join(base, "repo/shared.globalconfig"), "is_global = true\n"));
    CB_CHECK(p::write_text(p::join(below, "source/AboveGame.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>AboveGame</AssemblyName></PropertyGroup>\n"
                                                                         "  <ItemGroup><EditorConfigFiles Include=\"../../../shared.globalconfig\" /></ItemGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(compiled(b, rc) && rc.sources.empty() && rc.sources_why.find("outside the project, the engine and the toolchain") != std::string::npos);
    (void)p::remove_directory(base);
}

// A project reached through a symlink (or Windows junction) resolves to its real path so its own .editorconfig applies identically and produces the same sources hash.
CODE_BUILD_CASE(a_project_reached_through_a_symlink_applies_its_editorconfig_and_keeps_one_sources_hash, Kind::Parallel) {
    const jage::test::TempDir base_dir("form-symlink-config");
    const std::string resolved_base = p::resolved_path(base_dir.path());
    const std::string base = resolved_base.empty() ? base_dir.path() : p::normalize(resolved_base);
    const std::string real_parent = p::join(base, "real"), real_game = p::join(real_parent, "game");
    const std::string parent_link = p::join(base, "link"), via_parent = p::join(parent_link, "game");
    const std::string direct_link = p::join(base, "direct");
    CB_CHECK(p::create_directories(p::join(real_game, "source")) &&
               p::write_text(p::join(real_game, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Link Game\"}\n") &&
               p::write_text(p::join(real_game, "source/Thing.cs"), "namespace LinkGame { public sealed class Thing { private int _seed; public int One() => 1; public int Seed() => _seed++; } }\n") &&
               p::write_text(p::join(real_game, ".editorconfig"), "[*.cs]\ndotnet_diagnostic.CA1822.severity = error\n"));
    CB_CHECK(p::create_directory_link(real_parent, parent_link) && p::create_directory_link(real_game, direct_link));
    CodeBuild b_real, b_parent, b_direct, b_csproj;
    b_real.project = real_game;
    b_parent.project = via_parent;
    b_direct.project = direct_link;
    CodeResult r_real, r_parent, r_direct, r_csproj;
    std::string e_real, e_parent, e_direct, e_csproj;
    CB_CHECK(!timed_build(b_real, r_real, e_real) && e_real.find("CA1822") != std::string::npos);
    CB_CHECK(!timed_build(b_parent, r_parent, e_parent) && e_parent.find("CA1822") != std::string::npos &&
               e_parent.find(via_parent) != std::string::npos && e_parent.find(real_game) == std::string::npos);
    CB_CHECK(!timed_build(b_direct, r_direct, e_direct) && e_direct.find("CA1822") != std::string::npos &&
               e_direct.find(direct_link) != std::string::npos && e_direct.find(real_game) == std::string::npos);
    b_csproj.csproj = p::join(via_parent, "source/LinkGame.csproj");
    CB_CHECK(!timed_build(b_csproj, r_csproj, e_csproj) && e_csproj.find("CA1822") != std::string::npos &&
               e_csproj.find(b_csproj.csproj) != std::string::npos && e_csproj.find(real_game) == std::string::npos);
    // once the rule is lowered, compiling through the real path and through either link yields one sources hash and shares the stamp,
    // while info diagnostics and returned assembly paths keep the path the caller gave
    CB_CHECK(p::write_text(p::join(real_game, ".editorconfig"), "[*.cs]\ndotnet_diagnostic.CA1822.severity = none\n"));
    const std::size_t mark = info_mark();
    b_real.force = true;
    b_parent.force = true;
    CB_CHECK(compiled(b_real, r_real) && compiled(b_parent, r_parent));
    CB_CHECK(r_real.sources.size() == 64 && r_parent.sources == r_real.sources);
    CB_CHECK(r_parent.assembly.starts_with(via_parent) && r_parent.assembly.find(real_game) == std::string::npos);
    CB_CHECK(!compiled(b_direct, r_direct) && r_direct.sources == r_real.sources);
    CB_CHECK(r_direct.assembly.starts_with(direct_link) && r_direct.assembly.find(real_game) == std::string::npos);
    const std::vector<std::string> info = info_since(mark, jage::core::Severity::Info);
    const bool saw_parent_compiled = std::any_of(info.begin(), info.end(), [&](const std::string& l) {
        return l.find("compiled ") != std::string::npos && l.find(via_parent) != std::string::npos && l.find(real_game) == std::string::npos;
    });
    const bool saw_direct_current = std::any_of(info.begin(), info.end(), [&](const std::string& l) {
        return l.find("is current:") != std::string::npos && l.find(direct_link) != std::string::npos && l.find(real_game) == std::string::npos;
    });
    CB_CHECK(saw_parent_compiled && saw_direct_current);
    std::string via_hash, why;
    CB_CHECK(timed_hash(via_parent, via_hash, why) && via_hash == r_real.sources);
    (void)p::remove_link(direct_link);
    (void)p::remove_link(parent_link);
    (void)p::remove_directory(base);
}

// A tab and a newline before Include are whitespace like a space: the reader follows the reference.
CODE_BUILD_CASE(a_tab_or_a_newline_before_an_attribute_is_followed, Kind::Parallel) {
    const jage::test::TempDir dir_dir = form_dir("tab");
    const std::string& dir = dir_dir.path();
    (void)form_project(dir, "    <ProjectReference\tInclude=\"..\\assemblies\\Lib\\Lib.csproj\" />");
    CB_CHECK(reader_follows(dir, "assemblies/Lib/Value.cs"));
    (void)form_project(dir, "    <ProjectReference\n        Include=\"..\\assemblies\\Lib\\Lib.csproj\" />");
    CB_CHECK(reader_follows(dir, "assemblies/Lib/Value.cs"));
    (void)p::remove_directory(dir);
}

// Spaces around '=', single quotes and another attribute first read as XML reads them: the reader follows the reference.
CODE_BUILD_CASE(spaces_around_the_equals_sign_either_quote_and_any_attribute_order_are_followed, Kind::Parallel) {
    const jage::test::TempDir dir_dir = form_dir("equals");
    const std::string& dir = dir_dir.path();
    (void)form_project(dir, "    <ProjectReference Condition = \"'$(Configuration)' != ''\" Include = '..\\assemblies\\Lib\\Lib.csproj' />");
    CB_CHECK(reader_follows(dir, "assemblies/Lib/Value.cs"));
    (void)p::remove_directory(dir);
}

// A HintPath with a Condition names its DLL like a bare one: the reader follows it.
CODE_BUILD_CASE(a_hint_path_with_a_condition_is_followed, Kind::Parallel) {
    const jage::test::TempDir dir_dir = form_dir("hint");
    const std::string& dir = dir_dir.path();
    (void)form_project(dir, "    <Reference Include=\"Jage.Testing\"><HintPath Condition=\"Exists('..\\assemblies')\">..\\assemblies\\Prebuilt\\Prebuilt.dll</HintPath></Reference>");
    CB_CHECK(reader_follows(dir, "assemblies/Prebuilt/Prebuilt.dll"));
    (void)p::remove_directory(dir);
}


// An Update the reader does not evaluate is untrusted: one of an item outside the project's folder and any ProjectReference Update;
// an Update inside the folder changes nothing the stamp misses.
CODE_BUILD_CASE(an_update_the_reader_cannot_evaluate_is_untrusted, Kind::Parallel) {
    const jage::test::TempDir dir_dir = form_dir("update");
    const std::string& dir = dir_dir.path();
    (void)form_project(dir, "    <None Update=\"settings.json\" CopyToOutputDirectory=\"PreserveNewest\" />\n    <Compile Update=\"..\\assemblies\\Lib\\Value.cs\" Visible=\"false\" />");
    CB_CHECK(reader_distrusts(dir, "Compile Update"));
    (void)form_project(dir, "    <ProjectReference Include=\"..\\assemblies\\Lib\\Lib.csproj\" />\n    <ProjectReference Update=\"..\\assemblies\\Lib\\Lib.csproj\" ReferenceOutputAssembly=\"false\" />");
    CB_CHECK(reader_distrusts(dir, "ProjectReference Update"));
    (void)form_project(dir, "    <None Update=\"settings.json\" CopyToOutputDirectory=\"PreserveNewest\" />");
    const ProjectInputs inside = read_inputs(dir);
    CB_CHECK(inside.why.empty() && inside.value.size() == 64);
    (void)p::remove_directory(dir);
}

// A form the reader cannot read makes the sources untrusted; a commented-out reference to a missing file is no reference.
CODE_BUILD_CASE(a_form_the_project_reader_cannot_read_is_untrusted, Kind::Parallel) {
    const jage::test::TempDir dir_dir = form_dir("unread");
    const std::string& dir = dir_dir.path();
    (void)form_project(dir, "    <ProjectReference Include=..\\assemblies\\Lib\\Lib.csproj />");
    CB_CHECK(reader_distrusts(dir, "without quotes"));
    (void)form_project(dir, "    <ProjectReference Include=\"..\\assemblies\\Lib\\Lib.csproj&bogus;\" />");
    CB_CHECK(reader_distrusts(dir, "entity"));
    (void)form_project(dir, "    <!-- <ProjectReference Include=\"..\\gone\\Gone.csproj\" /> -->\n    <ProjectReference Include=\"..\\assemblies\\Lib\\Lib.csproj\" />");
    CB_CHECK(reader_follows(dir, "assemblies/Lib/Value.cs"));
    (void)p::remove_directory(dir);
}

// File names hash in NFC: a checkout whose file system hands out the decomposed name gives the composed checkout's hash.
CODE_BUILD_CASE(file_names_hash_in_nfc, Kind::Parallel) {
    const jage::test::TempDir composed_dir = form_dir("nfc"), decomposed_dir = form_dir("nfd");
    const std::string& composed = composed_dir.path();
    const std::string& decomposed = decomposed_dir.path();
    (void)form_project(composed, "");
    (void)form_project(decomposed, "");
    CB_CHECK(p::write_text(p::join(composed, "source/Sch\xC3\xA4tze.cs"), "namespace FormGame { }\n"));
    CB_CHECK(p::write_text(p::join(decomposed, "source/Scha\xCC\x88tze.cs"), "namespace FormGame { }\n"));
    std::string a, b, why;
    CB_CHECK(timed_hash(composed, a, why) && timed_hash(decomposed, b, why) && a == b);
    (void)p::remove_directory(composed);
    (void)p::remove_directory(decomposed);
}

// A linked folder counts under its link's name once; a link back into the walked folders ends there instead of recursing.
CODE_BUILD_CASE(a_link_cycle_in_a_project_folder_ends_at_the_folder_it_points_to, Kind::Parallel) {
    const jage::test::TempDir dir_dir = form_dir("cycle");
    const std::string& dir = dir_dir.path();
    (void)form_project(dir, "");
    std::string before, after, why;
    CB_CHECK(timed_hash(dir, before, why));
    CB_CHECK(p::create_directories(p::join(dir, "source/Inner")) && p::write_text(p::join(dir, "source/Inner/Deep.cs"), "namespace FormGame { }\n"));
    CB_CHECK(timed_hash(dir, before, why));
    CB_CHECK(p::create_directory_link("..", p::join(dir, "source/Inner/Loop")));
    CB_CHECK(timed_hash(dir, after, why) && after == before);
    CB_CHECK(p::remove_link(p::join(dir, "source/Inner/Loop")));
    (void)p::remove_directory(dir);
}

// A .cs file in a nested bin/ the SDK compiles moves the hash; so does one in the project folder's own bin/, which the SDK compiles too
// since the engine's props put the build output under cache/ (the walk leaves that folder out, the compile lists do not).
CODE_BUILD_CASE(a_source_file_in_a_nested_bin_folder_counts, Kind::Parallel) {
    const jage::test::TempDir dir_dir = form_dir("bin");
    const std::string& dir = dir_dir.path();
    (void)form_project(dir, "");
    CB_CHECK(p::create_directories(p::join(dir, "source/Tools/bin")) && p::write_text(p::join(dir, "source/Tools/bin/Extra.cs"), "namespace FormGame { }\n"));
    CB_CHECK(p::create_directories(p::join(dir, "source/bin")) && p::write_text(p::join(dir, "source/bin/Output.cs"), "namespace FormGame { }\n"));
    std::string why, before;
    CB_CHECK(timed_hash(dir, before, why));
    CB_CHECK(followed(dir, "source/Tools/bin/Extra.cs"));
    std::string again;
    CB_CHECK(timed_hash(dir, before, why) && p::write_text(p::join(dir, "source/bin/Output.cs"), "namespace FormGame { public static class Output { } }\n") && timed_hash(dir, again, why) && again != before);
    (void)p::remove_directory(dir);
}

namespace {
// a game of one project for the pairs below: source/Game.csproj with `extra` in its project, Main.cs reading Variant.Value
void write_pair_game(const std::string& dir, const std::string& extra) {
    CB_CHECK(p::create_directories(p::join(dir, "source")));
    CB_CHECK(p::write_text(p::join(dir, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Pair Game\"}\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Game.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>PairGame</AssemblyName></PropertyGroup>\n" + extra +
                                                                      "\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Main.cs"), "namespace PairGame { public static class Main { public static int Get() => Variant.Value; } }\n"));
}
jage::test::TempDir pair_game(const std::string& tag, const std::string& extra) {
    jage::test::TempDir dir("pair-" + tag, false);
    write_pair_game(dir.path(), extra);
    return dir;
}
std::string hash_of(const std::string& dir) {
    std::string hash, why;
    if (!timed_hash(dir, hash, why)) job_print("    untrusted: %s\n", why.c_str());
    return hash;
}
std::string why_of(const std::string& dir) {
    std::string hash, why;
    return timed_hash(dir, hash, why) ? std::string() : why;
}
std::string variant(int value) { return "namespace PairGame { public static class Variant { public const int Value = " + std::to_string(value) + "; } }\n"; }
constexpr const char* kPlainVariant = "namespace PairGame { public static class Variant {\n#if GAME_HARD\n public const int Value = 2;\n#else\n public const int Value = 1;\n#endif\n} }\n";
// the plain game (pair_game without extra, kPlainVariant) built once on first use; its users only read it
struct PlainGame {
    std::string dir;
    CodeResult result;
    bool ok = false;
};
const PlainGame& plain_game() {
    static PlainGame plain;
    static std::once_flag once;
    std::call_once(once, [] {
        jage::test::TempDir own = pair_game("plain", "");
        plain.dir = own.path();
        CB_CHECK(p::write_text(p::join(plain.dir, "source/Variant.cs"), kPlainVariant));
        CodeBuild b;
        b.project = plain.dir;
        std::string error;
        plain.ok = timed_build(b, plain.result, error) && plain.result.built && plain.result.sources.size() == 64;
        if (!plain.ok) job_print("    the plain game: %s\n", error.c_str());
        const std::lock_guard lock(pool().mutex);
        pool().fixtures.push_back(std::move(own));
    });
    return plain;
}
// an unchanged project built again: true when no compiler ran
bool reused(const std::string& dir) {
    CodeBuild b;
    b.project = dir;
    CodeResult r;
    std::string error;
    if (!timed_build(b, r, error)) job_print("    %s\n", error.c_str());
    return error.empty() && !r.built;
}
// one project built, `change` applied, built again: true when the second build compiled and the sources hash moved
bool rebuilt_after(const std::string& dir, const std::function<void()>& change) {
    CodeBuild b;
    b.project = dir;
    CodeResult first, second;
    std::string error;
    if (!timed_build(b, first, error)) { job_print("    %s\n", error.c_str()); return false; }
    change();
    if (!timed_build(b, second, error)) { job_print("    %s\n", error.c_str()); return false; }
    if (!second.built || second.sources.empty() || second.sources == first.sources) job_print("    built %d, sources %s -> %s (%s)\n", second.built ? 1 : 0, first.sources.c_str(), second.sources.c_str(), second.sources_why.c_str());
    return second.built && second.sources.size() == 64 && second.sources != first.sources;
}
}  // namespace

namespace {
// a compile list's lines as the engine reads them: a line ends at LF, and a CR before it (WriteLinesToFile on Windows) is not part of it
std::vector<std::string> list_lines(const std::string& text) {
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        at = end + 1;
    }
    return lines;
}
// a compile list as MSBuild writes it on Windows: CR LF lines, the paths of items with backslashes (the generated folder keeps its slashes)
std::string windows_form(const std::string& text) {
    std::string out;
    for (std::string line : list_lines(text)) {
        const std::size_t space = line.find(' ');
        const std::string kind = line.substr(0, space);
        if (space != std::string::npos && kind != "property" && kind != "writer" && kind != "emit" && kind != "generated") {
            const std::size_t end = kind == "resource" || kind == "reference" ? std::min(line.find('|', space), line.size()) : line.size();
            std::replace(line.begin() + static_cast<std::ptrdiff_t>(space), line.begin() + static_cast<std::ptrdiff_t>(end), '/', '\\');
        }
        out += line + "\r\n";
    }
    return out;
}
// The plain game's compile lists copied into `dir` with the property `name` set to `value(old value)`: their sources hash, no build.
std::string hash_with_property(const PlainGame& plain, const std::string& dir, const char* name, const std::function<std::string(const std::string&)>& value, bool windows = false) {
    (void)p::remove_directory(dir);
    CB_CHECK(p::create_directories(dir));
    const std::string lists = p::join(plain.dir, "cache/code/compile"), key = std::string("property ") + name + "=";
    std::vector<p::FileInfo> entries;
    CB_CHECK(p::list_directory(lists, entries));
    for (const p::FileInfo& e : entries) {
        std::string text, out;
        if (e.directory || !e.name.ends_with(".inputs") || !p::read_text(p::join(lists, e.name), text)) continue;
        if (windows) text = windows_form(text);
        for (const std::string& line : list_lines(text)) out += (line.starts_with(key) ? key + value(line.substr(key.size())) : line) + "\n";
        CB_CHECK(p::write_text(p::join(dir, e.name), out));
    }
    std::string hash, why;
    if (!sources_of_lists(plain.dir, dir, hash, why)) job_print("    untrusted: %s\n", why.c_str());
    return hash;
}
jage::test::TempDir list_dir(const char* tag) { return jage::test::TempDir(std::string("lists-") + tag, false); }
}  // namespace

// The effective defines the compiler was given are in the hash (an import below cache/ that adds one: an_import_below_cache_rebuilds_when_it_changes);
// the role's JAGE_SERVER is not.
CODE_BUILD_CASE(the_effective_defines_other_than_the_roles_are_hashed, Kind::Parallel) {
    const PlainGame& plain = plain_game();
    const jage::test::TempDir dir_dir = list_dir("defines");
    const std::string& dir = dir_dir.path();
    const auto with = [](const char* define) { return [define](const std::string& old) { return old + ";" + define; }; };
    const std::string same = hash_with_property(plain, dir, "DefineConstants", [](const std::string& old) { return old; });
    const std::string easy = hash_with_property(plain, dir, "DefineConstants", with("GAME_EASY"));
    const std::string hard = hash_with_property(plain, dir, "DefineConstants", with("GAME_HARD"));
    const std::string server = hash_with_property(plain, dir, "DefineConstants", with("JAGE_SERVER"));
    // the same lists as Windows writes them
    const std::string same_windows = hash_with_property(plain, dir, "DefineConstants", [](const std::string& old) { return old; }, true);
    const std::string server_windows = hash_with_property(plain, dir, "DefineConstants", with("JAGE_SERVER"), true);
    (void)p::remove_directory(dir);
    if (server != same) {
        std::vector<p::FileInfo> entries;
        const std::string lists = p::join(plain.dir, "cache/code/compile");
        std::string text;
        for (const p::FileInfo& e : p::list_directory(lists, entries) ? entries : std::vector<p::FileInfo>{})
            if (e.name.ends_with(".inputs") && p::read_text(p::join(lists, e.name), text))
                for (const std::string& line : list_lines(text))
                    if (line.starts_with("property DefineConstants=")) job_print("    %s: %s (CR LF lines: %s)\n", e.name.c_str(), line.c_str(), text.find("\r\n") != std::string::npos ? "yes" : "no");
    }
    CB_CHECK(plain.ok && same == plain.result.sources);
    CB_CHECK(easy.size() == 64 && hard.size() == 64 && easy != hard && easy != same);
    CB_CHECK(server == same);
    CB_CHECK(same_windows == same && server_windows == same);
}

// A compiler option that changes the code (checked arithmetic, the language version) is in the hash.
CODE_BUILD_CASE(the_compiler_options_that_change_code_are_hashed, Kind::Parallel) {
    const PlainGame& plain = plain_game();
    const jage::test::TempDir dir_dir = list_dir("options");
    const std::string& dir = dir_dir.path();
    const auto set = [](const char* v) { return [v](const std::string&) { return std::string(v); }; };
    const std::string unchecked = hash_with_property(plain, dir, "CheckForOverflowUnderflow", set("false"));
    const std::string checked = hash_with_property(plain, dir, "CheckForOverflowUnderflow", set("true"));
    const std::string v13 = hash_with_property(plain, dir, "LangVersion", set("13"));
    const std::string v14 = hash_with_property(plain, dir, "LangVersion", set("14"));
    (void)p::remove_directory(dir);
    CB_CHECK(plain.ok && unchecked.size() == 64 && checked.size() == 64 && unchecked != checked);
    CB_CHECK(v13.size() == 64 && v14.size() == 64 && v13 != v14);
}

// An environment variable never reaches the compile (dotnet gets a fixed environment): MSBuild would read it as a property unseen.
CODE_BUILD_CASE(an_environment_variable_never_reaches_the_compile, Kind::Serial) {
    const PlainGame& first = plain_game();
    const jage::test::TempDir dir_dir = pair_game("environment", "");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), kPlainVariant));
    CodeBuild b;
    b.project = dir;
    CodeResult second;
    std::string error;
    CB_CHECK(first.ok && first.result.sources.size() == 64);
    CB_CHECK(p::set_env("DefineConstants", "GAME_HARD"));
    const bool built = timed_build(b, second, error);
    CB_CHECK(p::unset_env("DefineConstants"));
    CB_CHECK(built && second.built && second.sources == first.result.sources && second.content == first.result.content);
    (void)p::remove_directory(dir);
}

// ContinuousIntegrationBuild set on a CI machine would let the SDK put its source roots in front of the hashed PathMap: it never reaches the compile.
CODE_BUILD_CASE(continuous_integration_build_in_the_environment_moves_neither_the_path_map_nor_the_sources_hash, Kind::Serial) {
    const PlainGame& first = plain_game();
    const jage::test::TempDir dir_dir = pair_game("ci-build", "");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), kPlainVariant));
    CodeBuild b;
    b.project = dir;
    CodeResult second;
    std::string error;
    CB_CHECK(first.ok && first.result.sources.size() == 64);
    CB_CHECK(p::set_env("ContinuousIntegrationBuild", "true"));
    const bool built = timed_build(b, second, error);
    CB_CHECK(p::unset_env("ContinuousIntegrationBuild"));
    job_print("    without %s, with ContinuousIntegrationBuild %s\n", first.result.sources.c_str(), second.sources.c_str());
    CB_CHECK(built && second.built && second.sources == first.result.sources && second.content == first.result.content);
    (void)p::remove_directory(dir);
}

// A global.json above the project root would choose the SDK of a game's build (its version, or its paths to another SDK): the build refuses
// it by name; the project's own global.json is the one dotnet reads, and the build goes on.
CODE_BUILD_CASE(a_global_json_above_the_project_root_is_refused_by_name, Kind::Parallel) {
    const jage::test::TempDir base_dir("global-json", false);
    const std::string& base = base_dir.path();
    const std::string game = p::join(base, "repo/game"), above = p::join(base, "repo/global.json");
    CB_CHECK(p::create_directories(p::join(game, "source")) && p::write_text(p::join(game, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Json Game\"}\n") &&
               p::write_text(p::join(game, "source/Thing.cs"), "namespace JsonGame { public static class Thing { public static int One() => 1; } }\n"));
    CB_CHECK(p::write_text(above, "{\"sdk\": {\"version\": \"10.0.100\", \"rollForward\": \"latestFeature\"}}\n"));
    CodeBuild b;
    b.project = game;
    CodeResult r;
    std::string error;
    const bool refused = !timed_build(b, r, error);
    job_print("    %s\n", error.c_str());
    CB_CHECK(refused && !r.built && error.find(above) != std::string::npos && error.find("above the project root") != std::string::npos);
    CB_CHECK(p::write_text(p::join(game, "global.json"), "{\"sdk\": {\"version\": \"10.0.100\", \"rollForward\": \"latestFeature\"}}\n"));
    b.force = true;
    CB_CHECK(timed_build(b, r, error) && r.built && r.sources.size() == 64);
    (void)p::remove_directory(base);
}

namespace {
// One game of every compiled-file form below (generated attributes, an explicit Compile and an EmbeddedResource in dot folders, an item of
// its Directory.Build.props, a source a target writes, a linked folder), built once on first use; its users only read it.
struct FeatureGame {
    std::string base, dir;
    CodeResult result;
    bool ok = false;
};
const FeatureGame& feature_game() {
    static FeatureGame f;
    static std::once_flag once;
    std::call_once(once, [] {
        jage::test::TempDir own("feature", false);
        f.base = own.path();
        f.dir = p::join(f.base, "game");
        for (const char* d : {"source/A-One", "source/.local", "source/.payload", "Shared"}) CB_CHECK(p::create_directories(p::join(f.dir, d)));
        CB_CHECK(p::create_directories(p::join(f.base, "Shared")));
        CB_CHECK(p::write_text(p::join(f.dir, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Pair Game\"}\n"));
        CB_CHECK(p::write_text(p::join(f.dir, "Directory.Build.props"),
                               "<Project>\n  <Import Project=\"$(JageCSharpDir)Directory.Build.props\" Condition=\"'$(JageCSharpDir)' != ''\" />\n  <ItemGroup><Compile Include=\"../Shared/Shared.cs\" /></ItemGroup>\n</Project>\n"));
        CB_CHECK(p::write_text(p::join(f.dir, "source/Game.csproj"),
                               "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>PairGame</AssemblyName></PropertyGroup>\n"
                               "  <ItemGroup><InternalsVisibleTo Include=\"FriendA\" /><Compile Include=\".local/Hidden.cs\" /><EmbeddedResource Include=\".payload/*.txt\" />"
                               "<Compile Remove=\"A-One/**\" /><Compile Remove=\"B-Two/**\" /></ItemGroup>\n"
                               "  <Target Name=\"GenerateVariant\" BeforeTargets=\"CoreCompile\">\n"
                               "    <ReadLinesFromFile File=\"../variant.txt\"><Output TaskParameter=\"Lines\" ItemName=\"VariantLines\" /></ReadLinesFromFile>\n"
                               "    <WriteLinesToFile File=\"$(IntermediateOutputPath)Variant.g.cs\" Lines=\"@(VariantLines)\" Overwrite=\"true\" />\n"
                               "    <ItemGroup><Compile Include=\"$(IntermediateOutputPath)Variant.g.cs\" /></ItemGroup>\n  </Target>\n"
                               "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
        CB_CHECK(p::write_text(p::join(f.dir, "source/Main.cs"), "namespace PairGame { public static class Main { public static int Get() => Variant.Value + Hidden.Value + Shared.Value + Generated.Value; } }\n"));
        CB_CHECK(p::write_text(p::join(f.dir, "source/A-One/Variant.cs"), variant(1)) && p::create_directory_link("A-One", p::join(f.dir, "source/Z")));
        CB_CHECK(p::write_text(p::join(f.dir, "source/.local/Hidden.cs"), "namespace PairGame { public static class Hidden { public const int Value = 1; } }\n"));
        CB_CHECK(p::write_text(p::join(f.dir, "source/.payload/rules.txt"), "damage=1\n"));
        CB_CHECK(p::write_text(p::join(f.dir, "Shared/Shared.cs"), "namespace PairGame { public static class Shared { public const int Value = 1; } }\n"));
        CB_CHECK(p::write_text(p::join(f.base, "Shared/Shared.cs"), "namespace PairGame { public static class Shared { public const int Value = 9; } }\n"));
        CB_CHECK(p::write_text(p::join(f.dir, "variant.txt"), "namespace PairGame { public static class Generated { public const int Value = 1; } }\n"));
        CodeBuild b;
        b.project = f.dir;
        std::string error;
        f.ok = timed_build(b, f.result, error) && f.result.built && f.result.sources.size() == 64;
        if (!f.ok) job_print("    the feature game: %s %s\n", error.c_str(), f.result.sources_why.c_str());
        const std::lock_guard lock(pool().mutex);
        pool().fixtures.push_back(std::move(own));
    });
    return f;
}

void copy_file(const std::string& from, const std::string& to) {
    std::vector<std::uint8_t> bytes;
    const bool ok = p::read_file(from, bytes) && p::create_directories(std::string(p::parent_path(to))) && p::write_file(to, bytes);
    if (!ok) job_print("    cannot copy %s (%zu characters) to %s (%zu characters)\n", from.c_str(), from.size(), to.c_str(), to.size());
    CB_CHECK(ok);
}
void copy_tree(const std::string& from, const std::string& to) {
    std::vector<p::FileInfo> entries;
    const bool made = p::create_directories(to);
    if (!made) job_print("    cannot create %s (%zu characters), a copy of %s\n", to.c_str(), to.size(), from.c_str());
    CB_CHECK(made);
    if (!p::list_directory(from, entries)) return;
    for (const p::FileInfo& e : entries) {
        if (e.directory) copy_tree(p::join(from, e.name), p::join(to, e.name));
        else copy_file(p::join(from, e.name), p::join(to, e.name));
    }
}

// The feature game's compiled files copied below `root` under the names they were compiled by (its link kept), and its compile lists
// rewritten to name them there: the hash function's input without a build, which a case changes in its own copy.
struct Mirror {
    std::string root, lists;
    std::string text;  // the rewritten lists
};
Mirror mirror_feature(const FeatureGame& f, const std::string& root, bool windows = false) {
    Mirror m;
    (void)p::remove_link(p::join(root, "source/Z"));
    (void)p::remove_directory(root);
    CB_CHECK(p::create_directories(p::join(root, "cache/code/packages")) && p::create_directories(p::join(root, "source/A-One")));
    CB_CHECK(p::create_directory_link("A-One", p::join(root, "source/Z")));
    m.root = p::normalize(p::canonical_path(root));
    m.lists = p::join(root, "lists");
    CB_CHECK(p::create_directories(m.lists));
    // MSBuild names a file by the project folder's resolved path, with backslashes on Windows
    const std::string spellings[] = {p::normalize(p::resolved_path(f.dir)) + "/", p::normalize(p::canonical_path(f.dir)) + "/", p::normalize(f.dir) + "/"};
    std::size_t moved_compiles = 0;
    std::string unmoved;
    const auto moved = [&](const std::string& path) {
        const std::string n = p::normalize(path);
        for (const std::string& s : spellings)
            if (s.size() > 1 && n.starts_with(s)) return m.root + "/" + n.substr(s.size());
        return path;
    };
    const std::string lists = p::join(f.dir, "cache/code/compile");
    std::vector<p::FileInfo> entries;
    CB_CHECK(p::list_directory(lists, entries));
    for (const p::FileInfo& e : entries) {
        std::string text, out;
        if (e.directory || !e.name.ends_with(".inputs") || !p::read_text(p::join(lists, e.name), text)) continue;
        if (windows) text = windows_form(text);
        for (std::string line : list_lines(text)) {
            const std::size_t space = line.find(' ');
            const std::string kind = line.substr(0, space);
            if (space != std::string::npos && kind != "property" && kind != "writer" && kind != "emit") {
                const std::string rest = line.substr(space + 1);
                const std::size_t bar = kind == "resource" || kind == "reference" ? rest.find('|') : std::string::npos;
                const std::string path = rest.substr(0, bar), there = moved(path);
                if (kind == "compile" && there != path) ++moved_compiles;
                else if (kind == "compile" && unmoved.empty()) unmoved = path;
                if (there != path) {
                    if (kind == "generated") copy_tree(p::normalize(path), there);
                    else if (kind != "intermediate") copy_file(p::normalize(path), there);
                    line = kind + " " + there + (bar == std::string::npos ? std::string() : rest.substr(bar));
                }
            }
            out += line + "\n";
        }
        m.text += out;
        CB_CHECK(p::write_text(p::join(m.lists, e.name), out));
    }
    // every file the feature game compiled lies in its folder: each is copied, or the copy would hash the original
    if (!unmoved.empty()) job_print("    a compiled file outside every spelling of %s: %s\n", f.dir.c_str(), unmoved.c_str());
    CB_CHECK(moved_compiles > 0 && unmoved.empty());
    return m;
}
std::string mirror_hash(const Mirror& m) {
    std::string hash, why;
    if (!sources_of_lists(m.root, m.lists, hash, why)) job_print("    untrusted: %s\n", why.c_str());
    return hash;
}
// the path of the mirrored file whose compiled name ends with `suffix`
std::string mirrored(const Mirror& m, std::string_view suffix) {
    for (std::size_t at = 0; at < m.text.size();) {
        const std::size_t end = std::min(m.text.find('\n', at), m.text.size());
        const std::string line = m.text.substr(at, end - at);
        at = end + 1;
        const std::size_t space = line.find(' '), bar = line.find('|');
        const std::string path = space == std::string::npos ? std::string() : line.substr(space + 1, bar == std::string::npos ? std::string::npos : bar - space - 1);
        if (path.starts_with(m.root) && path.ends_with(suffix)) return path;
    }
    job_print("    no compiled file ends with %.*s\n", static_cast<int>(suffix.size()), suffix.data());
    return std::string();
}
// the mirror's hash equals the feature game's, and changing `file` to `text` moves it
bool moves_hash(const FeatureGame& f, const Mirror& m, const std::string& file, const std::string& text) {
    const std::string same = mirror_hash(m);
    std::vector<std::uint8_t> kept;
    const bool read = !file.empty() && p::read_file(file, kept);
    CB_CHECK(read && p::write_text(file, text));
    const std::string changed = mirror_hash(m);
    CB_CHECK(read && p::write_file(file, kept));
    if (same != f.result.sources) job_print("    the mirror hashes %s, the feature game %s\n", same.c_str(), f.result.sources.c_str());
    return f.ok && same == f.result.sources && changed.size() == 64 && changed != same;
}
// the mirror's hash with `file` holding `text`, the file put back afterwards
std::string hash_with(const Mirror& m, const std::string& file, const std::string& text) {
    std::vector<std::uint8_t> kept;
    const bool read = !file.empty() && p::read_file(file, kept);
    CB_CHECK(read && p::write_text(file, text));
    const std::string hash = mirror_hash(m);
    CB_CHECK(read && p::write_file(file, kept));
    return hash;
}
jage::test::TempDir mirror_dir(const char* tag) { return jage::test::TempDir(std::string("mirror-") + tag, false); }
void remove_mirror(const std::string& root) {
    (void)p::remove_link(p::join(root, "source/Z"));
    (void)p::remove_directory(root);
}
}  // namespace

// The attributes the SDK generates from properties (InternalsVisibleTo, the assembly version) are compiled files: in the hash.
CODE_BUILD_CASE(generated_assembly_attributes_are_hashed, Kind::Parallel) {
    const FeatureGame& f = feature_game();
    const jage::test::TempDir root_dir = mirror_dir("attributes");
    const std::string& root = root_dir.path();
    const Mirror m = mirror_feature(f, root);
    const std::string info = mirrored(m, ".AssemblyInfo.cs");
    std::string text;
    CB_CHECK(p::read_text(info, text) && text.find("InternalsVisibleTo(\"FriendA\")") != std::string::npos);
    std::string friend_b = text;
    if (const std::size_t at = friend_b.find("FriendA"); at != std::string::npos) friend_b.replace(at, 7, "FriendB");
    CB_CHECK(moves_hash(f, m, info, friend_b));
    remove_mirror(root);
}

// A file the project compiles or embeds explicitly is hashed even in a folder the walk leaves out (a dot folder, a hidden resource glob).
CODE_BUILD_CASE(an_explicit_compile_or_resource_in_a_folder_the_walk_skips_is_hashed, Kind::Parallel) {
    const FeatureGame& f = feature_game();
    const jage::test::TempDir root_dir = mirror_dir("hidden");
    const std::string& root = root_dir.path();
    const Mirror m = mirror_feature(f, root);
    CB_CHECK(moves_hash(f, m, mirrored(m, "/source/.local/Hidden.cs"), "namespace PairGame { public static class Hidden { public const int Value = 2; } }\n"));
    CB_CHECK(moves_hash(f, m, mirrored(m, "/source/.payload/rules.txt"), "damage=2\n"));
    remove_mirror(root);
    // the same from the lists as Windows writes them
    const jage::test::TempDir windows_dir = mirror_dir("hidden-windows");
    const Mirror w = mirror_feature(f, windows_dir.path(), true);
    CB_CHECK(moves_hash(f, w, mirrored(w, "/source/.local/Hidden.cs"), "namespace PairGame { public static class Hidden { public const int Value = 2; } }\n"));
    CB_CHECK(moves_hash(f, w, mirrored(w, "/source/.payload/rules.txt"), "damage=2\n"));
    remove_mirror(windows_dir.path());
}

// An item an imported build file names is the file MSBuild resolves against the project's folder, not the importing file's: that file
// is compiled and hashed, the decoy beside the importing file is not.
CODE_BUILD_CASE(an_item_of_an_imported_build_file_is_the_file_msbuild_compiles, Kind::Parallel) {
    const FeatureGame& f = feature_game();
    const jage::test::TempDir root_dir = mirror_dir("imported");
    const std::string& root = root_dir.path();
    const Mirror m = mirror_feature(f, root);
    const std::string shared = mirrored(m, "/Shared/Shared.cs");
    CB_CHECK(shared == m.root + "/Shared/Shared.cs");
    CB_CHECK(moves_hash(f, m, shared, "namespace PairGame { public static class Shared { public const int Value = 2; } }\n"));
    remove_mirror(root);
}

// A source a build target writes before the compile (here from a file at the project root) is compiled: in the hash.
CODE_BUILD_CASE(a_source_a_target_writes_before_the_compile_is_hashed, Kind::Parallel) {
    const FeatureGame& f = feature_game();
    const jage::test::TempDir root_dir = mirror_dir("target");
    const std::string& root = root_dir.path();
    const Mirror m = mirror_feature(f, root);
    const std::string written = mirrored(m, "/Variant.g.cs");
    std::string text;
    CB_CHECK(p::read_text(written, text) && text.find("class Generated") != std::string::npos);
    CB_CHECK(moves_hash(f, m, written, "namespace PairGame { public static class Generated { public const int Value = 2; } }\n"));
    remove_mirror(root);
}

// A linked folder is hashed by what the compiler reads through it: the link pointed elsewhere moves the hash.
CODE_BUILD_CASE(a_linked_folder_is_hashed_by_what_is_compiled_through_it, Kind::Parallel) {
    const FeatureGame& f = feature_game();
    const jage::test::TempDir root_dir = mirror_dir("alias");
    const std::string& root = root_dir.path();
    const Mirror m = mirror_feature(f, root);
    const std::string same = mirror_hash(m);
    CB_CHECK(p::create_directories(p::join(root, "source/B-Two")) && p::write_text(p::join(root, "source/B-Two/Variant.cs"), variant(2)));
    CB_CHECK(p::remove_link(p::join(root, "source/Z")) && p::create_directory_link("B-Two", p::join(root, "source/Z")));
    const std::string other = mirror_hash(m);
    CB_CHECK(f.ok && same == f.result.sources && other.size() == 64 && other != same);
    remove_mirror(root);
}

// CR LF inside a verbatim or raw string is part of the compiled string: such a file keeps its bytes; a plain file still reads as LF.
CODE_BUILD_CASE(a_newline_inside_a_verbatim_or_raw_string_keeps_its_bytes, Kind::Parallel) {
    const FeatureGame& f = feature_game();
    const jage::test::TempDir root_dir = mirror_dir("verbatim");
    const std::string& root = root_dir.path();
    const Mirror m = mirror_feature(f, root);
    const std::string file = mirrored(m, "/source/.local/Hidden.cs");
    const auto verbatim = [](const char* nl) { return std::string("namespace PairGame { public static class Hidden { public const int Value = 1; public const string Text = @\"first") + nl + "second\"; } }" + nl; };
    const auto plain = [](const char* nl) { return std::string("namespace PairGame {") + nl + "public static class Hidden { public const int Value = 1; }" + nl + "}" + nl; };
    const std::string v_crlf = hash_with(m, file, verbatim("\r\n")), v_lf = hash_with(m, file, verbatim("\n"));
    const std::string p_crlf = hash_with(m, file, plain("\r\n")), p_lf = hash_with(m, file, plain("\n"));
    CB_CHECK(f.ok && v_crlf.size() == 64 && v_lf.size() == 64 && v_crlf != v_lf);
    CB_CHECK(p_crlf.size() == 64 && p_crlf == p_lf);
    remove_mirror(root);
}

// An embedded resource is hashed by its bytes: CR LF against LF in a resource is another payload.
CODE_BUILD_CASE(an_embedded_resource_keeps_its_bytes, Kind::Parallel) {
    const FeatureGame& f = feature_game();
    const jage::test::TempDir root_dir = mirror_dir("payload");
    const std::string& root = root_dir.path();
    const Mirror m = mirror_feature(f, root);
    const std::string file = mirrored(m, "/source/.payload/rules.txt");
    const std::string crlf = hash_with(m, file, "A\r\nB"), lf = hash_with(m, file, "A\nB");
    CB_CHECK(f.ok && crlf.size() == 64 && lf.size() == 64 && crlf != lf);
    remove_mirror(root);
}

// A compiled name not in NFC reaches CallerFilePath as it is spelt: with code that reads it the sources hash is untrusted and says why.
CODE_BUILD_CASE(a_file_name_not_in_nfc_that_caller_file_path_can_see_is_untrusted, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("nfd", "");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Scha\xcc\x88tze.cs"), variant(1)));
    CB_CHECK(why_of(dir).empty());
    CB_CHECK(p::write_text(p::join(dir, "source/Where.cs"), "namespace PairGame { public static class Where { public static string Of([System.Runtime.CompilerServices.CallerFilePath] string path = \"\") => path; } }\n"));
    CB_CHECK(why_of(dir).find("is not in NFC") != std::string::npos);
    (void)p::remove_directory(dir);
}

// A compiler response file adds options and files the hash does not follow: untrusted.
CODE_BUILD_CASE(a_compiler_response_file_is_untrusted, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("rsp", "  <PropertyGroup><CompilerResponseFile>../compiler.rsp</CompilerResponseFile></PropertyGroup>");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)) && p::write_text(p::join(dir, "compiler.rsp"), "/define:GAME_HARD\n"));
    CB_CHECK(why_of(dir).find("response file") != std::string::npos);
    (void)p::remove_directory(dir);
}

// A source that changes while the compiler runs leaves no hash bound to what it read: untrusted, no stamp, compiled again; an assembly
// replaced after its build is compiled again instead of reused.
CODE_BUILD_CASE(the_hash_is_bound_to_the_bytes_compiled_and_the_assembly_written, Kind::Parallel) {
    const std::string target = "  <Target Name=\"EditDuringBuild\" BeforeTargets=\"CoreCompile\" Condition=\"Exists('../edit.txt')\">\n"
                               "    <Copy SourceFiles=\"../edit.txt\" DestinationFiles=\"Variant.cs\" />\n  </Target>";
    const jage::test::TempDir dir_dir = pair_game("race", target);
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)) && p::write_text(p::join(dir, "edit.txt"), variant(2)));
    CodeBuild b;
    b.project = dir;
    CodeResult r;
    std::string error;
    CB_CHECK(timed_build(b, r, error) && r.built && r.sources.empty() && r.sources_why.find("changed while it compiled") != std::string::npos && assembly_sources(r.assembly) == "untrusted");
    // without the target (a project with its own target compiles every time) the build is stamped and reused
    CB_CHECK(p::remove_file(p::join(dir, "edit.txt")));
    CB_CHECK(p::write_text(p::join(dir, "source/Game.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>PairGame</AssemblyName></PropertyGroup>\n"
                                                                      "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(timed_build(b, r, error) && r.built && r.sources.size() == 64);
    CB_CHECK(timed_build(b, r, error) && !r.built);
    std::vector<std::uint8_t> bytes;
    CB_CHECK(p::read_file(r.assembly, bytes) && !bytes.empty());
    bytes.back() ^= 0xff;
    CB_CHECK(p::write_file(r.assembly, bytes) && timed_build(b, r, error) && r.built);
    (void)p::remove_directory(dir);
}

// What a game's own generator writes is compiled: a project property the generator reads moves the hash through its output;
// a tree whose option changed and that built again hashes like a fresh tree of the new option (the old output does not linger).
CODE_BUILD_CASE(what_a_games_generator_writes_is_hashed, Kind::Parallel) {
    const jage::test::TempDir gen_dir("pair-generator");
    const std::string& gen = gen_dir.path();
    CB_CHECK(p::write_text(p::join(gen, "Gen.csproj"),
                             "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><TargetFramework>net10.0</TargetFramework><AssemblyName>PairGen</AssemblyName></PropertyGroup>\n"
                             "  <ItemGroup>\n    <Reference Include=\"Microsoft.CodeAnalysis\"><HintPath>$(MSBuildBinPath)/Roslyn/bincore/Microsoft.CodeAnalysis.dll</HintPath><Private>false</Private></Reference>\n"
                             "    <Reference Include=\"Microsoft.CodeAnalysis.CSharp\"><HintPath>$(MSBuildBinPath)/Roslyn/bincore/Microsoft.CodeAnalysis.CSharp.dll</HintPath><Private>false</Private></Reference>\n  </ItemGroup>\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(gen, "Gen.cs"),
                             "using Microsoft.CodeAnalysis;\n[Generator]\npublic sealed class PairGenerator : IIncrementalGenerator {\n"
                             "    public void Initialize(IncrementalGeneratorInitializationContext c) {\n"
                             "        c.RegisterSourceOutput(c.AnalyzerConfigOptionsProvider, (s, o) => {\n"
                             "            o.GlobalOptions.TryGetValue(\"build_property.GameDamage\", out var d);\n"
                             "            s.AddSource(\"Variant\" + (d ?? \"0\") + \".g.cs\", \"namespace PairGame { public static class Variant { public const int Value = \" + (d ?? \"0\") + \"; } }\");\n"
                             "        });\n    }\n}\n"));
    CodeBuild gb;
    gb.csproj = p::join(gen, "Gen.csproj");
    CodeResult gr;
    std::string error;
    CB_CHECK(timed_build(gb, gr, error));
    if (!error.empty()) job_print("    %s\n", error.c_str());
    std::vector<std::uint8_t> dll;
    CB_CHECK(p::read_file(gr.assembly, dll));
    std::string h[2], again;
    for (int i = 0; i < 2; ++i) {
        const jage::test::TempDir base_dir(std::string("pair-above-") + (i == 0 ? "a" : "b"));
        const std::string& base = base_dir.path();
        const std::string dir = p::join(base, "game");
        const auto project_file = [&](const char* damage) {
            return p::write_text(p::join(dir, "source/Game.csproj"), std::string("<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>PairGame</AssemblyName><GameDamage>") + damage +
                                 "</GameDamage></PropertyGroup>\n  <ItemGroup><Analyzer Include=\"../assemblies/PairGen.dll\" /><CompilerVisibleProperty Include=\"GameDamage\" /></ItemGroup>\n"
                                 "  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n");
        };
        CB_CHECK(p::create_directories(p::join(dir, "source")) && p::create_directories(p::join(dir, "assemblies")) && p::write_file(p::join(dir, "assemblies/PairGen.dll"), dll));
        CB_CHECK(p::write_text(p::join(dir, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Pair Game\"}\n"));
        CB_CHECK(project_file(i == 0 ? "1" : "2"));
        CB_CHECK(p::write_text(p::join(dir, "source/Main.cs"), "namespace PairGame { public static class Main { public static int Get() => Variant.Value; } }\n"));
        h[i] = hash_of(dir);
        if (i == 0) {
            CB_CHECK(project_file("2"));
            again = hash_of(dir);
        }
        (void)p::remove_directory(base);
    }
    (void)p::remove_directory(gen);
    CB_CHECK(h[0].size() == 64 && h[1].size() == 64 && h[0] != h[1]);
    CB_CHECK(again == h[1]);
}

// An import below cache/ (other than the engine's location file) is walked: a change compiles again and moves the hash.
CODE_BUILD_CASE(an_import_below_cache_rebuilds_when_it_changes, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("cache-edit", "  <Import Project=\"../cache/custom.props\" />");
    const std::string& dir = dir_dir.path();
    const auto props = [&](const char* define) {
        return p::write_text(p::join(dir, "cache/custom.props"), std::string("<Project><PropertyGroup><DefineConstants>$(DefineConstants);") + define + "</DefineConstants></PropertyGroup></Project>\n");
    };
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)) && p::create_directories(p::join(dir, "cache")) && props("GAME_EASY"));
    CB_CHECK(rebuilt_after(dir, [&] { CB_CHECK(props("GAME_HARD")); }));
    CB_CHECK(reused(dir));
    (void)p::remove_directory(dir);
}

// A project with a build target of its own compiles every time: the target may read a file the stamp does not see.
CODE_BUILD_CASE(a_project_with_its_own_build_target_compiles_every_time, Kind::Parallel) {
    const std::string target = "  <Target Name=\"GenerateVariant\" BeforeTargets=\"CoreCompile\">\n"
                               "    <ReadLinesFromFile File=\"../variant.txt\"><Output TaskParameter=\"Lines\" ItemName=\"VariantLines\" /></ReadLinesFromFile>\n"
                               "    <WriteLinesToFile File=\"$(IntermediateOutputPath)Variant.g.cs\" Lines=\"@(VariantLines)\" Overwrite=\"true\" />\n"
                               "    <ItemGroup><Compile Include=\"$(IntermediateOutputPath)Variant.g.cs\" /></ItemGroup>\n  </Target>";
    const jage::test::TempDir dir_dir = pair_game("target-edit", target);
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)));
    CB_CHECK(p::write_text(p::join(dir, "variant.txt"), "namespace PairGame { public static class Generated { public const int Value = 1; } }\n"));
    CB_CHECK(rebuilt_after(dir, [&] { CB_CHECK(p::write_text(p::join(dir, "variant.txt"), "namespace PairGame { public static class Generated { public const int Value = 2; } }\n")); }));
    (void)p::remove_directory(dir);
}

// A file the project names in a folder the walk skips (a dot folder) is checked again at a reuse: a change compiles and moves the hash.
CODE_BUILD_CASE(a_file_the_project_names_in_a_dot_folder_rebuilds_when_it_changes, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("dot-edit", "  <PropertyGroup><EnableDefaultCompileItems>false</EnableDefaultCompileItems></PropertyGroup>\n"
                                                  "  <ItemGroup><Compile Include=\"Main.cs\" /><Compile Include=\".local/Variant.cs\" /><EmbeddedResource Include=\".payload/*.txt\" /></ItemGroup>");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::create_directories(p::join(dir, "source/.local")) && p::write_text(p::join(dir, "source/.local/Variant.cs"), variant(1)));
    CB_CHECK(p::create_directories(p::join(dir, "source/.payload")) && p::write_text(p::join(dir, "source/.payload/rules.txt"), "damage=1\n"));
    CB_CHECK(rebuilt_after(dir, [&] { CB_CHECK(p::write_text(p::join(dir, "source/.local/Variant.cs"), variant(2))); }));
    CB_CHECK(reused(dir));
    CB_CHECK(rebuilt_after(dir, [&] { CB_CHECK(p::write_text(p::join(dir, "source/.payload/rules.txt"), "damage=2\n")); }));
    (void)p::remove_directory(dir);
    // edited during the compile: no hash is bound to what the compiler read
    const jage::test::TempDir race_dir = pair_game("dot-race", "  <PropertyGroup><EnableDefaultCompileItems>false</EnableDefaultCompileItems></PropertyGroup>\n"
                                                   "  <ItemGroup><Compile Include=\"Main.cs\" /><Compile Include=\".local/Variant.cs\" /></ItemGroup>\n"
                                                   "  <Target Name=\"EditDuringBuild\" BeforeTargets=\"CoreCompile\">\n    <Copy SourceFiles=\"../edit.txt\" DestinationFiles=\".local/Variant.cs\" />\n  </Target>");
    const std::string& race = race_dir.path();
    CB_CHECK(p::create_directories(p::join(race, "source/.local")) && p::write_text(p::join(race, "source/.local/Variant.cs"), variant(1)) && p::write_text(p::join(race, "edit.txt"), variant(2)));
    CodeBuild b;
    b.project = race;
    CodeResult r;
    std::string error;
    CB_CHECK(timed_build(b, r, error) && r.built && r.sources.empty() && r.sources_why.find("changed while it compiled") != std::string::npos);
    (void)p::remove_directory(race);
}

// One comment line in the game's code moves its sources hash (and so the protocol version's code part); a file in tests/ does not.
CODE_BUILD_CASE(a_comment_only_edit_changes_the_sources_hash, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("comment", "");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)));
    const std::string before = hash_of(dir);
    CB_CHECK(p::create_directories(p::join(dir, "tests")) && p::write_text(p::join(dir, "tests/Notes.txt"), "a note\n"));
    const std::string with_tests = hash_of(dir);
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1) + "// one more line\n"));
    const std::string after = hash_of(dir);
    CB_CHECK(before.size() == 64 && with_tests == before && after.size() == 64 && after != before);
    (void)p::remove_directory(dir);
}

// A new file a glob takes in a folder MSBuild's default items skip (a dot folder, the project folder's own bin/) compiles again.
CODE_BUILD_CASE(a_new_file_a_glob_takes_in_a_folder_the_walk_skips_rebuilds, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("dot-new", "  <ItemGroup><EmbeddedResource Include=\".payload/*.txt\" /></ItemGroup>");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)));
    CB_CHECK(p::create_directories(p::join(dir, "source/.payload")) && p::write_text(p::join(dir, "source/.payload/rules.txt"), "damage=1\n"));
    CB_CHECK(rebuilt_after(dir, [&] { CB_CHECK(p::write_text(p::join(dir, "source/.payload/more.txt"), "speed=2\n")); }));
    CB_CHECK(rebuilt_after(dir, [&] { CB_CHECK(p::create_directories(p::join(dir, "source/bin")) && p::write_text(p::join(dir, "source/bin/Output.cs"), "namespace PairGame { }\n")); }));
    (void)p::remove_directory(dir);
}

// A game that redefines the engine's list target or keeps no generator output gives less than the compiler was given: untrusted.
CODE_BUILD_CASE(a_redefined_list_target_or_no_generator_output_is_untrusted, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("redefined", "  <Target Name=\"JageWriteCompileInputs\" />");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)));
    CB_CHECK(why_of(dir).find("left no compile list") != std::string::npos);
    (void)p::remove_directory(dir);
    const jage::test::TempDir off_dir = pair_game("emit-off", "  <PropertyGroup><EmitCompilerGeneratedFiles>false</EmitCompilerGeneratedFiles></PropertyGroup>");
    const std::string& off = off_dir.path();
    CB_CHECK(p::write_text(p::join(off, "source/Variant.cs"), variant(1)));
    CB_CHECK(why_of(off).find("keeps no generator output") != std::string::npos);
    (void)p::remove_directory(off);
}

// A referenced project that leaves no compile list (it does not import the engine's props) is untrusted, not hashed by its output.
CODE_BUILD_CASE(a_referenced_project_without_a_compile_list_is_untrusted, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("nolist", "  <ItemGroup><ProjectReference Include=\"../assemblies/Plain/Plain.csproj\" /></ItemGroup>");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)) && p::create_directories(p::join(dir, "assemblies/Plain")));
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Plain/Directory.Build.props"), "<Project />\n"));
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Plain/Plain.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><TargetFramework>net10.0</TargetFramework></PropertyGroup>\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "assemblies/Plain/Plain.cs"), "namespace Plain { public static class Value { } }\n"));
    CB_CHECK(why_of(dir).find("left no compile list") != std::string::npos);
    (void)p::remove_directory(dir);
}

// A game's own PathMap changes the paths CallerFilePath compiles: what it maps to is in the hash, the machine paths it maps from are not.
CODE_BUILD_CASE(what_a_games_path_map_maps_to_is_hashed, Kind::Parallel) {
    const PlainGame& plain = plain_game();
    const jage::test::TempDir dir_dir = list_dir("pathmap");
    const std::string& dir = dir_dir.path();
    const auto add = [](const char* entry) { return [entry](const std::string& old) { return old + "," + entry; }; };
    const std::string one = hash_with_property(plain, dir, "PathMap", add("/machine/a/=/one/"));
    const std::string two = hash_with_property(plain, dir, "PathMap", add("/machine/a/=/two/"));
    const std::string elsewhere = hash_with_property(plain, dir, "PathMap", add("/machine/b/=/one/"));
    (void)p::remove_directory(dir);
    CB_CHECK(plain.ok && one.size() == 64 && two.size() == 64 && one != two);
    CB_CHECK(elsewhere == one);
}

// A reuse checks the files of the last compile also when the sources hash is untrusted (a Directory.Build.targets above the root):
// a change only the compile lists see compiles again.
CODE_BUILD_CASE(an_untrusted_build_checks_its_compiled_files_at_a_reuse, Kind::Parallel) {
    const jage::test::TempDir base_dir("pair-untrusted-reuse");
    const std::string& base = base_dir.path();
    CB_CHECK(p::write_text(p::join(base, "Directory.Build.targets"), "<Project />\n"));
    const std::string dir = p::join(base, "game");
    CB_CHECK(p::create_directories(p::join(dir, "source/.local")));
    CB_CHECK(p::write_text(p::join(dir, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"Pair Game\"}\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Game.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>PairGame</AssemblyName><EnableDefaultCompileItems>false</EnableDefaultCompileItems></PropertyGroup>\n"
                                                                      "  <ItemGroup><Compile Include=\"Main.cs\" /><Compile Include=\".local/Variant.cs\" /></ItemGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/Main.cs"), "namespace PairGame { public static class Main { public static int Get() => Variant.Value; } }\n"));
    CB_CHECK(p::write_text(p::join(dir, "source/.local/Variant.cs"), variant(1)));
    CodeBuild b;
    b.project = dir;
    CodeResult first, second;
    std::string error;
    CB_CHECK(timed_build(b, first, error) && first.sources.empty() && first.sources_why.find("above the project root") != std::string::npos);
    CB_CHECK(p::write_text(p::join(dir, "source/.local/Variant.cs"), variant(2)));
    CB_CHECK(timed_build(b, second, error) && second.built && second.content != first.content);
    (void)p::remove_directory(base);
}

// jage script test checks the tests project's compiled files at a reuse too: a test file in a dot folder compiles the tests again.
CODE_BUILD_CASE(a_tests_file_the_walk_does_not_see_rebuilds_the_tests, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("tests-dot", "");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)) && p::create_directories(p::join(dir, "tests/.local")));
    CB_CHECK(p::write_text(p::join(dir, "tests/PairGame.Tests.csproj"),
                             "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup><AssemblyName>PairGame.Tests</AssemblyName><JageTesting>true</JageTesting><EnableDefaultCompileItems>false</EnableDefaultCompileItems></PropertyGroup>\n"
                             "  <ItemGroup><ProjectReference Include=\"../source/Game.csproj\" /><Compile Include=\"Plain.cs\" /><Compile Include=\".local/Check.cs\" /></ItemGroup>\n  <Import Project=\"$(JageCSharpDir)Jage.Game.targets\" />\n</Project>\n"));
    CB_CHECK(p::write_text(p::join(dir, "tests/.local/Check.cs"), "namespace PairGame.Tests { public static class Check { public static int Get() => 1; } }\n"));
    CB_CHECK(p::write_text(p::join(dir, "tests/Plain.cs"), "namespace PairGame.Tests { public static class Plain { } }\n"));
    CodeBuild b;
    b.project = dir;
    b.tests = true;
    CodeResult first, second;
    std::string error;
    CB_CHECK(timed_build(b, first, error) && first.built);
    if (!error.empty()) job_print("    %s\n", error.c_str());
    const std::string before = assembly_content_hash(first.test_assembly);
    CB_CHECK(p::write_text(p::join(dir, "tests/.local/Check.cs"), "namespace PairGame.Tests { public static class Check { public static int Get() => 2; } }\n"));
    CB_CHECK(timed_build(b, second, error) && second.built && assembly_content_hash(second.test_assembly) != before);
    (void)p::remove_directory(dir);
}

// A source restored with a time older than the assembly (cp -p, a checkout of an older blob) compiles its content: the assemblies are the first build's again, with --csproj too.
CODE_BUILD_CASE(a_source_restored_with_an_older_time_compiles_its_content_again, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("restored", "");
    const std::string& dir = dir_dir.path();
    const std::string game_file = p::join(dir, "source/Variant.cs"), tests_file = p::join(dir, "tests/Check.cs");
    const auto check = [](int value) { return "namespace PairGame.Tests { public static class Check { public static int Get() => " + std::to_string(value) + "; } }\n"; };
    CB_CHECK(p::create_directories(p::join(dir, "tests")) && p::write_text(game_file, variant(1)) && p::write_text(tests_file, check(1)));
    CodeBuild b;
    b.project = dir;
    b.tests = true;
    CodeResult first, second, restored;
    std::string error;
    CB_CHECK(timed_build(b, first, error) && first.built);
    const std::string first_game = assembly_content_hash(first.assembly), first_tests = assembly_content_hash(first.test_assembly);
    CB_CHECK(p::write_text(game_file, variant(2)) && p::write_text(tests_file, check(2)));
    CB_CHECK(timed_build(b, second, error) && second.built && assembly_content_hash(second.assembly) != first_game && assembly_content_hash(second.test_assembly) != first_tests);
    const std::int64_t day_ago = p::wall_ns() - 86'400'000'000'000LL;
    CB_CHECK(p::write_text(game_file, variant(1)) && p::write_text(tests_file, check(1)) && p::set_modified_time(game_file, day_ago) && p::set_modified_time(tests_file, day_ago));
    CB_CHECK(timed_build(b, restored, error) && restored.built);
    if (!error.empty()) job_print("    %s\n", error.c_str());
    const std::string game_now = assembly_content_hash(restored.assembly), tests_now = assembly_content_hash(restored.test_assembly);
    if (game_now != first_game || tests_now != first_tests) job_print("    game %s (first %s), tests %s (first %s)\n", game_now.c_str(), first_game.c_str(), tests_now.c_str(), first_tests.c_str());
    CB_CHECK(game_now == first_game && tests_now == first_tests);
    // the same for one project file built as it stands (--csproj)
    CodeBuild file_build;
    file_build.csproj = p::join(dir, "source/Game.csproj");
    CodeResult file_first, file_second, file_restored;
    CB_CHECK(p::write_text(game_file, variant(3)) && timed_build(file_build, file_first, error) && file_first.built);
    CB_CHECK(p::write_text(game_file, variant(4)) && timed_build(file_build, file_second, error) && file_second.content != file_first.content);
    CB_CHECK(p::write_text(game_file, variant(3)) && p::set_modified_time(game_file, day_ago) && timed_build(file_build, file_restored, error));
    if (!error.empty()) job_print("    %s\n", error.c_str());
    if (file_restored.content != file_first.content) job_print("    --csproj %s (first %s)\n", file_restored.content.c_str(), file_first.content.c_str());
    CB_CHECK(file_restored.content == file_first.content);
    (void)p::remove_directory(dir);
}

// A digest holds only while a write must show in the change time: not on a volume without one of its own (FAT and exFAT answer the modification
// time, whole milliseconds), and not when the file changed as late as it was read. Two records of one file keep each other's entries.
CODE_BUILD_CASE(a_kept_digest_is_trusted_only_where_a_write_shows, Kind::Parallel) {
    using jage::scripting::FileDigests;
    const std::int64_t change = 1'700'000'000'123'456'789, whole = 1'700'000'000'120'000'000, later = change + 3'600'000'000'000;
    CB_CHECK(FileDigests::trusted({.size = 1, .modified_ns = change, .changed_ns = change, .volume = 1, .file = 2}, later));
    CB_CHECK(!FileDigests::trusted({.size = 1, .modified_ns = whole, .changed_ns = whole, .volume = 1, .file = 2}, later));
    CB_CHECK(!FileDigests::trusted({.size = 1, .modified_ns = change, .changed_ns = change, .volume = 1, .file = 2}, change + 19'000'000));
    const jage::test::TempDir dir("file-digests");
    const std::string a = dir.child("a.cs"), b = dir.child("b.cs"), record = dir.child("later/digests.txt");
    CB_CHECK(p::write_text(a, "a") && p::write_text(b, "b"));
    p::sleep_ns(30'000'000);
    {
        FileDigests outer(record);
        CB_CHECK(outer.of(a) != nullptr);
        FileDigests inner(record);
        CB_CHECK(inner.of(b) != nullptr);
        inner.save();
        outer.save();
    }
    FileDigests both(record);
    CB_CHECK(both.of(a) != nullptr && both.of(b) != nullptr && both.checked() == 2 && both.read() == 0);
}

// Bug: a Play with nothing changed read every source, reference and generated file again, 39.7 s on an external drive.
CODE_BUILD_CASE(a_check_reads_no_file_it_read_before_and_a_change_behind_equal_times_compiles, Kind::Parallel) {
    const jage::test::TempDir dir_dir = pair_game("digests", "");
    const std::string& dir = dir_dir.path();
    const std::string game_file = p::join(dir, "source/Variant.cs");
    CB_CHECK(p::write_text(game_file, variant(1)));
    CodeBuild b;
    b.project = dir;
    CodeResult first, second, third, changed, waited;
    std::string error;
    CB_CHECK(timed_build(b, first, error) && first.built && first.check.read > 10);
    CB_CHECK(timed_build(b, second, error) && !second.built);
    CB_CHECK(timed_build(b, third, error) && !third.built && third.check.files > 10 && third.check.read == 0 && third.inputs == first.inputs && third.content == first.content);
    for (const CodeResult* r : {&first, &second, &third})
        job_print("    read %llu of %llu files: finding them %.3f s, contents %.3f s, the last compile's %.3f s\n", static_cast<unsigned long long>(r->check.read),
                  static_cast<unsigned long long>(r->check.files), r->check.walk_s, r->check.contents_s, r->check.lists_s);
    // as many bytes and the old modification time: only the change time tells
    p::FileInfo info;
    CB_CHECK(p::stat(game_file, info) && variant(1).size() == variant(2).size());
    CB_CHECK(p::write_text(game_file, variant(2)) && p::set_modified_time(game_file, info.modified_ns));
    CB_CHECK(timed_build(b, changed, error) && changed.built && changed.content != first.content);
    // a build that waits for another says so before it waits
    p::FileLock lock;
    CB_CHECK(lock.acquire(p::join(dir, "cache/code/build.lock")) && p::write_text(game_file, variant(3)));
    std::vector<std::string> steps;
    b.step = [&](std::string_view step) { steps.emplace_back(step); if (step.starts_with("waiting")) lock.release(); };
    CB_CHECK(timed_build(b, waited, error) && waited.built);
    CB_CHECK(steps == std::vector<std::string>({"checking the game's code", "waiting for another build of the game's code", "compiling the game's code"}));
    if (!error.empty()) job_print("    %s\n", error.c_str());
    (void)p::remove_directory(dir);
}

namespace {
// what the .NET CLI writes to put its tools folder on PATH: HKCU\Environment's Path on Windows, its two files in /etc elsewhere (dotnet/sdk ShellShim)
std::string user_environment() {
#if defined(_WIN32)
    const DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Environment", L"Path", flags, nullptr, nullptr, &size) != ERROR_SUCCESS) return "no user Path";
    std::wstring value(size / sizeof(wchar_t) + 1, L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, L"Environment", L"Path", flags, nullptr, value.data(), &size) != ERROR_SUCCESS) return "unreadable user Path";
    value.resize(wcsnlen(value.c_str(), value.size()));
    const int n = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) (void)WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), n, nullptr, nullptr);
    return "user Path " + out;
#else
    std::string out;
    for (const char* f : {"/etc/profile.d/dotnet-cli-tools-bin-path.sh", "/etc/paths.d/dotnet-cli-tools"}) {
        std::string text;
        if (p::exists(f)) out += std::string(f) + (p::read_text(f, text) ? ": " + text : std::string(" (unreadable)")) + "\n";
    }
    return out;
#endif
}
}  // namespace

// A build in a project never built before (a fresh DOTNET_CLI_HOME, the .NET CLI's first run) changes nothing of the user's environment.
CODE_BUILD_CASE(a_first_build_leaves_the_users_environment_as_it_was, Kind::Serial) {
    const jage::test::TempDir home_dir("user-home");
    const std::string& home = home_dir.path();
    // NuGet's one-time migration marker lands in this HOME, not in the runner's
    std::string old_home, old_cache, old_data;
    const bool had_home = p::get_env("HOME", old_home);
    const bool had_cache = p::get_env("JAGE_USER_CACHE_DIR", old_cache);
    const bool had_data = p::get_env("JAGE_USER_DATA_DIR", old_data);
    CB_CHECK(p::set_env("HOME", home) && p::set_env("JAGE_USER_CACHE_DIR", p::join(home, "cache")) && p::set_env("JAGE_USER_DATA_DIR", p::join(home, "data")));
    const std::string before = user_environment();
    const jage::test::TempDir dir_dir = pair_game("user-env", "");
    const std::string& dir = dir_dir.path();
    CB_CHECK(p::write_text(p::join(dir, "source/Variant.cs"), variant(1)));
    CodeBuild b;
    b.project = dir;
    CodeResult r;
    std::string error;
    const bool built = timed_build(b, r, error);
    const std::string after = user_environment();
    CB_CHECK(had_home ? p::set_env("HOME", old_home) : p::unset_env("HOME"));
    CB_CHECK(had_cache ? p::set_env("JAGE_USER_CACHE_DIR", old_cache) : p::unset_env("JAGE_USER_CACHE_DIR"));
    CB_CHECK(had_data ? p::set_env("JAGE_USER_DATA_DIR", old_data) : p::unset_env("JAGE_USER_DATA_DIR"));
    if (!built) job_print("    %s\n", error.c_str());
    if (after != before) job_print("    before:\n%s\n    after:\n%s\n", before.c_str(), after.c_str());
    CB_CHECK(built && r.built && after == before);
    (void)p::remove_directory(dir);
    (void)p::remove_directory(home);
}

#if defined(JAGE_DOTNET_ENV_FIXED)
namespace {
// "NAME=value NAME=value" as CMake's JAGE_DOTNET_ENV gives its entries without a path
bool listed(std::string_view list, std::string_view name, std::string_view value) {
    const std::string entry = std::string(name) + "=" + std::string(value);
    for (std::size_t at = list.find(entry); at != std::string_view::npos; at = list.find(entry, at + 1))
        if ((at == 0 || list[at - 1] == ' ') && (at + entry.size() == list.size() || list[at + entry.size()] == ' ')) return true;
    return false;
}
}  // namespace

// The engine's own C# build (cmake/JageDotnet.cmake) and dotnet_environment set the same dotnet variables with the same values, the unsupported first-run one neither.
JAGE_TEST(dotnet_environment, the_cmake_dotnet_calls_set_the_same_variables) {
    const std::string_view cmake = JAGE_DOTNET_ENV_FIXED;
    for (const auto& [name, value] : dotnet_environment()) {
        if (!listed(cmake, name, value)) std::printf("    JAGE_DOTNET_ENV lacks %s=%s:%s\n", name, value, JAGE_DOTNET_ENV_FIXED);
        JAGE_CHECK(listed(cmake, name, value));
    }
    for (std::size_t at = 0; at < cmake.size();) {
        const std::size_t end = std::min(cmake.find(' ', at), cmake.size());
        const std::string_view entry = cmake.substr(at, end - at);
        at = end + 1;
        if (!entry.starts_with("DOTNET_") && !entry.starts_with("MSBUILD")) continue;
        bool found = false;
        for (const auto& [name, value] : dotnet_environment()) found = found || entry == std::string(name) + "=" + value;
        if (!found) std::printf("    dotnet_environment lacks %.*s\n", static_cast<int>(entry.size()), entry.data());
        JAGE_CHECK(found);
    }
    JAGE_CHECK(listed(cmake, "DOTNET_ADD_GLOBAL_TOOLS_TO_PATH", "0") && cmake.find("DOTNET_SKIP_FIRST_TIME_EXPERIENCE") == std::string_view::npos);
}
#endif

JAGE_TEST(code_packages, a_shared_package_compiles_and_a_change_rebuilds_both_games) {
    const jage::test::TempDir temp("code-packages", false);
    const std::string kit = p::join(temp.path(), "installed/kit/1.0");
    JAGE_CHECK(p::create_directories(p::join(kit, "source")) && p::create_directories(p::join(kit, "assets")));
    JAGE_CHECK(p::write_text(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0","project":"source/Kit.csproj","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(p::write_text(p::join(kit, "Directory.Build.props"), "<Project><Import Project=\"$(JageCSharpDir)Directory.Build.props\" /></Project>"));
    JAGE_CHECK(p::write_text(p::join(kit, "source/Kit.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\"><Import Project=\"$(JageCSharpDir)Jage.Game.targets\" /></Project>"));
    const auto source = [&](int value) { return p::write_text(p::join(kit, "source/Value.cs"), "namespace Kit; public static class Value { public static int Get() => " + std::to_string(value) + "; }"); };
    JAGE_CHECK(source(1));
    const std::string installed = p::join(temp.path(), "installed"), linked_installed = p::join(temp.path(), "linked-installed");
    JAGE_CHECK(p::create_directory_link(installed, linked_installed));
    std::string previous_packages;
    const bool had_packages = p::get_env("JAGE_PACKAGES_DIR", previous_packages);
    JAGE_CHECK(p::set_env("JAGE_PACKAGES_DIR", linked_installed));
    std::vector<std::string> games;
    std::vector<CodeResult> results;
    std::string error;
    for (const char* name : {"one", "two"}) {
        const std::string game = p::join(temp.path(), name);
        games.push_back(game);
        JAGE_CHECK(p::create_directories(p::join(game, "source")));
        JAGE_CHECK(p::write_text(p::join(game, "project.json"), R"({"name":"PackageGame","packages":[{"name":"kit","version":"1.0","prefix":"kit","path":"../installed/kit/1.0"}]})"));
        if (games.size() == 2) JAGE_CHECK(p::write_text(p::join(game, "project.json"), R"({"name":"PackageGame","packages":[{"name":"kit","version":"1.0","prefix":"kit"}]})"));
        JAGE_CHECK(p::write_text(p::join(game, "source/Game.cs"), "namespace PackageGame; public static class Game { public static int Get() => Kit.Value.Get(); }"));
        CodeBuild options; options.project = game;
        CodeResult first, again;
        if (games.size() == 1) {
            JAGE_CHECK(p::remove_file(p::join(kit, "Directory.Build.props")));
            JAGE_CHECK(!build_project_code(options, first, error));
            JAGE_CHECK(error.find("does not import the engine's properties") != std::string::npos);
            JAGE_CHECK(p::write_text(p::join(kit, "Directory.Build.props"), "<Project />"));
            JAGE_CHECK(!build_project_code(options, first, error));
            JAGE_CHECK(error.find("does not import the engine's properties") != std::string::npos);
            JAGE_CHECK(p::write_text(p::join(kit, "Directory.Build.props"), "<Project><Import Project=\"$(JageCSharpDir)Directory.Build.props\" /></Project>"));
        }
        const bool ok = build_project_code(options, first, error);
        if (!ok) std::printf("package code: %s\n", error.c_str());
        JAGE_CHECK(ok && first.built);
        JAGE_CHECK(build_project_code(options, again, error) && !again.built);
        results.push_back(first);
    }
    std::vector<std::string> package_files;
    const auto list = [&](const auto& self, const std::string& folder, const std::string& relative) -> void {
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(folder, files));
        for (const auto& file : files) {
            const std::string path = relative + file.name;
            package_files.push_back(path + (file.directory ? "/" : ""));
            if (file.directory) self(self, p::join(folder, file.name), path + "/");
        }
    };
    list(list, kit, "");
    const std::vector<std::string> expected = {"Directory.Build.props", "assets/", "package.json", "source/", "source/Kit.csproj", "source/Value.cs"};
    JAGE_CHECK(package_files == expected);
    for (const auto& game : games) {
        JAGE_CHECK(p::is_directory(p::join(game, "cache/code/csharp/obj/Kit")));
        JAGE_CHECK(p::is_directory(p::join(game, "cache/code/csharp/out/Kit")));
    }
    JAGE_CHECK(results[0].content == results[1].content);
    std::vector<std::uint8_t> first_library, second_library;
    JAGE_CHECK(p::read_file(p::join(p::parent_path(results[0].assembly), "Kit.dll"), first_library));
    JAGE_CHECK(p::read_file(p::join(p::parent_path(results[1].assembly), "Kit.dll"), second_library));
    JAGE_CHECK(!first_library.empty() && first_library == second_library);
    JAGE_CHECK(source(2));
    for (std::size_t i = 0; i < games.size(); ++i) {
        CodeBuild options; options.project = games[i];
        CodeResult changed;
        JAGE_CHECK(build_project_code(options, changed, error) && changed.built && changed.inputs != results[i].inputs);
    }
    if (had_packages) JAGE_CHECK(p::set_env("JAGE_PACKAGES_DIR", previous_packages));
    else JAGE_CHECK(p::unset_env("JAGE_PACKAGES_DIR"));
}

JAGE_TEST(code_build, start_gate_source_scan_ignores_comments_strings_and_similar_names) {
    const jage::test::TempDir tmp("code-build-start-gate-scan");
    const std::string proj = tmp.child("proj");
    JAGE_CHECK(p::create_directories(p::join(proj, "source")));
    JAGE_CHECK(p::write_text(p::join(proj, "source/Fake.cs"),
                             "// [assembly: Jage.StartGate(typeof(Fake))]\n"
                             "/* [assembly: StartGate(typeof(Fake))] */\n"
                             "public static class StartGateway { public const string S = \"[assembly: Jage.StartGate(typeof(Fake))]\"; }\n"));
    JAGE_CHECK(!project_code_mentions_start_gate(proj));
    JAGE_CHECK(p::write_text(p::join(proj, "source/Real.cs"),
                             "[assembly: Jage.StartGate(typeof(RealGate))]\npublic static class RealGate { public static void BeforeWindow() {} }\n"));
    JAGE_CHECK(project_code_mentions_start_gate(proj));
}
