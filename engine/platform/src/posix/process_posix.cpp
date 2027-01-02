#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#if !defined(__ANDROID__)
#include <spawn.h>
#endif
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#if !defined(__APPLE__) && !defined(__ANDROID__)
#include <sys/random.h>
#endif

#if defined(__APPLE__)
#include <crt_externs.h>
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <TargetConditionals.h>
#include <sys/sysctl.h>
#elif defined(__ANDROID__) || defined(__GLIBC__)
#include <malloc.h>
#elif defined(__EMSCRIPTEN__)
#include <emscripten/heap.h>
#include <malloc.h>
#endif
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define JAGE_SANITIZER_HEAP 1
#endif
#endif
#if !defined(JAGE_SANITIZER_HEAP) && (defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__))
#define JAGE_SANITIZER_HEAP 1
#endif
#if defined(JAGE_SANITIZER_HEAP)
#include <sanitizer/allocator_interface.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/apple_system.hpp"
#if JAGE_OS_MACOS
#include <libproc.h>
#include <limits.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <dirent.h>
#include <limits.h>
#endif
#include "jage/core/diagnostics.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/platform_lacks.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/large_blocks.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "../common/process_stacks.hpp"
#include "../common/progress_steps.hpp"
#include "../common/start_kinds.hpp"
#include "interrupted.hpp"
#include "open_file.hpp"

extern char** environ;

namespace jage::platform {
namespace {
constexpr std::string_view kTiedTo = "JAGE_TIED_TO";  // the pid whose end is a tied run's end
}  // namespace

std::vector<std::string> detail::system_process_arguments() {
    std::vector<std::string> out;
#if defined(__APPLE__)
    const int argc = *_NSGetArgc();
    char** argv = *_NSGetArgv();
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i] != nullptr ? argv[i] : "");
#else
    std::FILE* f = std::fopen("/proc/self/cmdline", "rb");
    if (f == nullptr) return out;
    std::string arg;
    for (int c = std::fgetc(f); c != EOF; c = std::fgetc(f)) {
        if (c == 0) { out.push_back(arg); arg.clear(); }
        else arg.push_back(static_cast<char>(c));
    }
    if (!arg.empty()) out.push_back(arg);
    std::fclose(f);
#endif
    return out;
}

bool get_env(std::string_view name, std::string& out) {
    const char* v = std::getenv(std::string(name).c_str());
    if (v == nullptr) return false;
    out = v;
    return true;
}

bool set_env(std::string_view name, std::string_view value) {
    return ::setenv(std::string(name).c_str(), std::string(value).c_str(), 1) == 0;
}

bool unset_env(std::string_view name) { return ::unsetenv(std::string(name).c_str()) == 0; }

std::vector<std::string> environment_names() {
    std::vector<std::string> names;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view entry(*e);
        const std::size_t eq = entry.find('=');
        if (eq != 0 && eq != std::string_view::npos) names.emplace_back(entry.substr(0, eq));
    }
    return names;
}

