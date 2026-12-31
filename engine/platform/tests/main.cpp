#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/apple_system.hpp"
#include "jage/platform/entry.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/foreground.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/speech.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#include "start_kinds.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>

#include <filesystem>
#else
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <mach/mach.h>
#include <sys/resource.h>
#endif

#if defined(JAGE_TEST_MINIMISE_APPLE)
void jage_test_minimise_windows();  // minimise_apple.mm
#endif
#if defined(JAGE_TEST_SEND_QUIT)
#include "jage/platform/backend.hpp"
#include "send_quit.hpp"
#endif

int crash_child(std::string_view mode, std::string_view record);
int crash_report_child(std::string_view mode, std::string_view folder);
int log_child(std::string_view mode, std::string_view folder);
int stl_child(std::string_view type, std::string_view index);

namespace {
std::string g_exit_marker;
std::atomic<bool> g_exit_cleanup_started{false};
bool g_exit_inner = false;

int late_worker_child() {
    namespace p = jage::platform;
    struct Worker {
        p::ThreadHandle thread;
        std::atomic<bool> closing{false};

        ~Worker() {
            if (!thread.joinable) return;
            closing.store(true, std::memory_order_release);
            closing.notify_one();
            p::join_thread(thread);
        }
    };
    static Worker worker;
    p::wake_events();
    const auto finish = [](void*) {
        worker.closing.wait(false, std::memory_order_acquire);
        p::wake_events();
    };
    return p::start_thread_with_stack(p::ThreadKind::Service, std::size_t{512} << 10, finish, nullptr, worker.thread) ? 0 : 1;
}

void slow_exit_cleanup() noexcept {
    g_exit_cleanup_started.store(true, std::memory_order_release);
    if (g_exit_inner) jage::platform::exit_now(5);
    jage::platform::sleep_ns(6'000'000'000);
    (void)jage::platform::write_text(g_exit_marker, "cleaned\n");
}

void first_exit_now(void*) { jage::platform::exit_now(7); }

// exit-now <race | inner> <marker>: a cleanup of six seconds while a second thread calls exit_now, or that calls it itself
int exit_now_child(std::string_view mode, const char* marker) {
    g_exit_marker = marker;
    g_exit_inner = mode == "inner";
    jage::platform::add_exit_cleanup(&slow_exit_cleanup);
    jage::platform::ThreadHandle first;
    if (!jage::platform::start_thread_with_stack(jage::platform::ThreadKind::Work, std::size_t{256} << 10, &first_exit_now, nullptr, first)) return 1;
    for (int i = 0; i < 5000 && !g_exit_cleanup_started.load(std::memory_order_acquire); ++i) jage::platform::sleep_ns(1'000'000);
    if (g_exit_inner) for (;;) jage::platform::sleep_ns(50'000'000);
    jage::platform::exit_now(9);
}

#if defined(__APPLE__)
struct PriorityProbe {
    int level = -1;
    int set = 1;
    int base = -1;
    std::atomic<bool> done{false};
};

void probe_priority(void* p) {
    auto& r = *static_cast<PriorityProbe*>(p);
    if (r.level >= 0) r.set = jage::platform::set_current_thread_priority(static_cast<jage::platform::ThreadPriority>(r.level)) ? 1 : 0;
    thread_extended_info_data_t info{};
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    const mach_port_t self = ::mach_thread_self();
    if (::thread_info(self, THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&info), &count) == KERN_SUCCESS) r.base = info.pth_priority;
    (void)::mach_port_deallocate(::mach_task_self(), self);
    r.done.store(true, std::memory_order_release);
}

bool run_priority_probe(PriorityProbe& r) {
    jage::platform::ThreadHandle th;
    if (!jage::platform::start_thread_with_stack(jage::platform::ThreadKind::Work, std::size_t{256} << 10, &probe_priority, &r, th)) return false;
    // wait before joining: pthread_join raises a lower-priority thread to the joiner's priority while it waits
    while (!r.done.load(std::memory_order_acquire)) jage::platform::sleep_ns(100'000);
    jage::platform::join_thread(th);
    return true;
}

// niced-priorities: under nice 19 or an inherited nice 20, fresh default and each level print their base priority and whether the call reported it set
int niced_priorities() {
    errno = 0;
    const int current = ::getpriority(PRIO_PROCESS, 0);
    if (errno != 0) return 1;
    if (current < 19 && ::setpriority(PRIO_PROCESS, 0, 19) != 0) return 1;
    PriorityProbe d, l, n, h, t;
    l.level = static_cast<int>(jage::platform::ThreadPriority::Low);
    n.level = static_cast<int>(jage::platform::ThreadPriority::Normal);
    h.level = static_cast<int>(jage::platform::ThreadPriority::High);
    t.level = static_cast<int>(jage::platform::ThreadPriority::TimeCritical);
    for (PriorityProbe* r : {&d, &l, &n, &h, &t})
        if (!run_priority_probe(*r)) return 1;
    std::printf("nice %d default %d low %d set %d normal %d set %d high %d set %d timecritical %d set %d\n", ::getpriority(PRIO_PROCESS, 0),
                d.base, l.base, l.set, n.base, n.set, h.base, h.set, t.base, t.set);
    return jage::test::finish_child(0);
}
#endif

void record(const char* line) {
    std::printf("%s\n", line);
    std::fflush(stdout);
}

bool start_orphan() {
#if defined(_WIN32)
    const std::string exe = jage::platform::executable_path();
    std::wstring cmd = L"\"";
    cmd.resize(cmd.size() + exe.size() * 2 + 2);
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, exe.data(), static_cast<int>(exe.size()), cmd.data() + 1, static_cast<int>(exe.size() * 2 + 1));
    if (n <= 0) return false;
    cmd.resize(static_cast<std::size_t>(n) + 1);
    cmd += L"\" sleep-child";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return true;
#else
    std::fflush(stdout);
    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        // a session of its own: outside the child's process group
        (void)::setsid();
        for (int i = 0; i < 200; ++i) jage::platform::sleep_ns(100'000'000);
        ::_exit(0);
    }
    return true;
#endif
}

