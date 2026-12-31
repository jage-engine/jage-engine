#include "jage/platform/log_file.hpp"

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <utility>

#include "jage/core/platform_lacks.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif !defined(JAGE_PLATFORM_LACKS_SIGNALS)
#include <unistd.h>

#include <cerrno>
#include <ctime>
#endif
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#define JAGE_SANITIZER_ENDS 1
#endif
#endif
#if defined(JAGE_SANITIZER_ENDS)
#include <sanitizer/common_interface_defs.h>
#endif

#include "jage/core/profiler.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

constexpr std::int64_t kForever = std::numeric_limits<std::int64_t>::max();
constexpr std::size_t kWriteBytes = std::size_t{64} << 10;  // what one system call takes at most; a longer line goes alone

// its text stands behind it
struct Line {
    Line* next = nullptr;
    std::size_t size = 0;
    [[nodiscard]] char* text() noexcept { return reinterpret_cast<char*>(this + 1); }
};

enum class Turn { None, Taken, Own };  // Own: a signal interrupted this thread's own write

}  // namespace

// Never freed: a handler or a late thread may still look at it. A closed one serves the next log.
struct LogFile::State {
    State* next = nullptr;
    std::atomic<bool> open{false};
    std::atomic<Line*> waiting{nullptr};     // newest first
    std::atomic<std::uint64_t> writer{0};    // the thread whose turn it is to write, 0 for none
    std::atomic<std::uint32_t> asking{0};    // threads that want the turn from the log's own
    std::atomic<std::uint32_t> wakes{0};
    std::atomic<std::uint64_t> unkept{0};    // lines without memory for them
    std::atomic<bool> stop{false};
    bool threaded = false;
    ThreadHandle thread;
    std::uint32_t process = 0;
    // held by the turn
    AppendFile file;
    std::string path;
    Line* taken = nullptr;  // oldest first
    Line* spent = nullptr;  // written, freed outside the turn and never by a handler
    std::uint64_t missing = 0;
    bool torn = false;      // the refused write left a piece of a line
    char bytes[kWriteBytes];
};