namespace {
// Tells the watch guard of a child started (its pid) or ended (minus its pid); 0 starts the guard alone.
void guard_note(pid_t v);

// an end on a standard fd (a parent started with one closed) moves above 2, so no dup2 of a child lands on itself
bool above_standard(int fds[2]) {
    for (int i = 0; i < 2; ++i) {
        if (fds[i] > 2) continue;
        const int moved = ::fcntl(fds[i], F_DUPFD_CLOEXEC, 3);
        if (moved < 0) { ::close(fds[0]); ::close(fds[1]); return false; }
        ::close(fds[i]);
        fds[i] = moved;
    }
    return true;
}
// a pipe whose two ends no other child inherits: posix_spawn's dup2 clears the flag on the child's copy alone
bool pipe_cloexec(int fds[2]) {
#if defined(__linux__)
    if (::pipe2(fds, O_CLOEXEC) != 0) return false;
#else
    if (::pipe(fds) != 0) return false;
    for (int i = 0; i < 2; ++i) (void)::fcntl(fds[i], F_SETFD, FD_CLOEXEC);
#endif
    return above_standard(fds);
}

// both streams at once: a child that fills one pipe while the other is still open never waits on this process
// false when `until` (monotonic_ns, 0: no end) comes first
bool drain_both(int out_fd, int err_fd, std::string& out, std::string& err, std::int64_t until = 0, std::size_t tail = 0) {
    pollfd fds[2] = {{out_fd, POLLIN, 0}, {err_fd, POLLIN, 0}};
    std::string* into[2] = {&out, &err};
    char buf[16384];
    int open = 2;
    while (open > 0) {
        const std::int64_t left = until == 0 ? 0 : (until - monotonic_ns()) / 1'000'000;
        if (until != 0 && left <= 0) return false;
        const int r = ::poll(fds, 2, until == 0 ? -1 : static_cast<int>(std::min<std::int64_t>(left, 60'000)));
        if (r < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < 2; ++i) {
            if (fds[i].fd < 0 || fds[i].revents == 0) continue;
            const ssize_t n = ::read(fds[i].fd, buf, sizeof buf);
            if (n > 0) { detail::capture(*into[i], {buf, static_cast<std::size_t>(n)}, tail); continue; }
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            fds[i].fd = -1;
            --open;
        }
    }
    return true;
}

// Whether the child ends before `until`; it stays unreaped.
bool ends_before(pid_t pid, std::int64_t until) {
    for (int wait_ms = 1;; wait_ms = std::min(wait_ms * 2, 50)) {
        siginfo_t info{};
        const int r = ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
        if ((r == 0 && info.si_pid == pid) || (r < 0 && errno != EINTR)) return true;
        if (monotonic_ns() >= until) return false;
        (void)::poll(nullptr, 0, wait_ms);
    }
}

// The same reading under a watch: the child is ended by its pid (unreaped, so never another process's) when its steps stop.
// True when the child was reaped into `status` and `usage`.
bool drain_watched(pid_t pid, int out_fd, int err_fd, const ProcessWatch& watch, ProcessResult& out, int& status, struct rusage& usage) {
    constexpr std::int64_t kTick = detail::StepWatch::kPollMs * 1'000'000, kAfterEnd = 2'000'000'000, kAfterKill = 10'000'000'000;
    detail::StepWatch steps(watch);
    pollfd fds[2] = {{out_fd, POLLIN, 0}, {err_fd, POLLIN, 0}};
    std::string* into[2] = {&out.stdout_text, &out.stderr_text};
    char buf[16384];
    int open = 2;
    bool reaped = false;
    bool ending = false;  // ended by the watch: a stall, or a read this run cannot go on with
    std::int64_t ended = 0, killed = 0, checked = 0;
    for (;;) {
        if (open > 0) {
            const int r = ::poll(fds, 2, detail::StepWatch::kPollMs);
            if (r < 0 && errno != EINTR) {
                // its streams cannot be read on: the child is ended as at a stall, and the run names the failure
                out.watch_error = "poll on its output failed: " + std::string(std::strerror(errno));
                fds[0].fd = fds[1].fd = -1;
                open = 0;
                if (!reaped) {
                    detail::keep_stacks(static_cast<std::uint32_t>(pid), 0, watch, out);
                    (void)::kill(pid, SIGKILL);
                    ending = true;
                    killed = monotonic_ns();
                }
                continue;
            }
            for (int i = 0; r > 0 && i < 2; ++i) {
                if (fds[i].fd < 0 || fds[i].revents == 0) continue;
                const ssize_t n = ::read(fds[i].fd, buf, sizeof buf);
                if (n > 0) { into[i]->append(buf, static_cast<std::size_t>(n)); continue; }
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                fds[i].fd = -1;
                --open;
            }
        } else {
            (void)::poll(nullptr, 0, 50);
        }
        const std::int64_t now = monotonic_ns();
        if (!reaped) {
            // the guard lets go of the pid while the ended child still holds it: a reaped pid can be another process's
            siginfo_t info{};
            if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == pid) {
                guard_note(-pid);
                if (::wait4(pid, &status, WNOHANG, &usage) == pid) { reaped = true; ended = now; }
            }
        }
        if (open == 0 && reaped) break;
        // a grandchild that keeps the streams open does not hold the run
        if (reaped && now - ended >= kAfterEnd) break;
        if (!reaped && !ending && now - checked >= kTick) {
            checked = now;
            if (steps.stalled()) {
                out.ended_done = steps.done().has_value();
                out.stalled = !out.ended_done;
                if (out.stalled) detail::keep_stacks(static_cast<std::uint32_t>(pid), 0, watch, out);
                (void)::kill(pid, SIGKILL);
                ending = true;
                killed = monotonic_ns();
            }
        }
        if (ending && !reaped && now - killed >= kAfterKill) { out.outlived_kill = true; break; }
    }
    steps.finish(out);
    if (out.ended_done) out.exit_code = *steps.done();
    return reaped;
}
}  // namespace

namespace {
// Whether this process holds a secret variable that a child started as `program` should not inherit (one `environment` does not hand on).
bool strips_secrets(std::string_view program, std::span<const std::pair<std::string, std::string>> environment) {
    if (child_takes_secrets(program)) return false;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view entry(*e);
        const std::string_view name = entry.substr(0, entry.find('='));
        if (is_secret_variable(name) && std::none_of(environment.begin(), environment.end(), [&](const auto& v) { return v.first == name; })) return true;
    }
    return false;
}

// the child's environment: this process's with the entries replaced or added and, for a child that is not the engine, its secret
// variables left out (manual 04); empty `envp` when nothing changes
void child_environment(std::string_view program, std::span<const std::pair<std::string, std::string>> environment, bool exact, std::vector<std::string>& own,
                       std::vector<char*>& envp) {
    std::vector<std::pair<std::string, std::string>> marked;
    environment = detail::mcp_marked(program, environment, marked);
    const bool strip = !exact && strips_secrets(program, environment);
    if (environment.empty() && !exact && !strip) return;
    for (char** e = exact ? nullptr : environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view entry(*e);
        const std::string_view name = entry.substr(0, entry.find('='));
        bool replaced = false;
        for (const auto& variable : environment) replaced = replaced || variable.first == name;
        if (!replaced && !(strip && is_secret_variable(name))) envp.push_back(*e);
    }
    own.reserve(environment.size());
    for (const auto& [k, v] : environment) own.push_back(k + "=" + v);
    for (std::string& s : own) envp.push_back(s.data());
    envp.push_back(nullptr);
}

#if JAGE_OS_MACOS || (defined(__GLIBC__) && !defined(__ANDROID__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29)))
#define JAGE_SPAWN_CHDIR 1
#endif

#if !defined(JAGE_SPAWN_CHDIR)
// fork and exec, the working directory changed in the child alone; -1 when the child did not start
pid_t fork_child(char** argv, char** envp, const std::string& work_dir, const int out_pipe[2], const int err_pipe[2], pid_t group) {
    int exec_err[2];
    if (!pipe_cloexec(exec_err)) return -1;
    const pid_t pid = ::fork();
    if (pid < 0) { ::close(exec_err[0]); ::close(exec_err[1]); return -1; }
    if (pid == 0) {
        ::close(exec_err[0]);
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        const int null_fd = detail::open_file("/dev/null", O_RDONLY);
        if (null_fd >= 0) { (void)::dup2(null_fd, 0); if (null_fd > 2) ::close(null_fd); }
        (void)::dup2(out_pipe[1], 1);
        (void)::dup2(err_pipe[1], 2);
        if (out_pipe[1] > 2) ::close(out_pipe[1]);
        if (err_pipe[1] > 2) ::close(err_pipe[1]);
        if ((group >= 0 && ::setpgid(0, group) != 0) || (!work_dir.empty() && ::chdir(work_dir.c_str()) != 0)) {
            const int err = errno;
            (void)!::write(exec_err[1], &err, sizeof err);
            ::_exit(127);
        }
        environ = envp;
        ::execvp(argv[0], argv);
        const int err = errno;
        (void)!::write(exec_err[1], &err, sizeof err);
        ::_exit(127);
    }
    ::close(exec_err[1]);
    int child_err = 0;
    ssize_t err_read = 0;
    while ((err_read = ::read(exec_err[0], &child_err, sizeof child_err)) < 0 && errno == EINTR) {}
    ::close(exec_err[0]);
    if (err_read > 0) {
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    return pid;
}
#endif

#if !defined(__ANDROID__)
// posix_spawn, the working directory a file action of the child's; -1 when the child did not start
pid_t spawn_child(char** argv, char** envp, [[maybe_unused]] const std::string& work_dir, const int out_pipe[2], const int err_pipe[2], pid_t group) {
    posix_spawn_file_actions_t fa;
    ::posix_spawn_file_actions_init(&fa);
    // no input: a child that reads it ends at once instead of waiting on a terminal
    ::posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    ::posix_spawn_file_actions_adddup2(&fa, out_pipe[1], 1);
    ::posix_spawn_file_actions_adddup2(&fa, err_pipe[1], 2);
#if defined(JAGE_SPAWN_CHDIR)
    if (!work_dir.empty() && ::posix_spawn_file_actions_addchdir_np(&fa, work_dir.c_str()) != 0) { ::posix_spawn_file_actions_destroy(&fa); return -1; }
#endif
    posix_spawnattr_t attributes;
    int rc = ::posix_spawnattr_init(&attributes);
    if (rc != 0) { ::posix_spawn_file_actions_destroy(&fa); return -1; }
    if (group >= 0) rc = ::posix_spawnattr_setpgroup(&attributes, group);
    if (group >= 0 && rc == 0) rc = ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    pid_t pid = 0;
    if (rc == 0) rc = ::posix_spawnp(&pid, argv[0], &fa, &attributes, argv, envp);
    ::posix_spawnattr_destroy(&attributes);
    ::posix_spawn_file_actions_destroy(&fa);
    return rc == 0 ? pid : -1;
}
#endif

#if JAGE_OS_MACOS || (defined(__linux__) && !defined(__ANDROID__))
// The watch guard keeps each pid until x and that pid arrive (manual 04, "Children end with their parent").
constexpr char kGuardScript[] =
    "l=; while read -r v; do case \"$v\" in x*) n=; for p in $l; do [ \"$p\" = \"${v#x}\" ] || n=\"$n $p\"; done; l=$n;; *) l=\"$l $v\";; esac; done; "
    "[ -z \"$l\" ] && exit 0; kill -TERM $l 2>/dev/null; i=0; "
    "while [ $i -lt 30 ]; do n=; for p in $l; do kill -0 $p 2>/dev/null && n=\"$n $p\"; done; l=$n; [ -z \"$l\" ] && exit 0; sleep 0.1; i=$((i+1)); done; "
    "kill -KILL $l 2>/dev/null";

// A tool joins its guard's group before exec. The guard survives its own first signal.
constexpr char kToolGuardScript[] = "trap '' TERM; read -r v || { kill -TERM -$$; sleep 3; kill -KILL -$$; }";

// The guard reads only its socket. A tool guard leads a group in the caller's session so the tool can join it.
int start_guard(pid_t& guard, bool tool = false) {
    guard = 0;
    int ends[2];
#if defined(SOCK_CLOEXEC)
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) return -1;
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0) return -1;
    for (const int fd : ends) {
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) { ::close(ends[0]); ::close(ends[1]); return -1; }
    }
#endif
    // an end on a standard fd would give the guard what this process prints as pids to end
    if (!above_standard(ends)) return -1;
    posix_spawn_file_actions_t fa;
    int rc = ::posix_spawn_file_actions_init(&fa);
    if (rc != 0) { ::close(ends[0]); ::close(ends[1]); errno = rc; return -1; }
    rc = ::posix_spawn_file_actions_adddup2(&fa, ends[0], 0);
    if (rc == 0) rc = ::posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    if (rc == 0) rc = ::posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_t attr;
    if (rc == 0) rc = ::posix_spawnattr_init(&attr);
    if (rc != 0) {
        ::posix_spawn_file_actions_destroy(&fa);
        ::close(ends[0]);
        ::close(ends[1]);
        errno = rc;
        return -1;
    }
    short flags = tool ? POSIX_SPAWN_SETPGROUP : POSIX_SPAWN_SETSID;
#if defined(__APPLE__)
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
    rc = ::posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#else
    // a descriptor a child inherits on purpose, a build's lock, is not the guard's
    if (DIR* open_files = detail::open_directory("/proc/self/fd")) {
        while (const dirent* e = detail::next_entry(open_files)) {
            if (const int fd = static_cast<int>(std::strtol(e->d_name, nullptr, 10)); fd > 2 && (::fcntl(fd, F_GETFD) & FD_CLOEXEC) == 0) rc = ::posix_spawn_file_actions_addclose(&fa, fd);
            if (rc != 0) break;
        }
        ::closedir(open_files);
    }
#endif
    if (tool && rc == 0) rc = ::posix_spawnattr_setpgroup(&attr, 0);
    if (rc == 0) rc = ::posix_spawnattr_setflags(&attr, flags);
    char shell[] = "/bin/sh", option[] = "-c";
    std::string script(tool ? kToolGuardScript : kGuardScript);
    char path[] = "PATH=/usr/bin:/bin";
    char* argv[] = {shell, option, script.data(), nullptr};
    char* envp[] = {path, nullptr};
    pid_t pid = 0;
    if (rc == 0) rc = ::posix_spawn(&pid, shell, &fa, &attr, argv, envp);
    ::posix_spawnattr_destroy(&attr);
    ::posix_spawn_file_actions_destroy(&fa);
    ::close(ends[0]);
    if (rc != 0) { ::close(ends[1]); errno = rc; return -1; }
    guard = pid;
#if defined(SO_NOSIGPIPE)
    const int one = 1;
    (void)::setsockopt(ends[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    return ends[1];
}

// One line to the guard without waiting for it: a full buffer is tried again for 100 ms. False when the guard did not take it.
bool guard_line(int to, const char* mark, pid_t v) {
    char line[24];
    const int n = std::snprintf(line, sizeof line, "%s%lld\n", mark, static_cast<long long>(v));
#if defined(MSG_NOSIGNAL)
    const int flags = MSG_NOSIGNAL | MSG_DONTWAIT;
#else
    const int flags = MSG_DONTWAIT;
#endif
    for (int tries = 0; n > 0 && tries < 50;) {
        if (::send(to, line, static_cast<std::size_t>(n), flags) >= 0) return true;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return false;
        const timespec nap{0, 2'000'000};
        (void)::nanosleep(&nap, nullptr);
        ++tries;
    }
    return false;
}
// End the guard before closing its socket so it never acts on a completed run.
void stop_guard(pid_t guard, int to) {
    if (to < 0 || guard <= 0) return;
    (void)::kill(guard, SIGKILL);
    int status = 0;
    while (::waitpid(guard, &status, 0) < 0 && errno == EINTR) {}
    ::close(to);
}

void guard_note(pid_t v) {
    static std::mutex mutex;
    static int to = -1;
    static pid_t owner = 0, guard = 0;
    static std::vector<pid_t> tied;
    const std::lock_guard lock(mutex);
    if (owner != ::getpid()) {
        // a fork of a process with a guard has none: it lets go of its parent's and starts its own
        if (to >= 0) ::close(to);
        owner = ::getpid();
        tied.clear();
        to = start_guard(guard);
    }
    if (v > 0) tied.push_back(v);
    if (v < 0) std::erase(tied, -v);
    if (to < 0 || v == 0 || (v < 0 ? guard_line(to, "x", -v) : guard_line(to, "", tied.back()))) return;
    // a guard that takes no line would keep a pid it was to let go: it is ended before it can act, and a new one gets the children still tied
    stop_guard(guard, to);
    to = start_guard(guard);
    for (std::size_t i = 0; to >= 0 && i < tied.size(); ++i) if (!guard_line(to, "", tied[i])) break;
}
#else
void guard_note(pid_t) {}
void stop_guard(pid_t, int) {}
#endif

bool run_child(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, ProcessResult& out, std::string_view working_directory,
               std::span<const std::pair<std::string, std::string>> environment, bool exact, const ProcessWatch* watch, bool tied = false, ProcessLimits limits = {}) {
    bool confined = false;
    detail::ChildStart start;
    if (std::string refusal; !detail::confine_child(program_class, program, working_directory, environment, confined, start, refusal)) { out.stderr_text = std::move(refusal); return false; }
    if (confined) {
        const detail::ConfinementApplied applied;
        return run_child(program_class, start.program, args, out, start.work_dir, start.environment, exact, watch, tied, limits);
    }
    detail::note_started(program);
    // a tied jage looks for its starter itself and has time to save (end_with_starter), any other tied program is the guard's, with its group
    const bool tool = tied && program_class != ProgramClass::Engine;
    if (watch != nullptr) guard_note(0);
    int out_pipe[2], err_pipe[2];
    if (!pipe_cloexec(out_pipe)) return false;
    if (!pipe_cloexec(err_pipe)) { ::close(out_pipe[0]); ::close(out_pipe[1]); return false; }
    std::vector<std::string> store;
    store.emplace_back(program);
    for (const auto a : args) store.emplace_back(a);
    std::vector<char*> argv;
    for (auto& s : store) argv.push_back(s.data());
    argv.push_back(nullptr);
    std::vector<std::string> own;
    std::vector<char*> envp;
    child_environment(program, environment, exact, own, envp);
    char** const child_env = envp.empty() ? environ : envp.data();
    const std::string work_dir(working_directory);
    const std::int64_t started_ns = monotonic_ns();
    // Inherit (-1), lead (0), or join the guard before exec closes the child's copy of the socket.
    pid_t group = tied ? 0 : -1;
#if JAGE_OS_MACOS || (defined(__linux__) && !defined(__ANDROID__))
    const int guard_socket = tool ? start_guard(group, true) : -1;
    if (tool && guard_socket < 0 && errno != ENOENT) {
        for (const int fd : {out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1]}) ::close(fd);
        return false;
    }
#else
    const int guard_socket = -1;
#endif
#if defined(__ANDROID__)
    const pid_t pid = fork_child(argv.data(), child_env, work_dir, out_pipe, err_pipe, group);
#elif defined(JAGE_SPAWN_CHDIR)
    const pid_t pid = spawn_child(argv.data(), child_env, work_dir, out_pipe, err_pipe, group);
#else
    const pid_t pid = work_dir.empty() ? spawn_child(argv.data(), child_env, work_dir, out_pipe, err_pipe, group) : fork_child(argv.data(), child_env, work_dir, out_pipe, err_pipe, group);
#endif
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    if (pid < 0) { stop_guard(group, guard_socket); ::close(out_pipe[0]); ::close(err_pipe[0]); return false; }
    if (tool && detail::tied_tool_started) detail::tied_tool_started(static_cast<std::uint32_t>(pid));
    if (watch != nullptr) guard_note(pid);
    int status = 0;
    struct rusage usage {};
    bool reaped = false;
    out.pid = static_cast<std::uint32_t>(pid);
    if (watch != nullptr) reaped = drain_watched(pid, out_pipe[0], err_pipe[0], *watch, out, status, usage);
    else if (const std::int64_t until = detail::end_at(limits); !drain_both(out_pipe[0], err_pipe[0], out.stdout_text, out.stderr_text, until, limits.tail_bytes) || (until != 0 && !ends_before(pid, until))) {
        if (until == detail::child_deadline().at_ns) detail::keep_stacks(static_cast<std::uint32_t>(pid), 0, {{}, 0, detail::child_deadline().stacks_file}, out);
        (void)::kill(tied && !tool ? -pid : pid, SIGKILL);
        out.timed_out = true;
        (void)drain_both(out_pipe[0], err_pipe[0], out.stdout_text, out.stderr_text, monotonic_ns() + 2'000'000'000, limits.tail_bytes);  // what the pipes still hold
    }
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    if (out.outlived_kill) return true;
    if ((watch != nullptr || tool) && !reaped) {
        // a child that closed its streams and runs on stays tied until it has ended, and is let go before the reap
        siginfo_t info{};
        while (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT) < 0 && errno == EINTR) {}
        if (tool) stop_guard(group, guard_socket);
        else guard_note(-pid);
    }
    while (!reaped && ::wait4(pid, &status, 0, &usage) < 0) { if (errno != EINTR) return false; }
    if (watch == nullptr) out.ran_ms = (monotonic_ns() - started_ns) / 1'000'000;
    if (!out.ended_done) {
        out.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        out.signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    }
#if defined(__APPLE__)
    out.peak_resident_bytes = static_cast<std::uint64_t>(usage.ru_maxrss);  // bytes on macOS
#else
    out.peak_resident_bytes = static_cast<std::uint64_t>(usage.ru_maxrss) * 1024;  // kilobytes elsewhere
#endif
    return true;
}
}  // namespace