int operation_child(int argc, char** argv) {
    const std::string_view mode = argv[2];
    if (std::string_view(argv[argc - 1]) != "--progress") return 2;
    if (mode == "succeed") {
        for (int i = 1; i <= 3; ++i) std::printf("{\"progress\": {\"step\": \"copy\", \"done\": %d, \"total\": 3}}\n", i);
        record("{\"output\": \"the child says hello\"}");
        record("{\"output\": \"the started app says hello\", \"subsystem\": \"device\"}");
        std::fputs("platform: a warning of the child\n", stderr);
        std::fflush(stderr);
        record("{\"ok\": true, \"result\": {\"answer\": 42}, \"seconds\": 0.25}");
        return jage::test::finish_child(0);
    }
    if (mode == "fail") {
        record("{\"ok\": false, \"error\": \"the child refused: no such package\", \"seconds\": 0}");
        return jage::test::finish_child(1);
    }
    // a grandchild in the child's tree: its process id as an output record, then the child holds
    if (mode == "hold-tree") {
        jage::platform::Process grandchild;
        const std::string_view sleep_args[] = {"sleep-child"};
        if (!grandchild.start(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), sleep_args)) return 1;
        std::printf("{\"output\": \"grandchild %u\"}\n", grandchild.pid());
        std::fflush(stdout);
        for (int i = 0; i < 300; ++i) jage::platform::sleep_ns(100'000'000);
        return jage::test::finish_child(0);
    }
    // a process outside the child's tree keeps the child's stdout open for 20 s after the child wrote its result and ended
    if (mode == "orphan-pipe") {
        if (!start_orphan()) return 1;
        record("{\"ok\": true, \"result\": {}, \"seconds\": 0}");
        return jage::test::finish_child(0);
    }
    // the result written, then the child lives on until <file> exists (30 s at most)
    if (mode == "ok-then-linger" && argc > 4) {
        record("{\"ok\": true, \"result\": {\"answer\": 7}, \"seconds\": 0}");
        for (int i = 0; i < 3000 && !jage::platform::exists(argv[3]); ++i) jage::platform::sleep_ns(10'000'000);
        return jage::test::finish_child(0);
    }
    // the result written, then a failing exit code
    if (mode == "ok-then-exit-3") {
        record("{\"ok\": true, \"result\": {}, \"seconds\": 0}");
        return jage::test::finish_child(3);
    }
    // a step record every 100 ms; once one does not write, <marker> says so and the child refuses as jage does for a gone reader
    if (mode == "steps" && argc > 4) {
#if defined(SIGPIPE)
        (void)std::signal(SIGPIPE, SIG_IGN);
#endif
        for (int i = 0; i < 300; ++i) {
            if (std::printf("{\"progress\":{\"step\":\"install\",\"done\":%d,\"total\":300}}\n", i) < 0 || std::fflush(stdout) != 0) {
                (void)jage::platform::write_text(argv[3], "stopped");
                return jage::test::finish_child(1);
            }
            jage::platform::sleep_ns(100'000'000);
        }
        return jage::test::finish_child(0);
    }
    // the committing step, then two files written one after the other with time between them, then the result
    if (mode == "commit" && argc > 4) {
        const std::string first = std::string(argv[3]) + ".first", second = std::string(argv[3]) + ".second";
        record("{\"progress\":{\"step\":\"write\",\"done\":0,\"total\":0}}");
        if (!jage::platform::write_text(first, "1")) return 1;
        for (int i = 0; i < 15; ++i) jage::platform::sleep_ns(100'000'000);
        if (!jage::platform::write_text(second, "2")) return 1;
        record("{\"ok\": true, \"result\": {}, \"seconds\": 1.5}");
        return jage::test::finish_child(0);
    }
    // writes beside its target and would rename at the end: a cancel leaves no target
    if (mode == "hold" && argc > 4) {
        const std::string target = argv[3];
        if (!jage::platform::create_directories(target + ".partial")) return 1;
        record("{\"progress\": {\"step\": \"unpack\", \"done\": 0, \"total\": 1}}");
        for (int i = 0; i < 300; ++i) jage::platform::sleep_ns(100'000'000);
        (void)jage::platform::rename(target + ".partial", target);
        record("{\"ok\": true, \"result\": {}, \"seconds\": 30}");
        return jage::test::finish_child(0);
    }
    return 2;
}

