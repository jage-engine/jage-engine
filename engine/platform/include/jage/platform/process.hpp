#pragma once
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jage::platform {

// The command line this process started with, the program first: what the entry set, else the system's.
[[nodiscard]] std::vector<std::string> process_arguments();
// For a platform entry only (android_main): the system started the process without the command line it hands over; empty gives the
// system's back. Game and engine code never call it.
void set_process_arguments(std::vector<std::string> args);
// Whether the system runs this app debuggable (Android's FLAG_DEBUGGABLE, which jage build --development sets); false elsewhere.
[[nodiscard]] bool development_app() noexcept;
// For a platform entry only (android_main), which reads the flag once.
void set_development_app(bool development) noexcept;
// The fault switches of the environment (manual 26, "Fault switches of a development build"): on unless a release build turned them off.
[[nodiscard]] bool fault_switches() noexcept;
void set_fault_switches(bool on) noexcept;
// A fault switch's value: false when the switches are off or the variable is not set.
[[nodiscard]] bool get_fault_switch(std::string_view name, std::string& out);
// This machine is declared to have a graphics device: macOS and Windows always, elsewhere when JAGE_REQUIRE_VULKAN is set and not 0;
// never while JAGE_RHI_NO_NATIVE_DEVICE=1 hides it (manual 04, "jage test-scene").
[[nodiscard]] bool graphics_device_declared();
namespace detail {
[[nodiscard]] std::vector<std::string> system_process_arguments();  // each OS backend's, an external port's too (manual 01)
// With JAGE_TEST_STARTS_DIR set, appends this process's command line and the program to <dir>/<pid>.txt (manual 04, "Started programs").
void note_started(std::string_view program);
// `environment` with JAGE_MCP_CALLER set to 1, whatever it held, (in `storage`) for an engine child started inside an MCP call (core/mcp_caller.hpp).
[[nodiscard]] std::span<const std::pair<std::string, std::string>> mcp_marked(std::string_view program, std::span<const std::pair<std::string, std::string>> environment,
                                                                           std::vector<std::pair<std::string, std::string>>& storage);
}  // namespace detail

// Environment variables and child processes.
[[nodiscard]] bool get_env(std::string_view name, std::string& out);
[[nodiscard]] bool set_env(std::string_view name, std::string_view value);
[[nodiscard]] bool unset_env(std::string_view name);
// The names of this process's environment variables, in the system's order (desktop systems; a tool's caller).
[[nodiscard]] std::vector<std::string> environment_names();
// The variables a program needs to run here (PATH, the home, Windows' system folders) as this process has them, for a child with an exact environment.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> system_environment();
// One of those names, or TMPDIR, TEMP or TMP, in the case rule of the system.
[[nodiscard]] bool is_system_variable(std::string_view name) noexcept;
struct ProcessResult {
    int exit_code = -1;
    int signal = 0;                         // the signal that ended it (POSIX); 0 when it exited
    std::uint64_t peak_resident_bytes = 0;  // its largest resident set (wait4 on POSIX, the peak working set on Windows)
    std::string stdout_text;
    std::string stderr_text;
    std::uint32_t pid = 0;              // every run
    std::int64_t ran_ms = 0;            // from its start to its end (every run)
    bool timed_out = false;             // ended at this process's child deadline (set_child_deadline)
    // a watched run (ProcessWatch) only
    std::string watch_error;            // why the watch ended it other than at a stall (its output could not be read), empty otherwise
    bool stalled = false;               // ended by its watch: no step for the watch's stall_ms
    bool outlived_kill = false;         // still there 10 s after it was ended
    bool ended_done = false;            // ended by its watch after progress_done: its work is whole, exit_code is what it told and no stall is counted
    std::string last_step;              // the step the child started last, empty when it wrote none
    std::int64_t last_step_ms = -1;     // when it started that step, on its own clock from its start
    std::string longest_step;           // the step that took longest until the next one, "before its first step" for the start
    std::int64_t longest_step_ms = 0;
    std::string stacks_file, stacks_dump;  // what its watch wrote before it ended the child: the text and, on Windows, the dump beside it
    std::string stacks_error;              // what of the stacks is missing and why
};
// A watched run: the child appends a line to `progress_file` per step it starts (progress_step, through JAGE_PROGRESS_FILE, which the
// run sets), and a run whose file gains no line in `stall_ms` of watching is ended by its process id or handle, never by name.
struct ProcessWatch {
    std::string progress_file;
    std::int64_t stall_ms = 0;
    std::string stacks_file{};  // a child the watch ends leaves the stacks of its threads here first (manual 04, "Stacks of a child that stands"); empty: none
};
// The stacks file of a watched program that has no folder of its own: one per name in the engine's data folder, the next one replaces it.
[[nodiscard]] std::string stood_child_stacks(std::string_view name);
// Whose program a start runs (manual 04, "Program classes"); every start names one, and Unstated is refused with an Error.
enum class ProgramClass : std::uint8_t {
    Unstated = 0,
    Engine,        // jage itself, another engine's jage, a launcher
    Toolchain,     // git, a signing or platform tool
    ProjectBuild,  // a compiler or MSBuild on the project's sources
    ProjectCode,   // the project's built game
    UserSetting,   // a program the user's settings name
};
// Runs a program (no shell), waits, captures both streams; false when it cannot start. `environment` replaces or adds the child's variables
// (this process's are read, never written); with `exact` it is the child's whole environment (Windows keeps the per-drive directories).
[[nodiscard]] bool run_process(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, ProcessResult& out,
                               std::string_view working_directory = {}, std::span<const std::pair<std::string, std::string>> environment = {}, bool exact = false);
// True for a variable that names a git repository or adds configuration to one git call: GIT_DIR, GIT_WORK_TREE, GIT_INDEX_FILE,
// GIT_CONFIG_COUNT and the others of manual 04, "Git children"; GIT_CONFIG_GLOBAL, the user's own, is none.
[[nodiscard]] bool is_git_repository_variable(std::string_view name) noexcept;
// Every git child's whole environment, for run_process or Process::start with `exact`: this process's variables without the git repository
// variables and the secrets, then `own` (the call's GIT_DIR and settings) replacing or added (manual 04, "Git children").
[[nodiscard]] std::vector<std::pair<std::string, std::string>> git_environment(std::span<const std::pair<std::string, std::string>> own = {});
// The same for a git that only reads a repository; under a confinement the repository's configuration starts no program and fetches nothing.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> git_reading_environment();
// The same run under a watch: the total time is never limited, only the time without a step (manual 04, "Watched runs").
[[nodiscard]] bool run_watched(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, const ProcessWatch& watch, ProcessResult& out,
                               std::string_view working_directory = {}, std::span<const std::pair<std::string, std::string>> environment = {}, bool exact = false);
struct ProcessLimits {
    std::int64_t deadline_ns = 0;  // absolute monotonic time, zero for no limit of this run
    std::size_t tail_bytes = 0;    // kept per stream, zero for the whole stream
};
// As run_process for a tool this process answers for: it and what it started end once this process is gone, killed too (manual 04, "Tied runs").
[[nodiscard]] bool run_tied(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, ProcessResult& out, std::string_view working_directory = {},
                            std::span<const std::pair<std::string, std::string>> environment = {}, bool exact = false, ProcessLimits limits = {});
// For a program with a limit of its own, a test: a child of run_process or run_tied that still runs at `at_ns` (monotonic_ns) is ended, its
// stacks go to `stacks_file` and `ended` is told; 0 lifts the deadline. Set before the first child (manual 04, "Child deadline").
void set_child_deadline(std::int64_t at_ns, std::string_view stacks_file = {}, void (*ended)(std::string_view command, const ProcessResult& result) = nullptr);
// The child's side of a tied run of jage on macOS and Linux, once at the start of jage; nothing when JAGE_TIED_TO is not set.
void end_with_starter() noexcept;
// The child's side of a watched run: one line per step it starts into JAGE_PROGRESS_FILE; nothing when that is not set.
void progress_step(std::string_view step) noexcept;
// The last step of a watched run whose files are all written: `code` is its result, whatever its own end still takes (manual 04, "Watched runs").
void progress_done(int code) noexcept;
// Whether progress_step writes: a caller builds a step's text only then.
[[nodiscard]] bool progress_steps_on() noexcept;
// The steps of one piece of work over many items: "<what>, <done> of <count>" at its start and at most twice a second, from any thread.
class CountedSteps {
public:
    CountedSteps(std::string_view what, std::size_t count);
    void one_done() noexcept;

private:
    std::string what_;
    std::size_t count_;
    std::atomic<std::size_t> done_{0};
    std::atomic<std::int64_t> next_ns_{0};
};
[[nodiscard]] bool open_in_default_app(std::string_view path_or_url);  // file, folder or URL

// What a Process's kill and end reach: the child alone, the child and everything it started (its own group, a job), a client in the
// caller's tree whose kill reaches it alone, or the starter of a server that leaves the caller's jobs (manual 04, "Process trees").
enum class ProcessTree : std::uint8_t { Child, Whole, Client, ServerStart };
// A child process with piped stdin and stdout, and stderr piped too on request: start, write lines, read what is available, wait or kill.
class Process {
public:
    Process() = default;
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    // Without `capture_stderr` the child writes to this process's stderr; `environment` replaces or adds the child's variables, with `exact`
    // it is the child's whole environment, as run_process's. On Windows the child inherits its three standard handles and no other handle.
    [[nodiscard]] bool start(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, std::string_view working_directory = {}, bool capture_stderr = false,
                             std::span<const std::pair<std::string, std::string>> environment = {}, ProcessTree tree = ProcessTree::Child, bool exact = false);
    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] bool write(std::string_view bytes);
    // Reads whatever is available within `timeout_ms` (0: no wait); appends to out; false when the pipe closed.
    [[nodiscard]] bool read(std::string& out, int timeout_ms);
    // As read, from the stderr pipe of a start with `capture_stderr`; false without one or when it closed.
    [[nodiscard]] bool read_stderr(std::string& out, int timeout_ms);
    // Reads until `out` contains `terminator` or the timeout passes; true when found.
    [[nodiscard]] bool read_until(std::string& out, std::string_view terminator, int timeout_ms);
    void close_stdin() noexcept;
    void close_stdout() noexcept;   // the child's next write to stdout fails; read answers false from then on
    int wait(int timeout_ms = -1);  // exit code; -1 after the timeout or when a signal ended it
    void kill() noexcept;           // with ProcessTree::Whole the child's whole tree
    [[nodiscard]] std::uint32_t pid() const noexcept { return pid_; }
    // the POSIX signal that ended the child, 0 when it exited (always 0 on Windows)
    [[nodiscard]] bool exited() const noexcept { return exited_; }
    [[nodiscard]] int term_signal() const noexcept { return signal_; }
    // the system's error (errno, GetLastError) of the read that returned false; 0 at the stream's plain end, -1 without a pipe
    [[nodiscard]] int read_error() const noexcept { return read_error_; }
private:
    std::uint32_t pid_ = 0;
    [[maybe_unused]] std::intptr_t handle_ = 0;   // Windows process handle
    std::intptr_t in_ = -1, out_ = -1, err_ = -1;  // pipe ends (fd or HANDLE)
    [[maybe_unused]] std::intptr_t job_ = 0;      // Windows job of a ProcessTree::Whole or Client start
    [[maybe_unused]] bool whole_tree_ = false;  // POSIX: kill and reaping reach the child's process group
    mutable int exit_code_ = -1;        // running() records the status of a child it reaps
    mutable int signal_ = 0;
    mutable bool exited_ = false;
    int read_error_ = 0;
};
struct DetachedStart;
// A program launch_detached started, for a caller who wants to know how it ended: it goes on when this object or this process is gone.
class DetachedProgram {
public:
    DetachedProgram() = default;
    ~DetachedProgram();
    DetachedProgram(DetachedProgram&& o) noexcept
        : pid_(std::exchange(o.pid_, 0u)), handle_(std::exchange(o.handle_, std::intptr_t{0})), ended_(o.ended_), exit_code_(o.exit_code_) {}
    DetachedProgram& operator=(DetachedProgram&& o) noexcept {
        std::swap(pid_, o.pid_);
        std::swap(handle_, o.handle_);
        std::swap(ended_, o.ended_);
        std::swap(exit_code_, o.exit_code_);
        return *this;
    }
    DetachedProgram(const DetachedProgram&) = delete;
    DetachedProgram& operator=(const DetachedProgram&) = delete;
    // Whether it has ended, without a wait; `exit_code` is its own, or 128 and the number of the signal that ended it.
    [[nodiscard]] bool ended(int& exit_code) noexcept;

private:
    friend std::uint32_t launch_detached(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, const DetachedStart& how);
    std::uint32_t pid_ = 0;
    [[maybe_unused]] std::intptr_t handle_ = 0;  // Windows process handle
    bool ended_ = false;
    int exit_code_ = 0;
};
struct DetachedStart {
    std::string_view working_directory = {};  // empty: this process's
    bool own_console = false;                 // Windows: a console window of its own, in the terminal the person's settings choose; nothing elsewhere
    DetachedProgram* watch = nullptr;         // tells how the program ended
};
// Starts a program that outlives this process (an editor's external tool): own session, no inherited streams. Its pid once the program
// runs, also when it ends at once; 0 when it cannot start.
[[nodiscard]] std::uint32_t launch_detached(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, const DetachedStart& how = {});
// Runs a program on this process's own standard streams, so it answers whoever started this one. POSIX: it takes this process's place, with
// its pid and signals, and the call returns only when it cannot start; Windows: waits for the child, which ends with this process, in `exit_code`.
[[nodiscard]] bool run_in_place(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, int& exit_code);
[[nodiscard]] std::uint32_t current_process_id() noexcept;
// Runs `program` in this process's place (POSIX execv): its id, its streams and whoever waits for it stay, open files and the Dock's icon go.
// Returns only when the system cannot do that, on Windows always.
void replace_process(std::string_view program, std::span<const std::string_view> args);
// Whether the system started this process as an app and no other process waits for it (macOS: a double-click, the Dock).
[[nodiscard]] bool started_by_system();
// Asks a process to end (SIGTERM); Windows has no such request for a process without a window, and nothing happens.
void ask_process_to_end(std::uint32_t pid) noexcept;
// Bytes from the system's cryptographic generator (getentropy; Windows BCryptGenRandom): for secrets, never for simulation (manual 02, "Random numbers").
[[nodiscard]] bool secure_random(std::span<std::uint8_t> out) noexcept;
// When the kernel created this process, on the clock of monotonic_ns: the loader and the static initialisers ran after it.
// Linux tells it to 10 ms; a system that does not tell it gives the first call's time.
[[nodiscard]] std::int64_t process_start_ns() noexcept;
// Process ids are reused: a true is a strong hint, a false is certain.
[[nodiscard]] bool process_alive(std::uint32_t pid) noexcept;
// Process ids of live processes whose executable image matches `program` (canonical path), excluding the caller.
[[nodiscard]] std::vector<std::uint32_t> processes_for_executable(std::string_view program);
// The machine's host name; "unknown" when the system refuses.
[[nodiscard]] std::string host_name();
// Resident bytes of the calling process (physical footprint on macOS), 0 when unknown.
[[nodiscard]] std::uint64_t resident_bytes() noexcept;
// The most resident_bytes has been since the process started (the footprint's peak, VmHWM, the peak working set), 0 when unknown.
[[nodiscard]] std::uint64_t peak_resident_bytes() noexcept;
// Bytes the process's heap has handed out and not taken back (malloc in use, the sanitizer's allocator under one), 0 when unknown.
[[nodiscard]] std::uint64_t heap_in_use_bytes() noexcept;
// What the system's allocator kept reserved beyond the blocks in use at the last heap_in_use_bytes, not all of it resident; 0 when unknown.
[[nodiscard]] std::uint64_t heap_kept_bytes() noexcept;
// Whether a crash still reaches the system's crash reporting (Windows Error Reporting): kept by shipped programs, off in tests.
enum class CrashReports : std::uint8_t { Keep, Off };
// Turns the system's own error boxes off for this process and the children it starts: every entry calls it first (manual 04).
void quiet_system_error_boxes(CrashReports reports) noexcept;
// Gives a Windows window program the console it was started from, or a new one, for stdout and stderr that are not redirected (manual 04).
[[nodiscard]] bool attach_console() noexcept;
// A person reads standard output as it is written: a terminal or console, neither a pipe nor a file, outside batch mode.
[[nodiscard]] bool input_is_terminal() noexcept;
[[nodiscard]] bool output_is_terminal() noexcept;
// One line to the system's debugger output (OutputDebugString on Windows); nothing on the other systems.
void debugger_output(std::string_view line) noexcept;
// Reads standard input's file descriptor without the C library's stream lock: bytes read, 0 at its end, -1 on an error.
[[nodiscard]] std::int64_t read_standard_input(std::span<char> into) noexcept;

}  // namespace jage::platform
