#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/memory.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/time.hpp"
#include "../common/process_stacks.hpp"
#include "../common/progress_steps.hpp"
#include "../common/start_kinds.hpp"
#include "command_line_win32.hpp"
#include "inherited_handles.hpp"

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define JAGE_SANITIZER_HEAP 1
#endif
#endif
#if !defined(JAGE_SANITIZER_HEAP) && defined(__SANITIZE_ADDRESS__)
#define JAGE_SANITIZER_HEAP 1
#endif
#if defined(JAGE_SANITIZER_HEAP)
#include <sanitizer/allocator_interface.h>
#endif

namespace jage::platform {

std::vector<std::string> detail::system_process_arguments() {
    std::vector<std::string> out;
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv == nullptr) return out;
    for (int i = 0; i < argc; ++i) {
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? static_cast<std::size_t>(n - 1) : 0, '\0');
        if (n > 1) ::WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, s.data(), n, nullptr, nullptr);
        out.push_back(std::move(s));
    }
    ::LocalFree(argv);
    return out;
}
namespace {

std::wstring wide(std::string_view s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// The command line of a start: the program, then its arguments.
std::wstring child_line(std::string_view program, std::span<const std::string_view> args) {
    std::string line = detail::quoted_program(program);
    for (const std::string_view a : args) line += " " + detail::quoted_argument(a);
    return wide(line);
}

// The CRT's text mode writes "\n" as "\r\n"; both streams switch to binary before main (manual 04).
[[maybe_unused]] const bool g_binary_stdio = [] {
    (void)::_setmode(::_fileno(stdout), _O_BINARY);
    (void)::_setmode(::_fileno(stderr), _O_BINARY);
    return true;
}();

void drain(HANDLE h, std::string& out, std::size_t tail = 0) {
    char buf[16384];
    DWORD n = 0;
    while (::ReadFile(h, buf, sizeof buf, &n, nullptr) && n > 0) detail::capture(out, {buf, n}, tail);
}

// one stream read on a thread of its own, so a child that fills one pipe while the other is open never waits on this process
struct Drain {
    HANDLE pipe;
    std::string* out;
    std::size_t tail = 0;
};
DWORD WINAPI drain_thread(LPVOID p) {
    const Drain* d = static_cast<const Drain*>(p);
    drain(d->pipe, *d->out, d->tail);
    return 0;
}

// An inherited variable's name as is_secret_variable reads it; a name beyond ASCII is never one of them.
std::string variable_name(std::wstring_view entry) {
    std::string name;
    for (const wchar_t c : entry.substr(0, entry.find(L'='))) name.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return name;
}

// Whether this process holds a secret variable that a child started as `program` should not inherit (one `environment` does not hand on).
bool strips_secrets(std::string_view program, std::span<const std::pair<std::string, std::string>> environment) {
    if (child_takes_secrets(program)) return false;
    bool found = false;
    if (LPWCH all = ::GetEnvironmentStringsW()) {
        for (const wchar_t* p = all; *p != L'\0' && !found; p += std::wcslen(p) + 1) {
            if (*p == L'=') continue;
            const std::string name = variable_name(p);
            found = is_secret_variable(name) && std::none_of(environment.begin(), environment.end(), [&](const auto& v) { return ::_stricmp(v.first.c_str(), name.c_str()) == 0; });
        }
        ::FreeEnvironmentStringsW(all);
    }
    return found;
}

// A child's environment block: this process's variables with the entries replaced or added and, with `strip`, its secret variables left
// out (manual 04), sorted by name as CreateProcessW asks.
std::wstring environment_block(std::span<const std::pair<std::string, std::string>> environment, bool exact, bool strip) {
    std::vector<std::wstring> hidden, variables;
    if (LPWCH all = ::GetEnvironmentStringsW()) {
        // the per-drive directories ("=C:=C:\dir") stay first, as the system keeps them; with `exact` they are all that stays
        for (const wchar_t* p = all; *p != L'\0'; p += std::wcslen(p) + 1) {
            if (*p != L'=' && (exact || (strip && is_secret_variable(variable_name(p))))) continue;
            (*p == L'=' ? hidden : variables).emplace_back(p);
        }
        ::FreeEnvironmentStringsW(all);
    }
    for (const auto& variable : environment) {
        const std::wstring name = wide(variable.first);
        std::erase_if(variables, [&](const std::wstring& e) { return e.size() > name.size() && e[name.size()] == L'=' && ::_wcsnicmp(e.c_str(), name.c_str(), name.size()) == 0; });
        variables.push_back(name + L"=" + wide(variable.second));
    }
    std::sort(variables.begin(), variables.end(), [](const std::wstring& a, const std::wstring& b) { return ::_wcsicmp(a.c_str(), b.c_str()) < 0; });
    std::wstring block;
    for (const std::vector<std::wstring>* list : {&hidden, &variables})
        for (const std::wstring& e : *list) { block += e; block += L'\0'; }
    block += L'\0';
    return block;
}

}  // namespace

bool get_env(std::string_view name, std::string& out) {
    const std::wstring w = wide(name);
    const DWORD n = ::GetEnvironmentVariableW(w.c_str(), nullptr, 0);
    if (n == 0) return false;
    std::wstring v(n, L'\0');
    ::GetEnvironmentVariableW(w.c_str(), v.data(), n);
    v.resize(n - 1);
    const int len = ::WideCharToMultiByte(CP_UTF8, 0, v.c_str(), -1, nullptr, 0, nullptr, nullptr);
    out.assign(static_cast<std::size_t>(len > 0 ? len - 1 : 0), '\0');
    if (len > 1) ::WideCharToMultiByte(CP_UTF8, 0, v.c_str(), -1, out.data(), len, nullptr, nullptr);
    return true;
}

// the process's block for GetEnvironmentVariable and child processes, and this module's C runtime copy for getenv
bool set_env(std::string_view name, std::string_view value) {
    const std::wstring n = wide(name), v = wide(value);
    return ::SetEnvironmentVariableW(n.c_str(), v.c_str()) != 0 && (v.empty() || ::_wputenv_s(n.c_str(), v.c_str()) == 0);
}

bool unset_env(std::string_view name) {
    const std::wstring n = wide(name);
    (void)::_wputenv_s(n.c_str(), L"");
    return ::SetEnvironmentVariableW(n.c_str(), nullptr) != 0;
}

std::vector<std::string> environment_names() {
    std::vector<std::string> names;
    LPWCH all = ::GetEnvironmentStringsW();
    if (all == nullptr) return names;
    // the per-drive directories ("=C:=C:\dir") have no name of their own
    for (const wchar_t* p = all; *p != L'\0'; p += std::wcslen(p) + 1) {
        const wchar_t* eq = std::wcschr(p + 1, L'=');
        if (*p == L'=' || eq == nullptr) continue;
        const std::wstring name(p, static_cast<std::size_t>(eq - p));
        const int len = ::WideCharToMultiByte(CP_UTF8, 0, name.c_str(), static_cast<int>(name.size()), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(len > 0 ? len : 0), '\0');
        if (len > 0) ::WideCharToMultiByte(CP_UTF8, 0, name.c_str(), static_cast<int>(name.size()), out.data(), len, nullptr, nullptr);
        names.push_back(std::move(out));
    }
    ::FreeEnvironmentStringsW(all);
    return names;
}

namespace {
std::mutex g_handed_mutex;
std::vector<HANDLE> g_handed;
}  // namespace

void detail::hand_to_children(void* handle, bool on) noexcept {
    const std::lock_guard<std::mutex> hold(g_handed_mutex);
    const auto at = std::find(g_handed.begin(), g_handed.end(), static_cast<HANDLE>(handle));
    if (on && at == g_handed.end()) g_handed.push_back(static_cast<HANDLE>(handle));
    if (!on && at != g_handed.end()) g_handed.erase(at);
}

namespace {
// A job whose processes end when it is closed or terminated: the tree of a watched run or a ProcessTree::Whole start, which a process
// started with CREATE_BREAKAWAY_FROM_JOB leaves; `client` lets every process the child starts leave, as its server.
HANDLE tree_job(bool client = false) {
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | (client ? JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK : JOB_OBJECT_LIMIT_BREAKAWAY_OK);
    if (job != nullptr && !::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) { ::CloseHandle(job); job = nullptr; }
    return job;
}

// The job closes without ending what is left in it: its root ended by itself.
void let_go(HANDLE job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    (void)::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
}

// CreateProcessW that hands the child its three standard handles and the handed ones only (PROC_THREAD_ATTRIBUTE_HANDLE_LIST), so a child
// another thread starts at the same moment inherits none of them; with `job` the child starts suspended, joins it and resumes.
bool create_child(std::wstring& cmd, DWORD flags, wchar_t* block, const wchar_t* cwd, HANDLE in, HANDLE out, HANDLE err, HANDLE job, PROCESS_INFORMATION& pi) {
    STARTUPINFOEXW si{};
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = err;
    std::vector<HANDLE> candidates = {in, out, err};
    {
        const std::lock_guard<std::mutex> hold(g_handed_mutex);
        candidates.insert(candidates.end(), g_handed.begin(), g_handed.end());
    }
    std::vector<HANDLE> list;
    for (HANDLE h : candidates) {
        DWORD info = 0;
        if (h == nullptr || h == INVALID_HANDLE_VALUE || !::GetHandleInformation(h, &info) || (info & HANDLE_FLAG_INHERIT) == 0) continue;
        if (std::find(list.begin(), list.end(), h) == list.end()) list.push_back(h);
    }
    const DWORD count = static_cast<DWORD>(list.size());
    SIZE_T size = 0;
    (void)::InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<std::uint8_t> storage(size);
    auto* const attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    const bool listed = count > 0 && !storage.empty() && ::InitializeProcThreadAttributeList(attributes, 1, 0, &size);
    if (listed && !::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list.data(), list.size() * sizeof(HANDLE), nullptr, nullptr)) {
        ::DeleteProcThreadAttributeList(attributes);
        return false;
    }
    if (count > 0 && !listed) return false;
    if (listed) si.lpAttributeList = attributes;
    si.StartupInfo.cb = static_cast<DWORD>(listed ? sizeof si : sizeof si.StartupInfo);
    const DWORD all = flags | (listed ? EXTENDED_STARTUPINFO_PRESENT : 0u) | (job != nullptr ? CREATE_SUSPENDED : 0u);
    const BOOL ok = ::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, count > 0 ? TRUE : FALSE, all, block, cwd, &si.StartupInfo, &pi);
    if (listed) ::DeleteProcThreadAttributeList(attributes);
    if (!ok) return false;
    if (job != nullptr) {
        (void)::AssignProcessToJobObject(job, pi.hProcess);
        (void)::ResumeThread(pi.hThread);
    }
    return true;
}