void minimise_own_windows([[maybe_unused]] jage::platform::WindowId w) {
#if defined(_WIN32)
    (void)::ShowWindow(static_cast<HWND>(jage::platform::native_surface(w).layer_or_hwnd), SW_MINIMIZE);
#elif defined(JAGE_TEST_MINIMISE_APPLE)
    jage_test_minimise_windows();
#endif
}

// A window of its own shown, then the parent's window brought in front of it; holds its window until <stop> exists (30 s at most).
int raise_child(const char* stop, const char* parent) {
    namespace p = jage::platform;
    if (!jage::test::windows_allowed() || !p::init()) {
        record("shown 0 no display");
        return jage::test::finish_child(1);
    }
    p::WindowDesc d;
    d.title = "jage raise test child";
    d.width = 240;
    d.height = 160;
    d.visible = false;
    const p::WindowId w = p::create_window(d);
    if (w == 0) {
        record("shown 0 no window");
        return jage::test::finish_child(1);
    }
    p::show_window(w, true);
    std::vector<p::Event> events;
    p::WindowState state;
    const std::int64_t start = p::monotonic_ns();
    while (p::monotonic_ns() - start < 5'000'000'000LL && !(p::window_state(w, state) && state.key && state.app_active)) {
        p::wait_events(0.01);
        (void)p::poll_events(events);
    }
    std::printf("shown %d\n", state.key && state.app_active ? 1 : 0);
    std::fflush(stdout);
    const auto pump_until = [&](const std::string& file) {
        while (!p::exists(file) && !p::exists(stop) && p::monotonic_ns() - start < 30'000'000'000LL) {
            p::wait_events(0.02);
            (void)p::poll_events(events);
        }
        return p::exists(file);
    };
    const auto raise_parent = [&](const char* line) {
        std::string why;
        const bool raised = p::raise_process_window(static_cast<std::uint32_t>(std::strtoul(parent, nullptr, 10)), why);
        std::printf("%s %d %s\n", line, raised ? 1 : 0, why.c_str());
        std::fflush(stdout);
    };
    raise_parent("raised");
    // <stop>.min: its window goes to the Dock or the taskbar, then it brings the parent forward again
    if (pump_until(std::string(stop) + ".min")) {
        minimise_own_windows(w);
        for (int i = 0; i < 25; ++i) {
            p::wait_events(0.02);
            (void)p::poll_events(events);
        }
        raise_parent("again");
    }
    (void)pump_until(stop);
    p::destroy_window(w);
    p::shutdown();
    return jage::test::finish_child(0);
}

