#pragma once
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/concat.hpp"

namespace jage::core {

// Profiler zones in lock-free per-thread rings, captured for the editor panel and CI (manual 02).
using Nanoseconds = std::int64_t;

constexpr std::uint32_t kNoWorker = ~0u;  // Zone::worker of a zone that no job worker recorded

struct Zone {
    std::string_view name;
    std::string_view subsystem;
    Nanoseconds start;  // monotonic clock, nanoseconds since the first profiler use in this process
    Nanoseconds end;
    std::uint32_t thread;
    std::uint32_t depth;
    std::uint64_t frame;
    std::uint64_t id;          // the job's id, 0 for a zone that is not a job
    std::uint64_t signal;      // the id of the counter the job signals when it finishes, 0 for none
    std::uint64_t dependency;  // the id of the counter the job waited for, 0 for none; the jobs that signal it are what this one depends on
    std::uint32_t worker;      // the job system's worker index, kNoWorker outside a worker
};

[[nodiscard]] Nanoseconds now() noexcept;

void begin_zone(std::string_view name, std::string_view subsystem, std::uint64_t id = 0, std::uint64_t signal = 0, std::uint64_t dependency = 0, std::uint32_t worker = kNoWorker) noexcept;
void end_zone() noexcept;
void prepare_thread() noexcept;  // makes the calling thread's ring now, so its first zone neither allocates nor locks (audio threads)
// Allocated on a control thread, bound only by serial callbacks from an externally owned real-time thread.
class PreparedThread {
public:
    PreparedThread();
    ~PreparedThread();  // no callback runs any more
    PreparedThread(const PreparedThread&) = delete;
    PreparedThread& operator=(const PreparedThread&) = delete;
private:
    void* ring_;
    friend class PreparedThreadScope;
};
class PreparedThreadScope {
public:
    explicit PreparedThreadScope(const PreparedThread& thread) noexcept;
    ~PreparedThreadScope();
    PreparedThreadScope(const PreparedThreadScope&) = delete;
    PreparedThreadScope& operator=(const PreparedThreadScope&) = delete;
private:
    void* previous_;
};
void mark_frame() noexcept;  // called once per frame by the frame driver; increments the frame counter
// A zone measured after the fact (a GC pause the managed runtime reports, chapter 22).
void record_zone(std::string_view name, std::string_view subsystem, Nanoseconds start, Nanoseconds end) noexcept;
// Gives the innermost open zone of this thread its name once it is known: only one called `was`, else false. `name` lives as long as the process.
bool name_zone(std::string_view was, std::string_view name) noexcept;
[[nodiscard]] std::uint64_t current_frame() noexcept;

// RAII zone. JAGE_PROFILE_ZONE("name", "subsystem") in any scope.
class ScopedZone {
public:
    ScopedZone(std::string_view name, std::string_view subsystem, std::uint64_t id = 0, std::uint64_t signal = 0, std::uint64_t dependency = 0, std::uint32_t worker = kNoWorker) noexcept { begin_zone(name, subsystem, id, signal, dependency, worker); }
    ~ScopedZone() { end_zone(); }
    ScopedZone(const ScopedZone&) = delete;
    ScopedZone& operator=(const ScopedZone&) = delete;
};

// Consecutive sibling zones in one scope: next() ends the current zone and begins the following, the destructor ends the last.
class ZoneSequence {
public:
    ZoneSequence(std::string_view name, std::string_view subsystem) noexcept : subsystem_(subsystem) { begin_zone(name, subsystem_); }
    void next(std::string_view name) noexcept { end_zone(); begin_zone(name, subsystem_); }
    ~ZoneSequence() { end_zone(); }
    ZoneSequence(const ZoneSequence&) = delete;
    ZoneSequence& operator=(const ZoneSequence&) = delete;
private:
    std::string_view subsystem_;
};

// A capture copies the completed zones of every thread, in recording order per thread.
// Zones older than the ring buffer's capacity are gone; the capacity is per thread. Threads may record meanwhile (manual 02).
constexpr std::size_t kZonesPerThread = 4096;

// Per-frame counters beside the zones (managed bytes per system, GC collections, chapter 22).
struct CounterSample {
    std::string_view name;
    std::string_view subsystem;
    std::int64_t value;
    std::uint64_t frame;
    std::uint32_t thread;
};
constexpr std::size_t kCountersPerThread = 4096;
void counter(std::string_view name, std::string_view subsystem, std::int64_t value) noexcept;

struct Capture {
    std::span<const Zone> zones;  // valid until the next capture() call on the same thread
    std::uint64_t frame;
    std::uint32_t threads;
    std::span<const CounterSample> counters{};  // same lifetime as zones
    std::uint64_t zones_complete_from = 0;  // earlier frames may lack zones lost before or during the copy
};

[[nodiscard]] Capture capture();
// The newest sample of a name, read in place in every thread's ring (ProfilerRecorder reads it each frame): a counter's
// value or a zone's duration, -1 without one; threads may record meanwhile. A capture() per read cost a game 7% of its main thread.
[[nodiscard]] std::int64_t latest_value(std::string_view name, bool counter);
// One capture line, the format of `jage profile`: thread depth frame subsystem name start end worker id signal dependency (no newline).
[[nodiscard]] std::string format_zone(const Zone& z);
// Only zones closed on the calling thread since the cursor, with thread time where a ZoneCpuScope measured it.
[[nodiscard]] std::uint64_t thread_zone_cursor() noexcept;
void thread_zones(std::uint64_t cursor, std::vector<Zone>& out);
void reset() noexcept;  // forgets every thread's recorded zones and counters and the frame counter (tests, play start); safe while threads record

// Consumers (manual 02, "Consumers"): the profiler records while one is attached and always in a development process (the default); a built
// player without the development mark sets profiler_always(false) and allocates no ring until a consumer attaches.
void profiler_attach() noexcept;
void profiler_detach() noexcept;
[[nodiscard]] std::uint32_t profiler_consumers() noexcept;  // attached consumers; GPU timestamps run for a frame only while this is not 0
void set_profiler_always(bool always) noexcept;             // true (the default): record also without a consumer
[[nodiscard]] bool profiler_always() noexcept;
[[nodiscard]] bool profiler_recording() noexcept;           // a consumer is attached, or the profiler records always
[[nodiscard]] std::size_t profiler_ring_bytes() noexcept;   // the memory of every thread ring allocated so far

// RAII attachment: the profiler records, and the GPU times are taken, while one lives.
class ProfilerConsumer {
public:
    ProfilerConsumer() noexcept { profiler_attach(); }
    ~ProfilerConsumer() { profiler_detach(); }
    ProfilerConsumer(const ProfilerConsumer&) = delete;
    ProfilerConsumer& operator=(const ProfilerConsumer&) = delete;
};

}  // namespace jage::core

#define JAGE_PROFILE_ZONE(name, subsystem) \
    ::jage::core::ScopedZone JAGE_CONCAT(jage_zone_, __LINE__)(name, subsystem)