namespace {

using State = LogFile::State;

// a tenth of a millisecond, without what sleep_ns keeps per thread: a handler naps too
void nap() noexcept {
#if defined(_WIN32)
    ::Sleep(1);
#elif !defined(JAGE_PLATFORM_LACKS_SIGNALS)
    const timespec time{0, 100'000};
    (void)::nanosleep(&time, nullptr);
#else
    sleep_ns(100'000);
#endif
}

std::atomic<State*> g_states{nullptr};
std::atomic<bool> g_ending{false};
std::mutex& gate() {
    static auto* m = new std::mutex();
    return *m;
}

// How much of the bytes the file took.
std::size_t put(State& s, const char* bytes, std::size_t size) noexcept {
#if defined(_WIN32)
    std::size_t done = 0;
    while (done < size) {
        DWORD n = 0;
        const std::size_t left = size - done;
        const DWORD part = static_cast<DWORD>(left < (std::size_t{1} << 30) ? left : std::size_t{1} << 30);
        if (::WriteFile(reinterpret_cast<HANDLE>(s.file.native()), bytes + done, part, &n, nullptr) == 0 || n == 0) break;
        done += n;
    }
    return done;
#elif !defined(JAGE_PLATFORM_LACKS_SIGNALS)
    std::size_t done = 0;
    while (done < size) {
        const ssize_t n = ::write(static_cast<int>(s.file.native()), bytes + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<std::size_t>(n);
    }
    return done;
#else
    return s.file.write(std::string_view(bytes, size)) ? size : 0;
#endif
}

// "[warning] log: 12 lines are missing here, the file took none of them"
bool tell_missing(State& s) noexcept {
    s.missing += s.unkept.exchange(0, std::memory_order_relaxed);
    if (s.missing == 0) return true;
    char text[128];
    std::size_t n = 0;
    const auto say = [&](std::string_view part) { std::memcpy(text + n, part.data(), part.size()); n += part.size(); };
    if (s.torn) text[n++] = '\n';
    say("[warning] log: ");
    char digits[20];
    std::size_t at = sizeof digits;
    for (std::uint64_t v = s.missing; at == sizeof digits || v != 0; v /= 10) digits[--at] = static_cast<char>('0' + v % 10);
    say(std::string_view(digits + at, sizeof digits - at));
    say(s.missing == 1 ? " line is missing here, the file did not take it\n" : " lines are missing here, the file took none of them\n");
    if (put(s, text, n) != n) return false;
    s.missing = 0;
    s.torn = false;
    return true;
}

// Everything that waits, oldest first, in writes of whole lines. The turn is held.
void write_waiting(State& s) noexcept {
    for (;;) {
        Line* oldest = nullptr;
        for (Line* newest = s.waiting.exchange(nullptr, std::memory_order_acquire); newest != nullptr;) {
            Line* const older = newest->next;
            newest->next = oldest;
            oldest = newest;
            newest = older;
        }
        if (s.taken == nullptr) {
            s.taken = oldest;
        } else {
            Line* last = s.taken;
            while (last->next != nullptr) last = last->next;
            last->next = oldest;
        }
        if (s.taken == nullptr) return;
        while (s.taken != nullptr) {
            std::size_t size = 0;
            std::uint64_t lines = 0;
            Line *end = s.taken, *last = nullptr;
            for (; end != nullptr && size + end->size <= sizeof s.bytes; last = end, end = end->next, ++lines) {
                std::memcpy(s.bytes + size, end->text(), end->size);
                size += end->size;
            }
            const char* bytes = s.bytes;
            if (last == nullptr) {
                last = end;
                bytes = end->text();
                size = end->size;
                end = end->next;
                lines = 1;
            }
            const bool told = tell_missing(s);
            const std::size_t took = told ? put(s, bytes, size) : 0;
            if (took != size) {
                s.missing += lines;
                s.torn = s.torn || took != 0;
            }
            Line* const first = s.taken;
            s.taken = end;
            last->next = s.spent;
            s.spent = first;
        }
    }
}

Turn take_turn(State& s, std::int64_t bound_ns) noexcept {
    const std::uint64_t self = current_thread_id();
    if (s.writer.load(std::memory_order_relaxed) == self) return Turn::Own;
    const std::int64_t start = monotonic_ns();
    s.asking.fetch_add(1, std::memory_order_acq_rel);
    Turn turn = Turn::Taken;
    for (std::uint64_t none = 0; !s.writer.compare_exchange_strong(none, self, std::memory_order_acquire, std::memory_order_relaxed); none = 0) {
        if (monotonic_ns() - start >= bound_ns) { turn = Turn::None; break; }
        nap();
    }
    s.asking.fetch_sub(1, std::memory_order_acq_rel);
    return turn;
}

void free_lines(Line* l) noexcept {
    while (l != nullptr) {
        Line* const next = l->next;
        std::free(l);
        l = next;
    }
}

// `frees`: not in a handler, which may stand in the middle of the heap's own work.
bool finish(State& s, std::int64_t bound_ns, bool frees) noexcept {
    const Turn turn = take_turn(s, bound_ns);
    if (turn == Turn::None) return false;
    if (s.open.load(std::memory_order_relaxed)) write_waiting(s);
    Line* const spent = frees ? s.spent : nullptr;
    if (frees) s.spent = nullptr;
    if (turn == Turn::Taken) s.writer.store(0, std::memory_order_release);
    free_lines(spent);
    return true;
}

void write_lines(void* state) {
    State& s = *static_cast<State*>(state);
    set_current_thread_name("jage-log");
    const std::uint64_t self = current_thread_id();
    for (;;) {
        const std::uint32_t seen = s.wakes.load(std::memory_order_acquire);
        if (s.waiting.load(std::memory_order_acquire) == nullptr) {
            if (s.stop.load(std::memory_order_acquire)) return;
            s.wakes.wait(seen, std::memory_order_acquire);
            continue;
        }
        std::uint64_t none = 0;
        if (s.asking.load(std::memory_order_acquire) != 0 || !s.writer.compare_exchange_strong(none, self, std::memory_order_acquire, std::memory_order_relaxed)) {
            nap();
            continue;
        }
        {
            JAGE_PROFILE_ZONE("log.write", "platform");
            detail::append_pause(s.path);
            write_waiting(s);
        }
        Line* const spent = std::exchange(s.spent, nullptr);
        s.writer.store(0, std::memory_order_release);
        free_lines(spent);
    }
}

void wake(State& s) noexcept {
    s.wakes.fetch_add(1, std::memory_order_release);
    s.wakes.notify_one();
}

void stop_thread(State& s) noexcept {
    s.stop.store(true, std::memory_order_release);
    wake(s);
    join_thread(s.thread);
}

// exit_now: the threads go on until the process is gone, so a late line is written by who adds it.
void end_now() noexcept {
    g_ending.store(true, std::memory_order_release);
    finish_logs();
}

// The C runtime's exit: no thread of the engine runs on beside the static objects' end.
void end_logs() noexcept {
    g_ending.store(true, std::memory_order_release);
    const std::lock_guard lock(gate());
    for (State* s = g_states.load(std::memory_order_acquire); s != nullptr; s = s->next)
        if (s->open.load(std::memory_order_acquire) && s->process == current_process_id()) stop_thread(*s);
    finish_logs();
}

void watch_ends() {
    static const bool once = [] {
        add_exit_cleanup(&end_now);
#if defined(JAGE_SANITIZER_ENDS)
        __sanitizer_set_death_callback([] { finish_logs(); });
#endif
        return std::atexit(&end_logs) == 0;
    }();
    (void)once;
}

}  // namespace

LogFile::~LogFile() { close(); }

bool LogFile::open(std::string_view path) {
    close();
    const std::lock_guard lock(gate());
    State* s = g_states.load(std::memory_order_acquire);
    while (s != nullptr && s->open.load(std::memory_order_acquire)) s = s->next;
    if (s == nullptr) {
        s = new State();
        s->next = g_states.load(std::memory_order_relaxed);
        g_states.store(s, std::memory_order_release);
    }
    if (!s->file.open(path)) return false;
    watch_ends();
    const bool first = !detail::logs_open();
    s->path = std::string(path);
    s->missing = 0;
    s->torn = false;
    s->process = current_process_id();
    s->stop.store(false, std::memory_order_relaxed);
    s->open.store(true, std::memory_order_release);
    s->threaded = start_thread_with_stack(ThreadKind::Service, std::size_t{256} << 10, &write_lines, s, s->thread);
    if (first) detail::crash_watch_logs(true);
    state_ = s;
    return true;
}

void LogFile::add(std::string_view line) noexcept {
    State* const s = state_;
    if (s == nullptr || line.empty()) return;
    auto* const memory = static_cast<char*>(std::malloc(sizeof(Line) + line.size()));
    if (memory == nullptr) {
        s->unkept.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Line* const l = new (memory) Line{nullptr, line.size()};
    std::memcpy(l->text(), line.data(), line.size());
    Line* before = s->waiting.load(std::memory_order_relaxed);
    do l->next = before;
    while (!s->waiting.compare_exchange_weak(before, l, std::memory_order_release, std::memory_order_relaxed));
    if (!s->threaded || g_ending.load(std::memory_order_acquire)) {
        detail::append_pause(s->path);
        (void)platform::finish(*s, s->threaded ? kLogEndNs : kForever, true);
    } else if (before == nullptr) wake(*s);
}

bool LogFile::finish(std::int64_t bound_ns) noexcept { return state_ == nullptr || platform::finish(*state_, bound_ns, true); }

void LogFile::close() noexcept {
    State* const s = std::exchange(state_, nullptr);
    if (s == nullptr) return;
    const std::lock_guard lock(gate());
    stop_thread(*s);
    if (const Turn turn = take_turn(*s, kForever); turn != Turn::None) {
        write_waiting(*s);
        (void)tell_missing(*s);
        s->file.close();
        free_lines(std::exchange(s->spent, nullptr));
        s->open.store(false, std::memory_order_release);
        s->writer.store(0, std::memory_order_release);
    }
    if (!detail::logs_open()) detail::crash_watch_logs(false);
}

void finish_logs(std::int64_t bound_ns) noexcept {
    for (State* s = g_states.load(std::memory_order_acquire); s != nullptr; s = s->next)
        // a child between fork and exec has a copy of the lines, not the thread
        if (s->open.load(std::memory_order_acquire) && s->process == current_process_id()) (void)finish(*s, bound_ns, false);
}

bool detail::logs_open() noexcept {
    for (State* s = g_states.load(std::memory_order_acquire); s != nullptr; s = s->next)
        if (s->open.load(std::memory_order_acquire)) return true;
    return false;
}

}  // namespace jage::platform