#if defined(JAGE_TEST_SEND_QUIT)
// A window whose loop names every Quit event and ends at the one it does not refuse; 15 s at most, then exit code 3.
int quit_child(std::string_view mode) {
    namespace p = jage::platform;
    if (!jage::test::windows_allowed() || !p::init()) return jage::test::finish_child(1);
    p::WindowDesc d;
    d.title = "jage quit test child";
    d.width = 240;
    d.height = 160;
    const p::WindowId w = p::create_window(d);
    const auto say = [](const char* line) { std::printf("%s\n", line); std::fflush(stdout); };
    say(w != 0 ? "ready" : "no window");
    std::vector<p::Event> events;
    if (mode == "fatal" || mode == "fatal-worker") {
        (void)p::set_env("JAGE_TEST_SHORT_FATAL_ALERT", "1");
        p::MessageBoxDesc box;
        box.title = "JAGE fatal alert test";
        box.text = "This test closes itself.";
        box.kind = p::MessageKind::Error;
        p::MessageResult result{};
        bool shown = false;
        if (mode == "fatal-worker") {
            struct Request { p::MessageBoxDesc box; bool shown = false; } request{box};
            p::ThreadHandle worker;
            const auto report = [](void* data) {
                auto& r = *static_cast<Request*>(data);
                p::MessageResult response{};
                r.shown = p::backend::native_message_box(r.box, true, response);
            };
            if (p::start_thread_with_stack(p::ThreadKind::Work, std::size_t{512} << 10, report, &request, worker)) {
                p::join_thread(worker);
                shown = request.shown;
            }
        } else shown = p::backend::native_message_box(box, true, result);
        p::destroy_window(w);
        p::shutdown();
        return jage::test::finish_child(shown ? 0 : 1);
    }
    bool refuse = mode == "refuse", ended = false;
    int code = 3;
    if (mode == "menu") jage_test_menu_quit();
    const std::int64_t start = p::monotonic_ns();
    while (!ended && p::monotonic_ns() - start < 15'000'000'000LL) {
        if (mode == "alert" || mode == "signal") {
            const bool signal = mode == "signal";
            if (signal) p::install_termination_handler();
            p::MessageBoxDesc box;
            box.title = "jage quit test alert";
            box.buttons = p::MessageButtons::OkCancel;
            say(p::message_box(box) == p::MessageResult::Cancel ? "alert cancelled" : "alert answered");
            if (signal) { p::shutdown(); return jage::test::finish_child(0); }
            mode = "";
        }
        p::wait_events(0.5);
        (void)p::poll_events(events);
        for (const p::Event& e : events) {
            if (e.type != p::EventType::Quit) continue;
            say(e.session_end ? "quit session" : "quit user");
            if (refuse) {
                refuse = false;
                say(p::refuse_quit() ? "refused" : "nothing to refuse");
                continue;
            }
            ended = true;
            code = 0;
        }
    }
    p::destroy_window(w);
    p::shutdown();
    return jage::test::finish_child(code);
}