// The reader threads that started end: after the child, its job (whatever it started still holding a pipe), then a cancelled read.
void join_drains(HANDLE (&threads)[2], HANDLE job) {
    HANDLE started[2] = {};
    DWORD n = 0;
    for (HANDLE t : threads)
        if (t != nullptr) started[n++] = t;
    if (n == 0) return;
    if (::WaitForMultipleObjects(n, started, TRUE, 2000) == WAIT_TIMEOUT && job != nullptr) (void)::TerminateJobObject(job, 1);
    for (DWORD i = 0; i < n; ++i)
        while (::WaitForSingleObject(started[i], 100) == WAIT_TIMEOUT) (void)::CancelSynchronousIo(started[i]);
}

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
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out_r, out_w, err_r, err_w;
    if (!::CreatePipe(&out_r, &out_w, &sa, 0)) return false;
    if (!::CreatePipe(&err_r, &err_w, &sa, 0)) { ::CloseHandle(out_r); ::CloseHandle(out_w); return false; }
    ::SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);
    std::wstring cmd = child_line(program, args);
    // no input: a child that reads it ends at once instead of waiting on a console
    HANDLE nul = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    PROCESS_INFORMATION pi{};
    const std::wstring cwd = working_directory.empty() ? std::wstring() : wide(working_directory);
    // an environment of the child's own is a block built beside this process's, which stays as it is
    std::vector<std::pair<std::string, std::string>> marked;
    environment = detail::mcp_marked(program, environment, marked);
    const bool strip = !exact && strips_secrets(program, environment);
    const bool own_block = !environment.empty() || exact || strip;
    std::wstring block = own_block ? environment_block(environment, exact, strip) : std::wstring();
    // a watched or tied child runs in a job that ends with this process, so a killed build or server leaves no child behind
    const std::int64_t until = watch == nullptr ? detail::end_at(limits) : 0;
    HANDLE job = watch != nullptr || tied || until != 0 ? tree_job() : nullptr;
    const std::int64_t started_ns = monotonic_ns();
    std::optional<int> done;  // what a child told as its result before its watch ended it
    const DWORD flags = CREATE_NO_WINDOW | (own_block ? CREATE_UNICODE_ENVIRONMENT : 0u);
    const bool ok = create_child(cmd, flags, own_block ? block.data() : nullptr, cwd.empty() ? nullptr : cwd.c_str(), nul != INVALID_HANDLE_VALUE ? nul : nullptr, out_w, err_w, job, pi);
    ::CloseHandle(out_w);
    ::CloseHandle(err_w);
    if (nul != INVALID_HANDLE_VALUE) ::CloseHandle(nul);
    if (!ok) {
        ::CloseHandle(out_r);
        ::CloseHandle(err_r);
        if (job != nullptr) ::CloseHandle(job);
        return false;
    }
    out.pid = static_cast<std::uint32_t>(pi.dwProcessId);
    Drain out_drain{out_r, &out.stdout_text, limits.tail_bytes};
    Drain err_drain{err_r, &out.stderr_text, limits.tail_bytes};
    if (until != 0) {
        const auto left_ms = [until] { return static_cast<DWORD>(std::clamp<std::int64_t>((until - monotonic_ns()) / 1'000'000, 0, 0x7fffffff)); };
        HANDLE threads[2] = {::CreateThread(nullptr, 0, &drain_thread, &out_drain, 0, nullptr), ::CreateThread(nullptr, 0, &drain_thread, &err_drain, 0, nullptr)};
        out.timed_out = !threads[0] || !threads[1] || ::WaitForSingleObject(pi.hProcess, left_ms()) == WAIT_TIMEOUT;
        // a grandchild that keeps the streams open holds the run as it does without a deadline
        for (HANDLE t : threads)
            if (!out.timed_out && t != nullptr) out.timed_out = ::WaitForSingleObject(t, left_ms()) == WAIT_TIMEOUT;
        if (out.timed_out) {
            if (until == detail::child_deadline().at_ns) detail::keep_stacks(static_cast<std::uint32_t>(pi.dwProcessId), reinterpret_cast<std::intptr_t>(pi.hProcess), {{}, 0, detail::child_deadline().stacks_file}, out);
            (void)::TerminateProcess(pi.hProcess, 1);
            if (job != nullptr) (void)::TerminateJobObject(job, 1);
            (void)::WaitForSingleObject(pi.hProcess, 10'000);
        }
        out.ran_ms = (monotonic_ns() - started_ns) / 1'000'000;
        if (job != nullptr && !out.timed_out) let_go(job);
        join_drains(threads, out.timed_out ? job : nullptr);
        for (HANDLE t : threads)
            if (t != nullptr) ::CloseHandle(t);
    } else if (watch == nullptr) {
        HANDLE err_thread = ::CreateThread(nullptr, 0, &drain_thread, &err_drain, 0, nullptr);
        if (err_thread == nullptr) {
            // no thread to spare: the streams are read in turn
            drain(out_r, out.stdout_text, limits.tail_bytes);
            drain(err_r, out.stderr_text, limits.tail_bytes);
        } else {
            drain(out_r, out.stdout_text, limits.tail_bytes);
            ::WaitForSingleObject(err_thread, INFINITE);
            ::CloseHandle(err_thread);
        }
        ::WaitForSingleObject(pi.hProcess, INFINITE);
        out.ran_ms = (monotonic_ns() - started_ns) / 1'000'000;
        if (job != nullptr) let_go(job);
    } else {
        HANDLE threads[2] = {::CreateThread(nullptr, 0, &drain_thread, &out_drain, 0, nullptr), ::CreateThread(nullptr, 0, &drain_thread, &err_drain, 0, nullptr)};
        detail::StepWatch steps(*watch);
        bool ending = false;  // ended by the watch: a stall, or a stream nothing reads
        std::int64_t killed = 0;
        const auto end_child = [&] {
            if (!out.ended_done) detail::keep_stacks(static_cast<std::uint32_t>(pi.dwProcessId), reinterpret_cast<std::intptr_t>(pi.hProcess), *watch, out);
            // ended through its handle, never by name
            (void)::TerminateProcess(pi.hProcess, 1);
            if (job != nullptr) (void)::TerminateJobObject(job, 1);
            ending = true;
            killed = monotonic_ns();
        };
        if (threads[0] == nullptr || threads[1] == nullptr) {
            out.watch_error = "a thread to read its output did not start";
            end_child();
        }
        for (;;) {
            if (::WaitForSingleObject(pi.hProcess, detail::StepWatch::kPollMs) != WAIT_TIMEOUT) break;
            if (!ending && steps.stalled()) {
                out.ended_done = steps.done().has_value();
                out.stalled = !out.ended_done;
                end_child();
            }
            if (ending && monotonic_ns() - killed >= 10'000'000'000LL) { out.outlived_kill = true; break; }
        }
        steps.finish(out);
        if (out.ended_done) done = steps.done();
        join_drains(threads, job);
        for (HANDLE t : threads)
            if (t != nullptr) ::CloseHandle(t);
    }
    ::CloseHandle(out_r);
    ::CloseHandle(err_r);
    DWORD code = 0;
    ::GetExitCodeProcess(pi.hProcess, &code);
    PROCESS_MEMORY_COUNTERS counters{};
    if (::K32GetProcessMemoryInfo(pi.hProcess, &counters, sizeof counters)) out.peak_resident_bytes = counters.PeakWorkingSetSize;
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    if (job != nullptr) ::CloseHandle(job);
    out.exit_code = done.value_or(static_cast<int>(code));
    out.signal = 0;
    return true;
}
}  // namespace

