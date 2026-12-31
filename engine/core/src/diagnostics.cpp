#include "jage/core/cpu_relax.hpp"
#include "jage/core/diagnostics.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "jage/core/recent_lines.hpp"

namespace jage::core {
namespace {

void default_sink(const Diagnostic& d, void*) {
    // The default sink exists so that a Fatal diagnostic is never lost even without a host:
    // it is the one case where a raw stderr write is right, because the process is about to end.
    if (d.severity == Severity::Fatal) {
        std::fprintf(stderr, "[jage:%.*s] fatal: %.*s (%s:%u)\n",
                     static_cast<int>(d.subsystem.size()), d.subsystem.data(),
                     static_cast<int>(d.message.size()), d.message.data(),
                     d.where.file_name(), d.where.line());
        std::fflush(stderr);
    }
}

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4324)  // the cache-line alignment pads the installations on purpose
#endif
// A sink or the listener with its user as one installation; the calls inside it count in `active`.
struct alignas(64) Installed {
    std::atomic<std::int64_t> active{0};
    DiagnosticSink sink = &default_sink;
    DiagnosticListener listener = nullptr;
    void* user = nullptr;
    void* context = nullptr;
};
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif
// two installations each for the sink and the listener, one of them in force
constinit Installed g_installed[4];
alignas(64) constinit std::atomic<Installed*> g_current{&g_installed[0]};
alignas(64) constinit std::atomic<Installed*> g_listening{&g_installed[2]};
std::atomic<bool> g_installing{false};
std::atomic<std::uint64_t> g_counts[5]{};
std::atomic<std::uint64_t> g_short_pushes{0};
std::atomic<std::uint64_t> g_errors_emitted{0};
constinit thread_local ThreadErrorScope* t_error_scope = nullptr;
constinit thread_local std::int64_t t_inside[4] = {0, 0, 0, 0};  // this thread's calls in progress per installation

std::size_t slot(const Installed* s) noexcept { return static_cast<std::size_t>(s - g_installed); }

// a waiter looks again for some microseconds, then sleeps: a sink that writes to a slow disk must not keep a core busy
void back_off(std::uint32_t& rounds) noexcept {
    if (rounds < 64) {
        ++rounds;
        for (int i = 0; i < 64; ++i) cpu_relax();
    } else {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

// the installation in force, counted as in use until leave(): an installer that replaces it waits for that
Installed* enter(std::atomic<Installed*>& current) noexcept {
    Installed* s = current.load(std::memory_order_seq_cst);
    for (;;) {
        s->active.fetch_add(1, std::memory_order_seq_cst);
        Installed* now = current.load(std::memory_order_seq_cst);
        if (now == s) break;
        s->active.fetch_sub(1, std::memory_order_release);
        s = now;
    }
    ++t_inside[slot(s)];
    return s;
}
void leave(Installed* s) noexcept {
    --t_inside[slot(s)];
    s->active.fetch_sub(1, std::memory_order_release);
}

struct InstallLock {
    InstallLock() noexcept {
        std::uint32_t rounds = 0;
        while (g_installing.exchange(true, std::memory_order_acquire)) back_off(rounds);
    }
    ~InstallLock() { g_installing.store(false, std::memory_order_release); }
    InstallLock(const InstallLock&) = delete;
    InstallLock& operator=(const InstallLock&) = delete;
};

// publishes the other installation of `current` filled by `fill`; the old one's calls in progress on other threads end before it returns
template <typename Fill> void install(std::atomic<Installed*>& current, Fill fill) noexcept {
    const InstallLock lock;
    Installed* old = current.load(std::memory_order_acquire);
    const std::size_t first = slot(old) & ~std::size_t{1};
    Installed* next = &g_installed[first + (slot(old) == first ? 1 : 0)];
    fill(*next);
    current.store(next, std::memory_order_seq_cst);
    const std::int64_t own = t_inside[slot(old)];
    std::uint32_t rounds = 0;
    while (old->active.load(std::memory_order_seq_cst) != own) back_off(rounds);
}

}  // namespace

void replace_diagnostic_sink(DiagnosticSink sink, void* user) noexcept {
    install(g_current, [&](Installed& i) { i.sink = sink != nullptr ? sink : &default_sink; i.user = user; });
}

void set_diagnostic_sink(DiagnosticSink sink, void* user) noexcept {
    replace_diagnostic_sink(sink, user);
    for (auto& c : g_counts) c.store(0, std::memory_order_relaxed);
}

void set_diagnostic_listener(DiagnosticListener listener, void* user, void* context) noexcept {
    install(g_listening, [&](Installed& i) { i.listener = listener; i.user = user; i.context = context; });
}

DiagnosticSink diagnostic_sink(void** user) noexcept {
    Installed* s = enter(g_current);
    if (user != nullptr) *user = s->user;
    const DiagnosticSink sink = s->sink;
    leave(s);
    return sink;
}

void emit(Severity severity, std::string_view subsystem, std::string_view message,
          std::source_location where) noexcept {
    g_counts[static_cast<std::size_t>(severity)].fetch_add(1, std::memory_order_relaxed);
    if (subsystem == "rhi" && message.starts_with(kShortPushPrefix)) g_short_pushes.fetch_add(1, std::memory_order_relaxed);
    if (severity >= Severity::Error) g_errors_emitted.fetch_add(1, std::memory_order_relaxed);
    if (ThreadErrorScope* s = t_error_scope; s != nullptr && severity >= Severity::Error) s->record(subsystem, message);
    // before the sink: a sink that faults still leaves the line in the crash record
    detail::keep_line(severity, subsystem, message, where.file_name());
    const Diagnostic d{severity, subsystem, message, where};
    Installed* s = enter(g_current);
    s->sink(d, s->user);
    leave(s);
    Installed* l = enter(g_listening);
    if (l->listener != nullptr) l->listener(d, l->user, l->context);
    leave(l);
    if (severity == Severity::Fatal) std::abort();
}

std::uint64_t short_pushes() noexcept { return g_short_pushes.load(std::memory_order_relaxed); }
std::uint64_t errors_emitted() noexcept { return g_errors_emitted.load(std::memory_order_relaxed); }

bool valid_utf8(std::string_view s) noexcept {
    for (std::size_t i = 0; i < s.size();) {
        const auto b = static_cast<unsigned char>(s[i]);
        const std::size_t n = b < 0x80 ? 1 : (b >> 5) == 0x6 ? 2 : (b >> 4) == 0xE ? 3 : (b >> 3) == 0x1E ? 4 : 0;
        if (n == 0 || i + n > s.size()) return false;
        std::uint32_t cp = n == 1 ? b : n == 2 ? (b & 0x1Fu) : n == 3 ? (b & 0x0Fu) : (b & 0x07u);
        for (std::size_t k = 1; k < n; ++k) {
            const auto c = static_cast<unsigned char>(s[i + k]);
            if ((c >> 6) != 0x2) return false;
            cp = (cp << 6) | (c & 0x3Fu);
        }
        if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += n;
    }
    return true;
}

std::size_t utf8_prefix(std::string_view text, std::size_t limit) noexcept {
    if (text.size() <= limit) return text.size();
    std::size_t n = limit;
    // back over continuation bytes to the lead byte, which is not kept
    while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0u) == 0x80u) --n;
    return n;
}