int open_docs_child() {
    namespace p = jage::platform;
    if (!jage::test::windows_allowed() || !p::init()) return jage::test::finish_child(1);
    p::WindowDesc d;
    d.title = "jage open-docs test child";
    d.width = 240;
    d.height = 160;
    const p::WindowId w = p::create_window(d);
    const auto say = [](const std::string& line) { std::printf("%s\n", line.c_str()); std::fflush(stdout); };
    say(w != 0 ? "ready" : "no window");
    std::vector<p::Event> events;
    bool ended = false;
    int code = 3;
    const std::int64_t start = p::monotonic_ns();
    while (!ended && p::monotonic_ns() - start < 15'000'000'000LL) {
        p::wait_events(0.5);
        (void)p::poll_events(events);
        const std::vector<std::string> docs = p::take_opened_documents();
        if (!docs.empty()) {
            for (const std::string& path : docs) say("doc " + path);
            if (p::take_opened_documents().empty()) say("drained");
        }
        for (const p::Event& e : events) {
            if (e.type == p::EventType::Quit) { ended = true; code = 0; }
        }
    }
    p::destroy_window(w);
    p::shutdown();
    return jage::test::finish_child(code);
}
#endif
#if defined(_MSC_VER)
#define JAGE_STANDS __declspec(noinline)
#else
#define JAGE_STANDS [[gnu::noinline]]
#endif
JAGE_STANDS void stand_in_a_worker() {
    for (int i = 0; i < 600; ++i) jage::platform::sleep_ns(100'000'000);
}
JAGE_STANDS void stand_on_purpose() {
    jage::platform::progress_step("stands");
    for (int i = 0; i < 600; ++i) jage::platform::sleep_ns(100'000'000);
}
#undef JAGE_STANDS
int standing_child() {
    jage::platform::ThreadHandle worker;
    const auto work = [](void*) {
        jage::platform::set_current_thread_name("stands-worker");
        stand_in_a_worker();
    };
    if (!jage::platform::start_thread_with_stack(jage::platform::ThreadKind::Service, std::size_t{256} << 10, work, nullptr, worker)) return 1;
    stand_on_purpose();
    jage::platform::join_thread(worker);
    return 0;
}
}  // namespace

#if defined(_WIN32)
namespace {
// start-named <create | search | spawn> <name> [args]: starts a program as one kind of tool does
int start_named(int argc, char** argv) {
    const std::string_view kind = argv[2];
    std::vector<std::wstring> words;
    for (int i = 3; i < argc; ++i) words.push_back(std::filesystem::path(argv[i]).wstring());
    if (kind == "spawn") {
        std::vector<const wchar_t*> list;
        for (const std::wstring& w : words) list.push_back(w.c_str());
        list.push_back(nullptr);
        return static_cast<int>(::_wspawnvp(_P_WAIT, list.front(), list.data()));
    }
    if (kind == "search") {
        std::wstring found(32768, L'\0');
        const DWORD n = ::SearchPathW(nullptr, words.front().c_str(), L".exe", static_cast<DWORD>(found.size()), found.data(), nullptr);
        if (n == 0 || n >= found.size()) return 127;
        found.resize(n);
        words.front() = std::move(found);
    }
    std::wstring line = L"\"" + words.front() + L"\"";
    for (std::size_t i = 1; i < words.size(); ++i) line += L" " + words[i];
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = ::GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return 127;
    DWORD code = 127;
    if (::WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0) (void)::GetExitCodeProcess(pi.hProcess, &code);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}
}  // namespace
#endif