bool run_process(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, ProcessResult& out, std::string_view working_directory,
                 std::span<const std::pair<std::string, std::string>> environment, bool exact) {
    if (!detail::program_stated(program_class, program)) return false;
    out = ProcessResult{};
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
    return run_child(program_class, program, args, out, working_directory, env, exact, &watch);
}

bool run_tied(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, ProcessResult& out, std::string_view working_directory,
              std::span<const std::pair<std::string, std::string>> environment, bool exact, ProcessLimits limits) {
    if (!detail::program_stated(program_class, program)) return false;
    out = ProcessResult{};
    const bool ran = run_child(program_class, program, args, out, working_directory, environment, exact, nullptr, true, limits);
    if (detail::end_at(limits) == detail::child_deadline().at_ns) detail::tell_child_deadline(program, args, out);
    return ran;
}

void end_with_starter() noexcept {}  // the job of run_tied ends the child

bool open_in_default_app(std::string_view path_or_url) {
    if (detail::refused_default_app(path_or_url)) return false;
    return reinterpret_cast<INT_PTR>(::ShellExecuteW(nullptr, L"open", wide(path_or_url).c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
}

bool run_in_place(ProgramClass program_class, std::string_view program, std::span<const std::string_view> args, int& exit_code) {
    exit_code = -1;
    if (!detail::program_stated(program_class, program)) return false;
    bool confined = false;
    detail::ChildStart start;
    if (std::string refusal; !detail::confine_child(program_class, program, {}, {}, confined, start, refusal)) return false;
    detail::note_started(program);
    const std::string_view chosen = confined ? std::string_view(start.program) : program;
    std::wstring cmd = child_line(chosen, args);
    std::vector<std::pair<std::string, std::string>> marked;
    const std::span<const std::pair<std::string, std::string>> environment = detail::mcp_marked(chosen, start.environment, marked);
    const bool strip = strips_secrets(chosen, environment);
    const bool own_block = !environment.empty() || strip;
    std::wstring block = own_block ? environment_block(environment, false, strip) : std::wstring();
    const std::wstring cwd = start.work_dir.empty() ? std::wstring() : wide(start.work_dir);
    std::fflush(nullptr);
    HANDLE standard[3] = {::GetStdHandle(STD_INPUT_HANDLE), ::GetStdHandle(STD_OUTPUT_HANDLE), ::GetStdHandle(STD_ERROR_HANDLE)};
    for (HANDLE h : standard)
        if (h != nullptr && h != INVALID_HANDLE_VALUE) (void)::SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    HANDLE job = tree_job();
    PROCESS_INFORMATION pi{};
    if (job == nullptr || !create_child(cmd, own_block ? CREATE_UNICODE_ENVIRONMENT : 0u, own_block ? block.data() : nullptr, cwd.empty() ? nullptr : cwd.c_str(), standard[0], standard[1],
                                        standard[2], job, pi)) {
        if (job != nullptr) CloseHandle(job);
        return false;
    }
    CloseHandle(pi.hThread);
    (void)::SetConsoleCtrlHandler(nullptr, TRUE);  // Ctrl-C is the child's, this process only passes its code on
    (void)::WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    (void)::GetExitCodeProcess(pi.hProcess, &code);
    (void)::SetConsoleCtrlHandler(nullptr, FALSE);
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    exit_code = static_cast<int>(code);
    return true;
}

DetachedProgram::~DetachedProgram() {
    if (handle_ != 0) (void)::CloseHandle(reinterpret_cast<HANDLE>(handle_));
}

bool DetachedProgram::ended(int& exit_code) noexcept {
    if (handle_ == 0) return false;
    if (!ended_) {
        if (::WaitForSingleObject(reinterpret_cast<HANDLE>(handle_), 0) != WAIT_OBJECT_0) return false;
        DWORD code = 0;
        (void)::GetExitCodeProcess(reinterpret_cast<HANDLE>(handle_), &code);
        ended_ = true;
        exit_code_ = static_cast<int>(code);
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
    const std::string_view chosen = confined ? std::string_view(start.program) : program;
    std::wstring cmd = child_line(chosen, args);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::vector<std::pair<std::string, std::string>> marked;
    const std::span<const std::pair<std::string, std::string>> environment = detail::mcp_marked(chosen, start.environment, marked);
    const bool strip = strips_secrets(chosen, environment);
    const bool own_block = !environment.empty() || strip;
    std::wstring block = own_block ? environment_block(environment, false, strip) : std::wstring();
    const std::string work_dir = confined ? start.work_dir : std::string(how.working_directory);
    const std::wstring cwd = work_dir.empty() ? std::wstring() : wide(work_dir);
    const wchar_t* const in = cwd.empty() ? nullptr : cwd.c_str();
    const DWORD console = how.own_console ? DWORD{CREATE_NEW_CONSOLE} : DWORD{DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP};
    const DWORD flags = console | (own_block ? DWORD{CREATE_UNICODE_ENVIRONMENT} : DWORD{0});
    // out of the caller's jobs where they allow it (the launcher's kill-on-close job), else inside them
    if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, flags | CREATE_BREAKAWAY_FROM_JOB, own_block ? block.data() : nullptr, in, &si, &pi) &&
        (::GetLastError() != ERROR_ACCESS_DENIED || !::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, flags, own_block ? block.data() : nullptr, in, &si, &pi)))
        return 0;
    CloseHandle(pi.hThread);
    if (how.watch != nullptr) {
        DetachedProgram started;
        started.pid_ = static_cast<std::uint32_t>(pi.dwProcessId);
        started.handle_ = reinterpret_cast<std::intptr_t>(pi.hProcess);
        *how.watch = std::move(started);
    } else {
        CloseHandle(pi.hProcess);
    }
    return pi.dwProcessId;
}

