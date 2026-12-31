#include "jage/platform/termination.hpp"
#include "jage/core/platform_lacks.hpp"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#endif
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
#include <csignal>
#if !defined(_WIN32)
#include <signal.h>
#endif
#endif

#include "jage/core/apple_system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/log_file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {
std::atomic<std::uint32_t> g_requests{0};
std::atomic<std::uint32_t> g_signals{0};  // the signals since the first install: the second one takes the previous handling
std::atomic<bool> g_finished{false};
std::atomic<int> g_wait_ms{5000};
std::mutex g_mutex;
int g_depth = 0;
std::atomic<SessionEndHandler> g_session_handler{nullptr};
std::atomic<std::atomic<bool>*> g_stop{nullptr};  // the flag of the live TerminationStop
static_assert(std::atomic<std::atomic<bool>*>::is_always_lock_free && std::atomic<bool>::is_always_lock_free, "a signal handler stores them");

void count_request() noexcept {
    g_requests.fetch_add(1, std::memory_order_relaxed);
    if (std::atomic<bool>* stop = g_stop.load(std::memory_order_acquire); stop != nullptr) stop->store(true, std::memory_order_release);
}
std::atomic<void*> g_session_user{nullptr};

#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
using Handler = void (*)(int);
std::atomic<Handler> g_previous_term{SIG_DFL}, g_previous_int{SIG_DFL};

void on_signal(int sig) {
    count_request();
    if (g_signals.fetch_add(1, std::memory_order_relaxed) == 0) {
#if defined(_WIN32)
        (void)std::signal(sig, &on_signal);  // the C runtime puts the default back before it calls a handler
#endif
        return;
    }
    finish_logs();
    const Handler previous = (sig == SIGINT ? g_previous_int : g_previous_term).load(std::memory_order_relaxed);
    (void)std::signal(sig, previous);
    (void)std::raise(sig);
}
#endif

#if defined(_WIN32)
BOOL WINAPI on_console_event(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
            count_request();
            if (g_signals.fetch_add(1, std::memory_order_relaxed) == 0) return TRUE;
            finish_logs();
            return FALSE;
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT: {
            // the system ends the process when this returns or after its own limit
            count_request();
            for (int waited = 0; waited < g_wait_ms.load(std::memory_order_relaxed) && !g_finished.load(std::memory_order_acquire); waited += 10) sleep_ns(10'000'000);
            finish_logs();
            return TRUE;
        }
        default: return FALSE;
    }
}
#endif
}  // namespace

void install_termination_handler() {
    const std::lock_guard lock(g_mutex);
    g_finished.store(false, std::memory_order_release);  // a nested install holds for its own host too
    if (g_depth++ != 0) return;
    g_signals.store(0, std::memory_order_relaxed);
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
    const Handler term = std::signal(SIGTERM, &on_signal);
    const Handler interrupt = std::signal(SIGINT, &on_signal);
    g_previous_term.store(term == SIG_ERR ? SIG_DFL : term, std::memory_order_relaxed);
    g_previous_int.store(interrupt == SIG_ERR ? SIG_DFL : interrupt, std::memory_order_relaxed);
#endif
#if defined(_WIN32)
    (void)::SetConsoleCtrlHandler(&on_console_event, TRUE);
#endif
}

void restore_termination_handler() {
    const std::lock_guard lock(g_mutex);
    if (g_depth == 0 || --g_depth != 0) return;
#if !defined(JAGE_PLATFORM_LACKS_SIGNALS)
    (void)std::signal(SIGTERM, g_previous_term.load(std::memory_order_relaxed));
    (void)std::signal(SIGINT, g_previous_int.load(std::memory_order_relaxed));
#endif
#if defined(_WIN32)
    (void)::SetConsoleCtrlHandler(&on_console_event, FALSE);
#endif
}

bool termination_signals_available() noexcept {
#if defined(JAGE_PLATFORM_LACKS_SIGNALS)
    return false;
#else
    return true;
#endif
}

std::uint32_t termination_count() noexcept { return g_requests.load(std::memory_order_relaxed); }
void request_termination() noexcept { count_request(); }
void finish_termination() noexcept { g_finished.store(true, std::memory_order_release); }
bool termination_finished() noexcept { return g_finished.load(std::memory_order_acquire); }
void set_termination_wait_ms(int milliseconds) noexcept { g_wait_ms.store(milliseconds < 0 ? 0 : milliseconds, std::memory_order_relaxed); }
int termination_wait_ms() noexcept { return g_wait_ms.load(std::memory_order_relaxed); }

TerminationStop::TerminationStop(std::atomic<bool>& stop) {
    previous_ = g_stop.exchange(&stop, std::memory_order_acq_rel);
    install_termination_handler();
}

TerminationStop::~TerminationStop() {
    g_stop.store(previous_, std::memory_order_release);
    finish_termination();
    restore_termination_handler();
}

NextTerminationEnds::NextTerminationEnds() noexcept {
    std::uint32_t none = 0;
    first_ = g_signals.compare_exchange_strong(none, 1, std::memory_order_relaxed);
}

NextTerminationEnds::~NextTerminationEnds() {
    std::uint32_t own = 1;
    if (first_) (void)g_signals.compare_exchange_strong(own, 0, std::memory_order_relaxed);
}

void set_session_end_handler(SessionEndHandler handler, void* user) noexcept {
    g_session_user.store(user, std::memory_order_release);
    g_session_handler.store(handler, std::memory_order_release);
}

void announce_session_end() {
    if (const SessionEndHandler handler = g_session_handler.load(std::memory_order_acquire); handler != nullptr) {
        handler(g_session_user.load(std::memory_order_acquire));
        return;
    }
    Event e;
    e.type = EventType::Quit;
    e.session_end = true;
    backend::queue_event(e);
}

bool quit_reason_ends_session(std::uint32_t reason) noexcept {
    constexpr auto code = [](char a, char b, char c, char d) { return (static_cast<std::uint32_t>(static_cast<unsigned char>(a)) << 24) | (static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 16) | (static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 8) | static_cast<unsigned char>(d); };
    return reason == code('s', 'h', 'u', 't') || reason == code('r', 'e', 's', 't') || reason == code('r', 'l', 'g', 'o');
}

int reset_inherited_signal_dispositions() {
    int reset = 0;
#if !defined(_WIN32) && !defined(JAGE_PLATFORM_LACKS_SIGNALS) && defined(SA_SIGINFO)
    for (const auto& [sig, name] : {std::pair{SIGUSR1, "SIGUSR1"}, std::pair{SIGUSR2, "SIGUSR2"}}) {
        struct sigaction now{};
        if (::sigaction(sig, nullptr, &now) != 0 || (now.sa_handler != SIG_DFL && now.sa_handler != SIG_IGN) || (now.sa_flags & SA_SIGINFO) == 0) continue;
        struct sigaction clean{};
        clean.sa_handler = now.sa_handler;
        sigemptyset(&clean.sa_mask);
        if (::sigaction(sig, &clean, nullptr) != 0) continue;
        ++reset;
        char flags[16];
        (void)std::snprintf(flags, sizeof flags, "0x%x", static_cast<unsigned>(now.sa_flags));
        core::emit(core::Severity::Info, "platform", std::string(name) + " came with the " + (now.sa_handler == SIG_IGN ? "ignore" : "default") + " action and flags " + flags +
                                                         " from the parent: reset to flags 0 before a .NET runtime saves it");
    }
#endif
    return reset;
}

#if !JAGE_OS_MACOS
bool refuse_quit() noexcept { return false; }
#endif

}  // namespace jage::platform