// stdio-bytes: fixed lines through every stdout and stderr path, read by the process test
// run-state <name>: a start of that application: whether the run before ended suspended, asked twice, and whether its marker is left
int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc == 6 && std::string_view(argv[1]) == "utf8-entry") {
        std::string name, contents;
        if (argv[argc] != nullptr || !jage::platform::get_env("TEST_UTF8_ENTRY_PATH", name) || name != argv[2]) return 1;
        if (!jage::platform::read_text(name, contents) || contents != argv[3]) return 1;
        return std::string_view(argv[4]).empty() && std::string_view(argv[5]) == "a \\" ? 0 : 1;
    }
    // closed-stdio-parent <file>: started with stdout and stderr closed, runs stderr-flood and writes what came on its stdout into <file>
    if (argc > 2 && std::string_view(argv[1]) == "closed-stdio-parent") {
        const std::string_view args[] = {"stderr-flood"};
        jage::platform::ProcessResult r;
        const bool ran = jage::platform::run_process(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), args, r);
        return ran && jage::platform::write_text(argv[2], r.stdout_text + std::to_string(r.stderr_text.size()) + "\n") ? 0 : 1;
    }
    // stderr-flood: what its input gave, then 1 MiB on stderr while stdout is open, then "done" on stdout
    // in-place: hands this run to `answer-line`, which answers one line of its own stdin while it stays open and ends with 7 at its end
    if (argc > 1 && std::string_view(argv[1]) == "in-place") {
        const std::string_view answer[] = {"answer-line", "a b"};
        int code = 0;
        std::printf("before\n");
        return jage::platform::run_in_place(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), answer, code) ? code : 1;
    }
    if (argc > 2 && std::string_view(argv[1]) == "answer-line") {
        char line[64] = {};
        if (std::fgets(line, sizeof line, stdin) == nullptr) return 2;
        std::printf("%s %u:%s", argv[2], jage::platform::current_process_id(), line);
        std::fflush(stdout);
        while (std::fgets(line, sizeof line, stdin) != nullptr) {}
        return 7;
    }
    if (argc > 1 && std::string_view(argv[1]) == "stderr-flood") {
        std::printf("input %s\n", std::fgetc(stdin) == EOF ? "ended" : "gave a byte");
        std::fflush(stdout);
        static char block[1024];
        for (char& c : block) c = 'e';
        for (int i = 0; i < 1024; ++i) std::fwrite(block, 1, sizeof block, stderr);
        std::fflush(stderr);
        std::printf("done\n");
        return jage::test::finish_child(0);
    }
    // last-words: buffered lines on stdout, flushed only right before main returns 1
    if (argc > 1 && std::string_view(argv[1]) == "last-words") {
        for (int i = 0; i < 64; ++i) std::printf("MISSING world/market/%02d: listed but missing\n", i);
        std::printf("64 saves checked, 64 refused\n");
        return jage::test::finish_child(1);
    }
    if (argc > 2 && std::string_view(argv[1]) == "run-state") {
        jage::platform::set_application_name(argv[2]);
        std::int64_t wall = 0;
        const bool ended = jage::platform::previous_run_ended_suspended(&wall);
        const bool again = jage::platform::previous_run_ended_suspended();
        const bool left = jage::platform::exists(jage::platform::join(jage::platform::persistent_data_path(), "run-state.json"));
        std::printf("%d %lld %d %d\n", ended ? 1 : 0, static_cast<long long>(wall / 1'000'000'000LL), again ? 1 : 0, left ? 1 : 0);
        return jage::test::finish_child(0);
    }
#if defined(__APPLE__)
    if (argc > 1 && std::string_view(argv[1]) == "niced-priorities") return niced_priorities();
#endif
    if (argc > 1 && std::string_view(argv[1]) == "stdio-bytes") {
        std::printf("workers %d\n", 4);
        std::fputs("0 0x00000000000000ff\n", stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
        std::fputs("err\n", stderr);
        return 0;
    }
    // operation-child <mode> [path] --progress: the child of the operations suite (succeed, fail, hold <target>, steps <marker>, commit <file>, hold-tree, orphan-pipe, ok-then-linger <file>, ok-then-exit-3)
    if (argc > 2 && std::string_view(argv[1]) == "operation-child") return operation_child(argc, argv);
    // raise-child <stop file> <parent pid>: the other process of window.another_processes_window_comes_to_the_front_when_the_caller_is_in_front
    if (argc > 3 && std::string_view(argv[1]) == "raise-child") return raise_child(argv[2], argv[3]);
#if defined(JAGE_TEST_SEND_QUIT)
    // quit-child <user | refuse | menu | alert | signal>: the window the quit tests send the quit Apple event to
    if (argc > 2 && std::string_view(argv[1]) == "quit-child") return quit_child(argv[2]);
    // open-docs-child: the window the open-documents test posts kAEOpenDocuments Apple events to
    if (argc > 1 && std::string_view(argv[1]) == "open-docs-child") return open_docs_child();
#endif
    // tied-starter <file> runs tied-server, which runs tied-player and ends by itself on SIGTERM; the player writes its pid into <file> and stays for a minute
    if (argc > 2 && std::string_view(argv[1]) == "tied-starter") {
        const std::string_view args[] = {"tied-server", argv[2]};
        jage::platform::ProcessResult r;
        return jage::platform::run_tied(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), args, r) ? r.exit_code : 1;
    }
    if (argc > 2 && std::string_view(argv[1]) == "tied-server") {
        jage::platform::end_with_starter();
        std::atomic<bool> stop{false};
        const jage::platform::TerminationStop on_termination(stop);
        const auto play = [](void* file) {
            const std::string_view args[] = {"tied-player", static_cast<const char*>(file)};
            jage::platform::ProcessResult r;
            (void)jage::platform::run_process(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), args, r);
        };
        jage::platform::ThreadHandle player;
        if (!jage::platform::start_thread_with_stack(jage::platform::ThreadKind::Service, std::size_t{256} << 10, play, argv[2], player)) return 1;
        jage::platform::detach_thread(player);
        for (int i = 0; i < 600 && !stop.load(); ++i) jage::platform::sleep_ns(100'000'000);
        return 0;
    }
    if (argc > 2 && std::string_view(argv[1]) == "tied-player") {
        if (!jage::platform::write_text(argv[2], std::to_string(jage::platform::current_process_id()) + "\n")) return 1;
        for (int i = 0; i < 600; ++i) jage::platform::sleep_ns(100'000'000);
        return 0;
    }
#if JAGE_OS_MACOS || (defined(__linux__) && !defined(__ANDROID__))
    if (argc == 2 && std::string_view(argv[1]) == "time-tied-tool") {
        const char* quick = jage::platform::exists("/usr/bin/true") ? "/usr/bin/true" : "/bin/true";
        std::vector<std::int64_t> times(200);
        for (auto& ns : times) {
            jage::platform::ProcessResult r;
            const auto start = jage::platform::monotonic_ns();
            if (!jage::platform::run_tied(jage::platform::ProgramClass::ProjectBuild, quick, {}, r) || r.exit_code != 0) return 1;
            ns = jage::platform::monotonic_ns() - start;
        }
        std::sort(times.begin(), times.end());
        std::printf("200 tied runs, median %lld ns\n", static_cast<long long>((times[99] + times[100]) / 2));
        return 0;
    }
#endif
    // waiting-parent <watched|plain|tool> <file>: the sleeping child writes its pid, one generation further down for a tool.
    if (argc > 3 && std::string_view(argv[1]) == "waiting-parent") {
        const bool tool = std::string_view(argv[2]) == "tool";
#if JAGE_OS_MACOS || (defined(__linux__) && !defined(__ANDROID__))
        if (tool) jage::platform::detail::tied_tool_started = [](std::uint32_t pid) {
            std::printf("%u\n", pid);
            std::fflush(stdout);
            char byte;
            while (::read(STDIN_FILENO, &byte, 1) < 0 && errno == EINTR) {}
            ::_exit(1);
        };
#endif
        const std::string_view args[] = {tool ? "tool-parent" : "pid-sleep-child", argv[3]};
        jage::platform::ProcessResult r;
        if (tool) return jage::platform::run_tied(jage::platform::ProgramClass::ProjectBuild, jage::platform::executable_path(), args, r) ? 0 : 1;
        if (std::string_view(argv[2]) != "watched") return jage::platform::run_process(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), args, r) ? 0 : 1;
        jage::platform::ProcessWatch watch;
        watch.progress_file = std::string(argv[3]) + ".progress";
        watch.stall_ms = 60000;
        return jage::platform::run_watched(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), args, watch, r) ? 0 : 1;
    }
    if (argc > 2 && std::string_view(argv[1]) == "tool-parent") {
        const std::string_view args[] = {"pid-sleep-child", argv[2], "ignore-term"};
        jage::platform::ProcessResult r;
        return jage::platform::run_process(jage::platform::ProgramClass::Engine, jage::platform::executable_path(), args, r) ? 0 : 1;
    }
    if (argc > 2 && std::string_view(argv[1]) == "pid-sleep-child") {
#if !defined(_WIN32)
        if (argc > 3 && std::string_view(argv[3]) == "ignore-term" && ::signal(SIGTERM, SIG_IGN) == SIG_ERR) return 1;
#endif
        if (!jage::platform::write_text(argv[2], std::to_string(jage::platform::current_process_id()))) return 1;
        for (int i = 0; i < 200; ++i) jage::platform::sleep_ns(100'000'000);
        return 0;
    }
    // told-child: tells the result 3 as its last step, then stands
    if (argc > 1 && std::string_view(argv[1]) == "told-child") {
        jage::platform::progress_step("works");
        jage::platform::progress_done(3);
        for (int i = 0; i < 600; ++i) jage::platform::sleep_ns(100'000'000);
        return 0;
    }
    // standing-child: one step, then its main thread and a worker stand, each in a function of its own
    if (argc > 1 && std::string_view(argv[1]) == "standing-child") {
        jage::platform::quiet_system_error_boxes(jage::platform::CrashReports::Off);
        return standing_child();
    }
    // sleep-child: 20 s, the grandchild of the operations suite
    if (argc > 1 && std::string_view(argv[1]) == "sleep-child") {
        for (int i = 0; i < 200; ++i) jage::platform::sleep_ns(100'000'000);
        return 0;
    }
    // operation-second <locks> <program>: a second owner in another process starts a hub operation and prints its refusal
    if (argc > 3 && std::string_view(argv[1]) == "operation-second") {
        jage::platform::Operations ops(argv[2]);
        std::string error;
        const jage::platform::OperationDesc desc{"Update hub 2", jage::platform::ProgramClass::Engine, argv[3], {"operation-child", "succeed"}, "hub"};
        const std::uint64_t id = ops.start(desc, error);
        std::printf("%s\n", id == 0 ? error.c_str() : "started");
        if (id != 0) { jage::platform::OperationState o; (void)ops.wait(id, 10000, o); }
        return jage::test::finish_child(id == 0 ? 0 : 1);
    }
    // folder-child <file>: writes its working folder there and ends with 7
    if (argc > 2 && std::string_view(argv[1]) == "folder-child") return jage::platform::write_text(argv[2], jage::platform::current_directory()) ? 7 : 1;
    if (argc > 1 && std::string_view(argv[1]) == "brief-sleep") {
        jage::platform::sleep_ns(30'000'000);
        return 0;
    }
    // process-temp [now]: this process's temp folder with a file in it, printed; the parent sees it gone after the exit, or after exit_now
    if (argc > 1 && std::string_view(argv[1]) == "process-temp") {
        const std::string dir = jage::platform::process_temp_directory();
        if (dir != jage::platform::process_temp_path() || !jage::platform::write_text(jage::platform::join(dir, "left.txt"), "x")) return 1;
        std::printf("%s\n", dir.c_str());
        std::fflush(stdout);
        if (argc > 2) jage::platform::exit_now(0);
        return 0;
    }
    // speech-exit: an utterance open when main returns; the process-level teardown joins the speech thread before the statics end
    if (argc > 1 && std::string_view(argv[1]) == "speech-exit") {
        namespace sp = jage::platform::speech;
        sp::select(sp::Backend::Null);
        sp::null_backend::Config c;
        c.mode = sp::null_backend::Mode::Stepped;
        sp::null_backend::configure(c);
        sp::Utterance u;
        u.text = "eins zwei";
        return sp::speak(u) == sp::Status::Ok && sp::null_backend::step() ? 0 : 1;
    }
    // crash-child <mode> <record>: the native crash capture's child (test_crash.cpp)
    if (argc > 3 && std::string_view(argv[1]) == "crash-child") return crash_child(argv[2], argv[3]);
    // crash-report-child <mode> <folder>: the same for the report (test_crash_report.cpp)
    if (argc > 3 && std::string_view(argv[1]) == "crash-report-child") return crash_report_child(argv[2], argv[3]);
    // log-child <mode> <folder>: a process whose log's disk is slow, and its end (test_log_file.cpp)
    if (argc > 3 && std::string_view(argv[1]) == "log-child") return log_child(argv[2], argv[3]);
#if defined(_WIN32)
    if (argc > 3 && std::string_view(argv[1]) == "start-named") return start_named(argc, argv);
#endif
    // stl-child <type> <index>: reads one element (test_stl_checks.cpp)
    if (argc > 3 && std::string_view(argv[1]) == "stl-child") return stl_child(argv[2], argv[3]);
    if (argc > 1 && std::string_view(argv[1]) == "late-worker") return late_worker_child();
    if (argc > 3 && std::string_view(argv[1]) == "exit-now") return exit_now_child(argv[2], argv[3]);
#if !defined(_WIN32)
    // signal-exec <program> [args]: execs the program with SIGUSR1 at the default action but SA_SIGINFO set, as a Go parent leaves it
    if (argc > 2 && std::string_view(argv[1]) == "signal-exec") {
        struct sigaction leftover{};
        leftover.sa_handler = SIG_DFL;
        leftover.sa_flags = SA_SIGINFO;
        sigemptyset(&leftover.sa_mask);
        if (::sigaction(SIGUSR1, &leftover, nullptr) != 0) return 126;
        ::execv(argv[2], argv + 2);
        return 127;
    }
#endif
    return jage::test::run(argc, argv);
}