std::uint32_t current_process_id() noexcept { return ::GetCurrentProcessId(); }

void replace_process(std::string_view, std::span<const std::string_view>) {}
bool started_by_system() { return false; }
void ask_process_to_end(std::uint32_t) noexcept {}

bool secure_random(std::span<std::uint8_t> out) noexcept {
    for (std::size_t done = 0; done < out.size();) {
        const ULONG n = static_cast<ULONG>(std::min<std::size_t>(out.size() - done, std::size_t{1} << 20));
        if (!BCRYPT_SUCCESS(::BCryptGenRandom(nullptr, out.data() + done, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return false;
        done += n;
    }
    return true;
}

bool process_alive(std::uint32_t pid) noexcept {
    if (pid == 0) return false;
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h == nullptr) return ::GetLastError() == ERROR_ACCESS_DENIED;  // exists, but belongs to someone else
    DWORD code = 0;
    const bool alive = ::GetExitCodeProcess(h, &code) != 0 && code == STILL_ACTIVE;
    ::CloseHandle(h);
    return alive;
}

std::vector<std::uint32_t> processes_for_executable(std::string_view program) {
    std::vector<std::uint32_t> out;
    if (program.empty()) return out;
    const int wn = ::MultiByteToWideChar(CP_UTF8, 0, program.data(), static_cast<int>(program.size()), nullptr, 0);
    if (wn <= 0) return out;
    std::wstring raw(static_cast<std::size_t>(wn), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, program.data(), static_cast<int>(program.size()), raw.data(), wn);
    auto normalize = [](const wchar_t* path) -> std::wstring {
        const DWORD need = ::GetFullPathNameW(path, 0, nullptr, nullptr);
        if (need == 0) return std::wstring(path);
        std::wstring full(need, L'\0');
        const DWORD written = ::GetFullPathNameW(path, need, full.data(), nullptr);
        if (written == 0 || written >= need) return std::wstring(path);
        full.resize(written);
        if (full.starts_with(LR"(\\?\)")) full.erase(0, 4);
        return full;
    };
    const std::wstring target = normalize(raw.c_str());
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    const DWORD self = ::GetCurrentProcessId();
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    if (::Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == 0 || pe.th32ProcessID == self) continue;
            HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (h == nullptr) continue;
            DWORD code = 0;
            if (::GetExitCodeProcess(h, &code) != 0 && code == STILL_ACTIVE) {
                std::wstring buf(1024, L'\0');
                DWORD len = static_cast<DWORD>(buf.size());
                if (::QueryFullProcessImageNameW(h, 0, buf.data(), &len) != 0 && len > 0) {
                    buf.resize(len);
                    const std::wstring image = normalize(buf.c_str());
                    if (::CompareStringOrdinal(image.c_str(), static_cast<int>(image.size()), target.c_str(), static_cast<int>(target.size()), TRUE) == CSTR_EQUAL)
                        out.push_back(static_cast<std::uint32_t>(pe.th32ProcessID));
                }
            }
            ::CloseHandle(h);
        } while (::Process32NextW(snap, &pe));
    }
    ::CloseHandle(snap);
    return out;
}