bool run_process(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, ProcessResult& out, std::string_view working_directory,
                 std::span<const std::pair<std::string, std::string>> environment, bool exact) {
    if (!detail::program_stated(program_class, program)) return false;
    out = ProcessResult{};
    std::vector<std::pair<std::string, std::string>> env;
    if (const detail::ChildDeadline& deadline = detail::child_deadline(); deadline.at_ns != 0 && !exact) {
        // where the child's threads answer the request for their stacks (Linux)
        env.assign(environment.begin(), environment.end());
        env.emplace_back("JAGE_STACKS_FILE", deadline.stacks_file.empty() ? std::string() : deadline.stacks_file + ".raw");
        environment = env;
    }
    const bool ran = run_child(program_class, program, args, out, working_directory, environment, exact, nullptr);
    detail::tell_child_deadline(program, args, out);
    return ran;
}

bool run_watched(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, const ProcessWatch& watch, ProcessResult& out,
                 std::string_view working_directory, std::span<const std::pair<std::string, std::string>> environment, bool exact) {
    if (!detail::program_stated(program_class, program)) return false;
    out = ProcessResult{};
    if (!write_text(watch.progress_file, "")) return false;
    std::vector<std::pair<std::string, std::string>> env(environment.begin(), environment.end());
    env.emplace_back("JAGE_PROGRESS_FILE", watch.progress_file);
    // where the child's threads answer the request for their stacks (Linux)
    env.emplace_back("JAGE_STACKS_FILE", watch.stacks_file.empty() ? std::string() : watch.stacks_file + ".raw");
    return run_child(program_class, program, args, out, working_directory, env, exact, &watch);
}