void ThreadErrorScope::record(std::string_view subsystem, std::string_view message) noexcept {
    bool expected = false;
    if (first_taken_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        first_size_ = utf8_prefix(message, sizeof first_);
        if (first_size_ != 0) std::memcpy(first_, message.data(), first_size_);
        subsystem_size_ = utf8_prefix(subsystem, sizeof subsystem_);
        if (subsystem_size_ != 0) std::memcpy(subsystem_, subsystem.data(), subsystem_size_);
        first_ready_.store(true, std::memory_order_release);
    }
    errors_.fetch_add(1, std::memory_order_acq_rel);
}

ThreadErrorScope::ThreadErrorScope() noexcept : previous_(t_error_scope) { t_error_scope = this; }
ThreadErrorScope::~ThreadErrorScope() { t_error_scope = previous_; }

ErrorScopeBinding::ErrorScopeBinding(ThreadErrorScope* scope) noexcept : previous_(t_error_scope) { t_error_scope = scope; }
ErrorScopeBinding::~ErrorScopeBinding() { t_error_scope = previous_; }

DiagnosticCounts diagnostic_counts() noexcept {
    return DiagnosticCounts{
        g_counts[0].load(std::memory_order_relaxed), g_counts[1].load(std::memory_order_relaxed),
        g_counts[2].load(std::memory_order_relaxed), g_counts[3].load(std::memory_order_relaxed),
        g_counts[4].load(std::memory_order_relaxed)};
}

}  // namespace jage::core