std::string host_name() {
    wchar_t name[256] = {};
    DWORD size = 255;
    if (!::GetComputerNameExW(ComputerNameDnsHostname, name, &size) || size == 0) return "unknown";
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(size), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(size), out.data(), n, nullptr, nullptr);
    return out.empty() ? std::string("unknown") : out;
}

std::uint64_t resident_bytes() noexcept {
    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = sizeof counters;
    if (!::K32GetProcessMemoryInfo(::GetCurrentProcess(), &counters, sizeof counters)) return 0;
    return static_cast<std::uint64_t>(counters.WorkingSetSize);
}

namespace {
std::atomic<std::uint64_t> g_heap_kept{0};
}  // namespace
std::uint64_t heap_kept_bytes() noexcept { return g_heap_kept.load(std::memory_order_relaxed); }

std::uint64_t heap_in_use_bytes() noexcept {
#if defined(JAGE_SANITIZER_HEAP)
    return static_cast<std::uint64_t>(__sanitizer_get_current_allocated_bytes());
#else
    HEAP_SUMMARY summary{};
    summary.cb = sizeof summary;
    if (!::HeapSummary(::GetProcessHeap(), 0, &summary)) return 0;  // the C runtime allocates from the process heap
    g_heap_kept.store(summary.cbCommitted > summary.cbAllocated ? summary.cbCommitted - summary.cbAllocated : 0, std::memory_order_relaxed);
    return static_cast<std::uint64_t>(summary.cbAllocated);
#endif
}