bool run_tied(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, ProcessResult& out, std::string_view working_directory,
              std::span<const std::pair<std::string, std::string>> environment, bool exact, ProcessLimits limits) {
    if (!detail::program_stated(program_class, program)) return false;
    out = ProcessResult{};
    std::vector<std::pair<std::string, std::string>> env(environment.begin(), environment.end());
    if (program_class == ProgramClass::Engine) env.emplace_back(kTiedTo, std::to_string(::getpid()));
    const bool ran = run_child(program_class, program, args, out, working_directory, env, exact, nullptr, true, limits);
    if (detail::end_at(limits) == detail::child_deadline().at_ns) detail::tell_child_deadline(program, args, out);
    return ran;
}

namespace {
std::uint32_t g_starter = 0;

// a server that ended by itself on its SIGTERM leaves nothing of its group behind
void end_group_at_exit() {
    if (::getpgrp() == ::getpid() && !process_alive(g_starter)) (void)::kill(0, SIGKILL);
}
}  // namespace

void end_with_starter() noexcept {
    std::string text;
    if (!get_env(kTiedTo, text) || std::from_chars(text.data(), text.data() + text.size(), g_starter).ec != std::errc() || g_starter == 0) return;
    (void)std::atexit(&end_group_at_exit);
    const auto watch = [](void*) {
        while (process_alive(g_starter)) sleep_ns(200'000'000);
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
        // a server that handles SIGTERM saves its state and removes its keys first
        struct sigaction term {};
        if (::sigaction(SIGTERM, nullptr, &term) == 0 && term.sa_handler != SIG_DFL && term.sa_handler != SIG_IGN) {
            (void)::kill(::getpid(), SIGTERM);
            sleep_ns(10'000'000'000);
        }
#endif
        if (::getpgrp() == ::getpid()) (void)::kill(0, SIGKILL);
        (void)::kill(::getpid(), SIGKILL);
    };
    ThreadHandle thread;
    if (start_thread_with_stack(ThreadKind::Service, std::size_t{64} << 10, watch, nullptr, thread)) detach_thread(thread);
    else core::emit(core::Severity::Error, "platform", "this program goes on when the one it is tied to ends: the thread that watches it did not start");
}

bool open_in_default_app(std::string_view path_or_url) {
    if (detail::refused_default_app(path_or_url)) return false;
#if JAGE_OS_IOS
    (void)path_or_url;
    return false;
#else
#if JAGE_OS_MACOS
    const std::string_view tool = "open";
#else
    const std::string_view tool = "xdg-open";
#endif
    ProcessResult r;
    const std::string_view a[] = {path_or_url};
    return run_process(ProgramClass::UserSetting, tool, a, r) && r.exit_code == 0;
#endif
}

bool run_in_place(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, int& exit_code) {
    exit_code = -1;
    if (!detail::program_stated(program_class, program)) return false;
    bool confined = false;
    detail::ChildStart start;
    if (std::string refusal; !detail::confine_child(program_class, program, {}, {}, confined, start, refusal)) return false;
    detail::note_started(program);
    std::vector<std::string> own;
    std::vector<char*> envp;
    child_environment(program, start.environment, false, own, envp);
    std::vector<std::string> storage{confined ? start.program : std::string(program)};
    for (const std::string_view a : args) storage.emplace_back(a);
    std::vector<char*> argv;
    for (std::string& s : storage) argv.push_back(s.data());
    argv.push_back(nullptr);
    std::fflush(nullptr);
    if (!start.work_dir.empty() && ::chdir(start.work_dir.c_str()) != 0) return false;
    ::execve(argv[0], argv.data(), envp.empty() ? environ : envp.data());
    return false;
}

DetachedProgram::~DetachedProgram() = default;

bool DetachedProgram::ended(int& exit_code) noexcept {
    if (pid_ == 0) return false;
    if (!ended_) {
        int status = 0;
        const pid_t r = ::waitpid(static_cast<pid_t>(pid_), &status, WNOHANG);
        if (r == 0 || (r < 0 && errno == EINTR)) return false;
        ended_ = true;
        exit_code_ = r < 0 ? 0 : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
    }
    exit_code = exit_code_;
    return true;
}

std::uint32_t launch_detached(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, const DetachedStart& how) {
    if (!detail::program_stated(program_class, program)) return 0;
    bool confined = false;
    detail::ChildStart start;
    if (detail::refused_detached(program_class, program)) return 0;
    if (std::string refusal; !detail::confine_child(program_class, program, how.working_directory, {}, confined, start, refusal)) return 0;
    detail::note_started(program);
    std::vector<std::string> own;
    std::vector<char*> envp;
    child_environment(program, start.environment, false, own, envp);
    if (std::string tied; get_env(kTiedTo, tied)) {
        // it outlives this process and whatever this one is tied to
        for (char** e = envp.empty() ? environ : nullptr; e != nullptr && *e != nullptr; ++e) envp.push_back(*e);
        if (envp.empty() || envp.back() != nullptr) envp.push_back(nullptr);
        std::erase_if(envp, [](const char* e) { return e != nullptr && std::string_view(e).starts_with(std::string(kTiedTo) + "="); });
    }
    const std::string work_dir = confined ? start.work_dir : std::string(how.working_directory);
    std::vector<std::string> storage{confined ? start.program : std::string(program)};
    for (const std::string_view a : args) storage.emplace_back(a);
    std::vector<char*> argv;
    for (std::string& s : storage) argv.push_back(s.data());
    argv.push_back(nullptr);
    // in the child: the tool takes its place, or its errno goes to `failure`
    const auto become_tool = [&](int failure) {
        const int null = detail::open_file("/dev/null", O_RDWR);
        if (null >= 0) { (void)::dup2(null, 0); (void)::dup2(null, 1); (void)::dup2(null, 2); }
        if (!envp.empty()) environ = envp.data();
        if (work_dir.empty() || ::chdir(work_dir.c_str()) == 0) ::execvp(argv[0], argv.data());
        const int failed = errno;
        (void)!::write(failure, &failed, sizeof failed);
        ::_exit(127);
    };
    if (how.watch != nullptr) {
        // only a parent hears an exit code: the tool stays this process's child, in a session of its own
        int failure[2];
        if (!pipe_cloexec(failure)) return 0;
        const pid_t tool = ::fork();
        if (tool == 0) {
            (void)::setsid();
            become_tool(failure[1]);
        }
        ::close(failure[1]);
        int failed = 0;
        ssize_t got = 0;
        do got = tool > 0 ? ::read(failure[0], &failed, sizeof failed) : -1; while (got < 0 && tool > 0 && errno == EINTR);
        ::close(failure[0]);
        if (tool <= 0) return 0;
        if (got != 0) {
            while (::waitpid(tool, nullptr, 0) < 0 && errno == EINTR) {}
            return 0;
        }
        DetachedProgram started;
        started.pid_ = static_cast<std::uint32_t>(tool);
        *how.watch = std::move(started);
        return static_cast<std::uint32_t>(tool);
    }
    int report[2];
    if (::pipe(report) != 0) return 0;
    const pid_t child = ::fork();
    if (child < 0) { ::close(report[0]); ::close(report[1]); return 0; }
    if (child == 0) {
        // the middle process starts the tool in a session of its own and exits, so nothing waits for the tool
        ::close(report[0]);
        (void)::setsid();
        // the exec pipe closes on a successful exec and carries errno when it fails, so a tool that ends at once still counts as started
        int exec_pipe[2];
        if (::pipe(exec_pipe) != 0 || ::fcntl(exec_pipe[1], F_SETFD, FD_CLOEXEC) != 0) ::_exit(0);
        const pid_t tool = ::fork();
        if (tool == 0) {
            ::close(report[1]);
            ::close(exec_pipe[0]);
            become_tool(exec_pipe[1]);
        }
        ::close(exec_pipe[1]);
        int failed = 0;
        ssize_t got = 0;
        do got = tool > 0 ? ::read(exec_pipe[0], &failed, sizeof failed) : 0; while (got < 0 && errno == EINTR);
        ::close(exec_pipe[0]);
        const std::int32_t id = tool > 0 && got == 0 ? static_cast<std::int32_t>(tool) : 0;
        (void)!::write(report[1], &id, sizeof id);
        ::_exit(0);
    }
    ::close(report[1]);
    std::int32_t id = 0;
    if (::read(report[0], &id, sizeof id) != static_cast<ssize_t>(sizeof id)) id = 0;
    ::close(report[0]);
    int status = 0;
    (void)::waitpid(child, &status, 0);
    return id > 0 ? static_cast<std::uint32_t>(id) : 0;
}

#if defined(__EMSCRIPTEN__)
// every Emscripten module is process 42: an id drawn once keeps the names of modules that run at once apart
std::uint32_t current_process_id() noexcept {
    static const std::uint32_t id = [] {
        std::uint32_t v = 0;
        while (v == 0 || v == 42) {
            if (::getentropy(&v, sizeof v) != 0) return static_cast<std::uint32_t>(::getpid());
            v &= 0x7fffffffu;
        }
        return v;
    }();
    return id;
}
#else
std::uint32_t current_process_id() noexcept { return static_cast<std::uint32_t>(::getpid()); }
#endif

#if defined(__APPLE__) && TARGET_OS_OSX
namespace detail { void leave_dock() noexcept; }
#endif

void replace_process(std::string_view program, std::span<const std::string_view> args) {
    std::vector<std::string> storage{std::string(program)};
    for (const std::string_view a : args) storage.emplace_back(a);
    std::vector<char*> argv;
    for (std::string& s : storage) argv.push_back(s.data());
    argv.push_back(nullptr);
    if (::access(argv[0], X_OK) != 0) return;
#if defined(__APPLE__) && TARGET_OS_OSX
    detail::leave_dock();
#endif
    // a lock or a socket some library opened without the flag would stay held
    const long most = std::min<long>(::sysconf(_SC_OPEN_MAX), 65536);
    for (int fd = 3; fd < most; ++fd) if (const int flags = ::fcntl(fd, F_GETFD); flags >= 0) (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    ::execv(argv[0], argv.data());
}

bool started_by_system() {
    std::string bundle;
    return ::getppid() == 1 && get_env("__CFBundleIdentifier", bundle);
}

void ask_process_to_end(std::uint32_t pid) noexcept { if (pid != 0 && pid <= 0x7fffffffu) (void)::kill(static_cast<pid_t>(pid), SIGTERM); }

bool secure_random(std::span<std::uint8_t> out) noexcept {
#if defined(__APPLE__) || defined(__ANDROID__)
    // cannot fail; getentropy is not declared for every Apple and Android target
    ::arc4random_buf(out.data(), out.size());
    return true;
#else
    for (std::size_t done = 0; done < out.size();) {
        const std::size_t n = std::min<std::size_t>(out.size() - done, 256);  // getentropy's limit per call
        if (::getentropy(out.data() + done, n) != 0) return false;
        done += n;
    }
    return true;
#endif
}

bool process_alive(std::uint32_t pid) noexcept {
    if (pid == 0 || pid > 0x7fffffffu) return false;  // no pid_t is larger; kill() reads a negative one as a process group
    // signal 0 checks existence and permission only; EPERM is a live process of another user
    if (::kill(static_cast<pid_t>(pid), 0) != 0 && errno != EPERM) return false;
    // a zombie has ended and waits only to be reaped
#if defined(__APPLE__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
    struct kinfo_proc info {};
    std::size_t size = sizeof info;
    if (::sysctl(mib, 4, &info, &size, nullptr, 0) == 0 && size == sizeof info) return info.kp_proc.p_stat != SZOMB;
#elif defined(__linux__)
    char path[32];
    std::snprintf(path, sizeof path, "/proc/%u/stat", pid);
    const int fd = detail::open_file(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char text[512];
        const ssize_t n = ::read(fd, text, sizeof text - 1);
        ::close(fd);
        if (n > 0) {
            // the state follows the last ')', since the command name may hold one
            const std::string_view line(text, static_cast<std::size_t>(n));
            const std::size_t close = line.rfind(')');
            if (close != std::string_view::npos && close + 2 < line.size()) return line[close + 2] != 'Z';
        }
    }
#endif
    return true;
}

std::vector<std::uint32_t> processes_for_executable(std::string_view program) {
    std::vector<std::uint32_t> out;
    if (program.empty()) return out;
#if JAGE_OS_MACOS
    auto canonical = [](const char* raw) -> std::string {
        char buf[PATH_MAX] = {};
        if (::realpath(raw, buf) != nullptr) return std::string(buf);
        return std::string(raw);
    };
    const std::string target = canonical(std::string(program).c_str());
    const int n = ::proc_listallpids(nullptr, 0);
    if (n <= 0) return out;
    std::vector<pid_t> pids(static_cast<std::size_t>(n) + 64, 0);
    const int count = ::proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    if (count <= 0) return out;
    const pid_t self = ::getpid();
    const std::size_t limit = std::min<std::size_t>(static_cast<std::size_t>(count), pids.size());
    for (std::size_t i = 0; i < limit; ++i) {
        const pid_t pid = pids[i];
        if (pid <= 0 || pid == self) continue;
        char path_buf[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (::proc_pidpath(pid, path_buf, sizeof path_buf) <= 0) continue;
        if (canonical(path_buf) == target && process_alive(static_cast<std::uint32_t>(pid)))
            out.push_back(static_cast<std::uint32_t>(pid));
    }
#elif defined(__linux__) && !defined(__ANDROID__)
    auto canonical = [](const char* raw) -> std::string {
        char buf[PATH_MAX] = {};
        if (::realpath(raw, buf) != nullptr) return std::string(buf);
        return std::string(raw);
    };
    const std::string target = canonical(std::string(program).c_str());
    DIR* dir = detail::open_directory("/proc");
    if (dir == nullptr) return out;
    const std::uint32_t self = current_process_id();
    while (const dirent* ent = detail::next_entry(dir)) {
        const char* name = ent->d_name;
        if (name[0] < '0' || name[0] > '9') continue;
        char* end = nullptr;
        const unsigned long val = std::strtoul(name, &end, 10);
        if (end == name || *end != '\0' || val == 0 || val > 0x7fffffffUL) continue;
        const auto pid = static_cast<std::uint32_t>(val);
        if (pid == self) continue;
        char link_path[64];
        std::snprintf(link_path, sizeof link_path, "/proc/%u/exe", pid);
        char exe_buf[PATH_MAX] = {};
        const ssize_t len = ::readlink(link_path, exe_buf, sizeof exe_buf - 1);
        if (len <= 0) continue;
        std::string exe(exe_buf, static_cast<std::size_t>(len));
        const std::string_view deleted_suffix = " (deleted)";
        if (exe.ends_with(deleted_suffix)) exe.resize(exe.size() - deleted_suffix.size());
        if ((exe == target || canonical(exe.c_str()) == target) && process_alive(pid)) out.push_back(pid);
    }
    ::closedir(dir);
#else
    (void)program;
#endif
    return out;
}

std::string host_name() {
    char name[256] = {};
    if (::gethostname(name, sizeof name - 1) != 0 || name[0] == '\0') return "unknown";
    // the host's own label, as on Windows: a local network's domain after the first dot is not the machine's name
    const std::string label = std::string(name).substr(0, std::string_view(name).find('.'));
    return label.empty() ? std::string("unknown") : label;
}

std::uint64_t resident_bytes() noexcept {
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (::task_info(::mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0;
    return static_cast<std::uint64_t>(info.phys_footprint);
#elif defined(__EMSCRIPTEN__)
    return static_cast<std::uint64_t>(::emscripten_get_heap_size());  // the module's linear memory, all of it committed
#else
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    if (f == nullptr) return 0;
    unsigned long long size = 0, resident = 0;
    const int read = std::fscanf(f, "%llu %llu", &size, &resident);
    std::fclose(f);
    if (read != 2) return 0;
    return static_cast<std::uint64_t>(resident) * static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
#endif
}

namespace {
std::atomic<std::uint64_t> g_heap_kept{0};
[[maybe_unused]] void note_kept(std::uint64_t held, std::uint64_t in_use) noexcept { g_heap_kept.store(held > in_use ? held - in_use : 0, std::memory_order_relaxed); }
}  // namespace
std::uint64_t heap_kept_bytes() noexcept { return g_heap_kept.load(std::memory_order_relaxed); }

std::uint64_t heap_in_use_bytes() noexcept {
#if defined(JAGE_SANITIZER_HEAP)
    return static_cast<std::uint64_t>(__sanitizer_get_current_allocated_bytes());
#elif defined(__APPLE__)
    malloc_statistics_t stats{};
    ::malloc_zone_statistics(nullptr, &stats);  // every zone of the process
    note_kept(stats.size_allocated, stats.size_in_use);
#if JAGE_OS_MACOS
    return static_cast<std::uint64_t>(stats.size_in_use) + large_blocks().live_bytes;
#else
    return static_cast<std::uint64_t>(stats.size_in_use);
#endif
#elif defined(__ANDROID__)
    const struct mallinfo m = ::mallinfo();  // bionic size_t; uordblks counts normal and mmapped allocations together
    note_kept(m.fordblks, 0);
    return static_cast<std::uint64_t>(m.uordblks);
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    const struct mallinfo2 m = ::mallinfo2();
    note_kept(m.fordblks, 0);
    return static_cast<std::uint64_t>(m.uordblks) + static_cast<std::uint64_t>(m.hblkhd);
#elif defined(__GLIBC__)
    const struct mallinfo m = ::mallinfo();
    note_kept(static_cast<unsigned int>(m.fordblks), 0);
    return static_cast<std::uint64_t>(static_cast<unsigned int>(m.uordblks)) + static_cast<std::uint64_t>(static_cast<unsigned int>(m.hblkhd));
#elif defined(__EMSCRIPTEN__)
    const struct mallinfo m = ::mallinfo();  // dlmalloc
    note_kept(static_cast<unsigned int>(m.fordblks), 0);
    return static_cast<std::uint64_t>(static_cast<unsigned int>(m.uordblks));
#else
    return 0;
#endif
}

namespace {
#if defined(JAGE_SANITIZER_HEAP)
constexpr std::string_view kHeapSource = "sanitizer allocator";
#elif defined(__APPLE__)
constexpr std::string_view kHeapSource = "malloc_zone_statistics";
#elif defined(__ANDROID__)
constexpr std::string_view kHeapSource = "mallinfo";
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
constexpr std::string_view kHeapSource = "mallinfo2";
#elif defined(__GLIBC__) || defined(__EMSCRIPTEN__)
constexpr std::string_view kHeapSource = "mallinfo";
#else
constexpr std::string_view kHeapSource = "unknown";
#endif
JAGE_MEMORY_POOL("heap-kept", "platform", "what the system's allocator keeps reserved beyond the blocks in use, not all of it resident", core::MemoryKind::Kept, &heap_kept_bytes);
// the platform is the memory report's source of the heap in use and the footprint (manual 02, "Memory pools")
[[maybe_unused]] const bool g_memory_sources = [] {
    core::set_heap_source(kHeapSource == "unknown" ? nullptr : &heap_in_use_bytes, kHeapSource);
    core::set_footprint_source(&resident_bytes);
    return true;
}();
}  // namespace

std::uint64_t peak_resident_bytes() noexcept {
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (::task_info(::mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0;
    return static_cast<std::uint64_t>(info.ledger_phys_footprint_peak);
#elif defined(__EMSCRIPTEN__)
    return static_cast<std::uint64_t>(::emscripten_get_heap_size());  // linear memory only grows
#else
    std::FILE* f = std::fopen("/proc/self/status", "r");
    if (f == nullptr) return 0;
    char line[256];
    unsigned long long kib = 0;
    while (std::fgets(line, sizeof line, f) != nullptr)
        if (std::sscanf(line, "VmHWM: %llu kB", &kib) == 1) break;
    std::fclose(f);
    return static_cast<std::uint64_t>(kib) * 1024u;
#endif
}

}  // namespace jage::platform

// ---- Process: piped child -----------------------------------------------------------------
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <fcntl.h>

namespace jage::platform {

namespace {
// what a whole tree's child left in its group ends when the child is reaped: the group's id is not reused while a member lives
void end_group(bool whole_tree, std::uint32_t pid) noexcept {
    if (whole_tree && pid != 0) (void)::kill(-static_cast<pid_t>(pid), SIGKILL);
}

// the line a child whose exec failed writes to its captured stderr, built before the fork
std::string exec_failure_line(std::string_view program) { return std::string(program) + ": cannot run it (errno "; }

void write_exec_failure(const std::string& line, int error) noexcept {
    char digits[16];
    int n = 0;
    unsigned value = static_cast<unsigned>(error);
    do { digits[n++] = static_cast<char>('0' + value % 10); value /= 10; } while (value != 0 && n < 15);
    char tail[20];
    int t = 0;
    while (n > 0) tail[t++] = digits[--n];
    tail[t++] = ')';
    tail[t++] = '\n';
    (void)!::write(2, line.data(), line.size());
    (void)!::write(2, tail, static_cast<std::size_t>(t));
}
}  // namespace

Process::~Process() {
    if (pid_ != 0 && !exited_) { kill(); (void)wait(1000); }
    for (const std::intptr_t fd : {in_, out_, err_}) if (fd >= 0) ::close(static_cast<int>(fd));
}

bool Process::start(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, std::string_view working_directory, bool capture_stderr,
                    std::span<const std::pair<std::string, std::string>> environment, ProcessTree tree, bool exact) {
    if (!detail::program_stated(program_class, program)) return false;
    bool confined = false;
    detail::ChildStart confined_start;
    if (std::string refusal; !detail::confine_child(program_class, program, working_directory, environment, confined, confined_start, refusal)) return false;
    if (confined) {
        const detail::ConfinementApplied applied;
        return start(program_class, confined_start.program, args, confined_start.work_dir, capture_stderr, confined_start.environment, tree, exact);
    }
    detail::note_started(program);
    int to_child[2], from_child[2], err_child[2] = {-1, -1};
    const auto close_all = [&] { for (const int fd : {to_child[0], to_child[1], from_child[0], from_child[1], err_child[0], err_child[1]}) if (fd >= 0) ::close(fd); };
    if (!pipe_cloexec(to_child)) return false;
    if (!pipe_cloexec(from_child)) { ::close(to_child[0]); ::close(to_child[1]); return false; }
    if (capture_stderr && !pipe_cloexec(err_child)) { err_child[0] = err_child[1] = -1; close_all(); return false; }
    std::vector<std::string> argv_storage;
    argv_storage.emplace_back(program);
    for (const std::string_view a : args) argv_storage.emplace_back(a);
    std::vector<char*> argv;
    for (std::string& s : argv_storage) argv.push_back(s.data());
    argv.push_back(nullptr);
    std::vector<std::string> own;
    std::vector<char*> envp;
    child_environment(program, environment, exact, own, envp);
    const std::string cwd(working_directory);
    const std::string failure = capture_stderr ? exec_failure_line(program) : std::string();
    const bool whole = tree == ProcessTree::Whole;
    const pid_t pid = ::fork();
    if (pid < 0) { close_all(); return false; }
    if (pid == 0) {
        if (whole) (void)::setpgid(0, 0);
        // dup2 clears close-on-exec on the copy only; the pipes' own ends close at the exec
        ::dup2(to_child[0], 0);
        ::dup2(from_child[1], 1);
        if (err_child[1] >= 0) ::dup2(err_child[1], 2);
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) ::_exit(126);
        if (!envp.empty()) environ = envp.data();
        ::execvp(argv[0], argv.data());
        if (!failure.empty()) write_exec_failure(failure, errno);
        ::_exit(127);
    }
    // set on both sides, so a kill right after the start already reaches the group
    if (whole) (void)::setpgid(pid, pid);
    whole_tree_ = whole;
    ::close(to_child[0]);
    ::close(from_child[1]);
    if (err_child[1] >= 0) ::close(err_child[1]);
    in_ = to_child[1];
#if defined(F_SETNOSIGPIPE)
    (void)::fcntl(static_cast<int>(in_), F_SETNOSIGPIPE, 1);  // XNU sends the signal to the process, not to the writing thread
#endif
    out_ = from_child[0];
    err_ = err_child[0];
    ::fcntl(static_cast<int>(out_), F_SETFL, ::fcntl(static_cast<int>(out_), F_GETFL) | O_NONBLOCK);
    if (err_ >= 0) ::fcntl(static_cast<int>(err_), F_SETFL, ::fcntl(static_cast<int>(err_), F_GETFL) | O_NONBLOCK);
    pid_ = static_cast<std::uint32_t>(pid);
    exited_ = false;
    return true;
}

bool Process::running() const noexcept {
    if (pid_ == 0 || exited_) return false;
    int status = 0;
    const pid_t r = ::waitpid(static_cast<pid_t>(pid_), &status, WNOHANG);
    if (r == 0) return true;
    // reaped here: keep the status, wait() can no longer collect it
    exited_ = true;
    if (r == static_cast<pid_t>(pid_)) {
        exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        signal_ = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
        end_group(whole_tree_, pid_);
    }
    return false;
}

#if !defined(F_SETNOSIGPIPE) && !defined(__EMSCRIPTEN__)
namespace {
// Holds back the SIGPIPE a write of this thread raises and takes it away again: the process keeps its own handling of the signal.
class PipeSignalHeld {
public:
    PipeSignalHeld() noexcept {
        sigemptyset(&pipe_);
        sigaddset(&pipe_, SIGPIPE);
        earlier_ = waits();
        held_ = ::pthread_sigmask(SIG_BLOCK, &pipe_, &before_) == 0;
    }
    ~PipeSignalHeld() {
        if (!held_) return;
        int taken = 0;
        if (!earlier_ && waits()) (void)::sigwait(&pipe_, &taken);
        (void)::pthread_sigmask(SIG_SETMASK, &before_, nullptr);
    }
    PipeSignalHeld(const PipeSignalHeld&) = delete;
    PipeSignalHeld& operator=(const PipeSignalHeld&) = delete;

private:
    static bool waits() noexcept {
        sigset_t pending;
        return ::sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1;
    }
    sigset_t pipe_{}, before_{};
    bool earlier_ = false, held_ = false;
};
}  // namespace
#endif

bool Process::write(std::string_view bytes) {
    if (in_ < 0) return false;
#if !defined(F_SETNOSIGPIPE) && !defined(__EMSCRIPTEN__)
    const PipeSignalHeld held;
#endif
    std::size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t n = ::write(static_cast<int>(in_), bytes.data() + done, bytes.size() - done);
        if (n < 0) { if (errno == EINTR) continue; return false; }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

namespace {
// whatever one non-blocking pipe has within `timeout_ms`, appended; false at its end or on an error, which `error` then holds
bool read_pipe(std::intptr_t fd, std::string& out, int timeout_ms, int& error) {
    if (fd < 0) { error = -1; return false; }
    pollfd pfd{static_cast<int>(fd), POLLIN, 0};
    const int r = ::poll(&pfd, 1, timeout_ms);
    if (r <= 0) return true;
    char buf[4096];
    // at most 64 KiB a call, so a writer that never stops leaves the caller its size and time limits
    for (std::size_t got = 0; got < 65536;) {
        const ssize_t n = ::read(static_cast<int>(fd), buf, sizeof buf);
        if (n > 0) { out.append(buf, static_cast<std::size_t>(n)); got += static_cast<std::size_t>(n); if (n < static_cast<ssize_t>(sizeof buf)) break; continue; }
        if (n == 0) { error = 0; return false; }
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        if (errno == EINTR) continue;
        error = errno;
        return false;
    }
    return true;
}
}  // namespace

bool Process::read(std::string& out, int timeout_ms) { return read_pipe(out_, out, timeout_ms, read_error_); }

bool Process::read_stderr(std::string& out, int timeout_ms) {
    int error = 0;
    return read_pipe(err_, out, timeout_ms, error);
}

bool Process::read_until(std::string& out, std::string_view terminator, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (out.find(terminator) == std::string::npos) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        const int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        if (!read(out, std::min(remaining, 50))) return out.find(terminator) != std::string::npos;
    }
    return true;
}

void Process::close_stdin() noexcept { if (in_ >= 0) { ::close(static_cast<int>(in_)); in_ = -1; } }
void Process::close_stdout() noexcept { if (out_ >= 0) { ::close(static_cast<int>(out_)); out_ = -1; } }

int Process::wait(int timeout_ms) {
    if (pid_ == 0) return -1;
    if (exited_) return exit_code_;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
    while (true) {
        int status = 0;
        const pid_t r = ::waitpid(static_cast<pid_t>(pid_), &status, timeout_ms < 0 ? 0 : WNOHANG);
        if (r == static_cast<pid_t>(pid_)) {
            exited_ = true;
            exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            signal_ = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
            end_group(whole_tree_, pid_);
            return exit_code_;
        }
        if (r < 0) { exited_ = true; return exit_code_; }
        if (timeout_ms >= 0 && std::chrono::steady_clock::now() >= deadline) return -1;
        ::usleep(5000);
    }
}

void Process::kill() noexcept { if (pid_ != 0 && !exited_) ::kill(whole_tree_ ? -static_cast<pid_t>(pid_) : static_cast<pid_t>(pid_), SIGKILL); }

bool input_is_terminal() noexcept {
    return !batch_mode() && ::isatty(STDIN_FILENO) == 1;
}

bool output_is_terminal() noexcept { return !batch_mode() && ::isatty(STDOUT_FILENO) == 1; }

std::int64_t read_standard_input(std::span<char> into) noexcept {
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, into.data(), into.size());
        if (n >= 0) return static_cast<std::int64_t>(n);
        if (errno != EINTR) return -1;
    }
}

}  // namespace jage::platform