namespace {
JAGE_MEMORY_POOL("heap-kept", "platform", "what the system's allocator keeps reserved beyond the blocks in use, not all of it resident", core::MemoryKind::Kept, &heap_kept_bytes);
// the platform is the memory report's source of the heap in use and the footprint (manual 02, "Memory pools")
[[maybe_unused]] const bool g_memory_sources = [] {
#if defined(JAGE_SANITIZER_HEAP)
    core::set_heap_source(&heap_in_use_bytes, "sanitizer allocator");
#else
    core::exchange_heap_source({&heap_in_use_bytes, "HeapSummary", core::HeapSampling::BlocksAllocations});
#endif
    core::set_footprint_source(&resident_bytes);
    return true;
}();
}  // namespace

std::uint64_t peak_resident_bytes() noexcept {
    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = sizeof counters;
    if (!::K32GetProcessMemoryInfo(::GetCurrentProcess(), &counters, sizeof counters)) return 0;
    return static_cast<std::uint64_t>(counters.PeakWorkingSetSize);
}

}  // namespace jage::platform

// ---- Process: piped child -----------------------------------------------------------------
namespace jage::platform {

Process::~Process() {
    if (handle_ != 0 && !exited_) { kill(); (void)wait(1000); }
    for (const std::intptr_t h : {in_, out_, err_}) if (h >= 0) CloseHandle(reinterpret_cast<HANDLE>(h));
    if (handle_ != 0) CloseHandle(reinterpret_cast<HANDLE>(handle_));
    // the job ends what the child left running
    if (job_ != 0) CloseHandle(reinterpret_cast<HANDLE>(job_));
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
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE in_read = nullptr, in_write = nullptr, out_read = nullptr, out_write = nullptr, err_read = nullptr, err_write = nullptr;
    const auto close_all = [&] { for (HANDLE h : {in_read, in_write, out_read, out_write, err_read, err_write}) if (h != nullptr) CloseHandle(h); };
    if (!CreatePipe(&in_read, &in_write, &sa, 0) || !CreatePipe(&out_read, &out_write, &sa, 0) || (capture_stderr && !CreatePipe(&err_read, &err_write, &sa, 0))) { close_all(); return false; }
    SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    if (err_read != nullptr) SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);
    std::wstring cmd = child_line(program, args);
    PROCESS_INFORMATION pi{};
    const std::wstring cwd = working_directory.empty() ? std::wstring() : wide(working_directory);
    std::vector<std::pair<std::string, std::string>> marked;
    environment = detail::mcp_marked(program, environment, marked);
    const bool strip = !exact && strips_secrets(program, environment);
    const bool own_block = !environment.empty() || exact || strip;
    std::wstring block = own_block ? environment_block(environment, exact, strip) : std::wstring();
    const DWORD flags = CREATE_NO_WINDOW | (own_block ? CREATE_UNICODE_ENVIRONMENT : 0u);
    const bool own_job = tree == ProcessTree::Whole || tree == ProcessTree::Client;
    HANDLE job = own_job ? tree_job(tree == ProcessTree::Client) : nullptr;
    if (own_job && job == nullptr) { close_all(); return false; }
    const auto create = [&](DWORD with) {
        return create_child(cmd, with, own_block ? block.data() : nullptr, cwd.empty() ? nullptr : cwd.c_str(), in_read, out_write,
                            err_write != nullptr ? err_write : GetStdHandle(STD_ERROR_HANDLE), job, pi);
    };
    // a server's starter leaves the caller's jobs where they allow it, else it starts inside them
    bool ok = create(flags | (tree == ProcessTree::ServerStart ? static_cast<DWORD>(CREATE_BREAKAWAY_FROM_JOB) : 0u));
    if (!ok && tree == ProcessTree::ServerStart && ::GetLastError() == ERROR_ACCESS_DENIED) ok = create(flags);
    CloseHandle(in_read);
    CloseHandle(out_write);
    if (err_write != nullptr) CloseHandle(err_write);
    in_read = out_write = err_write = nullptr;
    if (!ok) {
        close_all();
        if (job != nullptr) CloseHandle(job);
        return false;
    }
    CloseHandle(pi.hThread);
    job_ = reinterpret_cast<std::intptr_t>(job);
    handle_ = reinterpret_cast<std::intptr_t>(pi.hProcess);
    pid_ = pi.dwProcessId;
    in_ = reinterpret_cast<std::intptr_t>(in_write);
    out_ = reinterpret_cast<std::intptr_t>(out_read);
    err_ = err_read != nullptr ? reinterpret_cast<std::intptr_t>(err_read) : -1;
    exited_ = false;
    return true;
}

bool Process::running() const noexcept {
    if (handle_ == 0 || exited_) return false;
    if (WaitForSingleObject(reinterpret_cast<HANDLE>(handle_), 0) == WAIT_TIMEOUT) return true;
    // ended: keep the status, as the POSIX backend does for a child it reaps, and end what it left in its tree
    DWORD code = 0;
    GetExitCodeProcess(reinterpret_cast<HANDLE>(handle_), &code);
    exited_ = true;
    exit_code_ = static_cast<int>(code);
    if (job_ != 0) (void)TerminateJobObject(reinterpret_cast<HANDLE>(job_), 137);
    return false;
}

bool Process::write(std::string_view bytes) {
    if (in_ < 0) return false;
    std::size_t done = 0;
    while (done < bytes.size()) { DWORD n = 0; if (!WriteFile(reinterpret_cast<HANDLE>(in_), bytes.data() + done, static_cast<DWORD>(bytes.size() - done), &n, nullptr)) return false; done += n; }
    return true;
}

namespace {
// whatever one pipe has within `timeout_ms`, appended; false at its end or on an error, which `error` then holds
bool read_pipe(std::intptr_t pipe, std::string& out, int timeout_ms, int& error) {
    if (pipe < 0) { error = -1; return false; }
    const auto ended = [&error](DWORD e) {
        error = e == ERROR_BROKEN_PIPE ? 0 : static_cast<int>(e);
        return false;
    };
    const HANDLE h = reinterpret_cast<HANDLE>(pipe);
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout_ms);
    while (true) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
            const DWORD peek_error = GetLastError();
            // the peek fails only once every write end closed or on a bad handle, so ReadFile returns at once: queued bytes, then the end
            char tail[4096];
            DWORD n = 0;
            if (!ReadFile(h, tail, sizeof tail, &n, nullptr)) return ended(GetLastError());
            if (n == 0) return ended(peek_error);
            out.append(tail, n);
            return true;
        }
        if (avail > 0) { std::string buf(avail, '\0'); DWORD n = 0; if (!ReadFile(h, buf.data(), avail, &n, nullptr)) return ended(GetLastError()); out.append(buf.data(), n); return true; }
        if (GetTickCount64() >= deadline) return true;
        Sleep(5);
    }
}
}  // namespace

bool Process::read(std::string& out, int timeout_ms) { return read_pipe(out_, out, timeout_ms, read_error_); }

bool Process::read_stderr(std::string& out, int timeout_ms) {
    int error = 0;
    return read_pipe(err_, out, timeout_ms, error);
}

bool Process::read_until(std::string& out, std::string_view terminator, int timeout_ms) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout_ms);
    while (out.find(terminator) == std::string::npos) {
        if (GetTickCount64() >= deadline) return false;
        if (!read(out, 50)) return out.find(terminator) != std::string::npos;
    }
    return true;
}

void Process::close_stdin() noexcept { if (in_ >= 0) { CloseHandle(reinterpret_cast<HANDLE>(in_)); in_ = -1; } }
void Process::close_stdout() noexcept { if (out_ >= 0) { CloseHandle(reinterpret_cast<HANDLE>(out_)); out_ = -1; } }

int Process::wait(int timeout_ms) {
    if (handle_ == 0) return -1;
    if (exited_) return exit_code_;
    if (WaitForSingleObject(reinterpret_cast<HANDLE>(handle_), timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms)) != WAIT_OBJECT_0) return -1;
    DWORD code = 0;
    GetExitCodeProcess(reinterpret_cast<HANDLE>(handle_), &code);
    exited_ = true;
    exit_code_ = static_cast<int>(code);
    if (job_ != 0) (void)TerminateJobObject(reinterpret_cast<HANDLE>(job_), 137);
    return exit_code_;
}

void Process::kill() noexcept {
    if (handle_ == 0 || exited_) return;
    if (job_ != 0) (void)TerminateJobObject(reinterpret_cast<HANDLE>(job_), 137);
    else TerminateProcess(reinterpret_cast<HANDLE>(handle_), 137);
}

bool input_is_terminal() noexcept {
    DWORD mode = 0;
    return !batch_mode() && GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
}

bool output_is_terminal() noexcept {
    DWORD mode = 0;
    return !batch_mode() && GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode) != 0;
}

std::int64_t read_standard_input(std::span<char> into) noexcept {
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (in == nullptr || in == INVALID_HANDLE_VALUE) return 0;
    DWORD got = 0;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(into.size(), 1u << 20));
    if (ReadFile(in, into.data(), want, &got, nullptr)) return static_cast<std::int64_t>(got);
    const DWORD error = GetLastError();
    return error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF ? 0 : -1;
}

}  // namespace jage::platform
