#include "jage/core/profiler.hpp"

#include "jage/core/memory.hpp"
#include "jage/core/zone_table.hpp"

#include "jage/core/profile_stream.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace jage::core {
namespace {

constexpr std::size_t kOpenZones = 64;

// An entry in words of its own: its thread may write it while another one reads it (manual 02, "Reading beside the writers").
template <class T>
class Slot {
    static_assert(std::is_trivially_copyable_v<T> && sizeof(T) % sizeof(std::uint64_t) == 0 && offsetof(T, name) == 0);
    using Name = std::array<std::uint64_t, sizeof(std::string_view) / sizeof(std::uint64_t)>;
    std::array<std::atomic<std::uint64_t>, sizeof(T) / sizeof(std::uint64_t)> words_{};

public:
    void store(const T& entry) noexcept {
        // Stop at the last field so tail padding never becomes part of an atomic value.
        constexpr auto bytes = std::is_same_v<T, Zone> ? offsetof(Zone, worker) + sizeof(Zone::worker)
                                                       : offsetof(CounterSample, thread) + sizeof(CounterSample::thread);
        static_assert(bytes + sizeof(std::uint32_t) == sizeof(T));
        std::array<std::uint64_t, sizeof(T) / sizeof(std::uint64_t)> words{};
        std::memcpy(words.data(), &entry, bytes);
        for (std::size_t k = 0; k < words.size(); ++k) words_[k].store(words[k], std::memory_order_relaxed);
    }
    [[nodiscard]] T load() const noexcept {
        std::array<std::uint64_t, sizeof(T) / sizeof(std::uint64_t)> words;
        for (std::size_t k = 0; k < words.size(); ++k) words[k] = words_[k].load(std::memory_order_relaxed);
        return std::bit_cast<T>(words);
    }
    [[nodiscard]] std::string_view name() const noexcept {
        Name words;
        for (std::size_t k = 0; k < words.size(); ++k) words[k] = words_[k].load(std::memory_order_relaxed);
        return std::bit_cast<std::string_view>(words);
    }
};

// The newest N entries of one thread. Entry i lies in slot i % N; only the ring's thread adds, any thread reads.
template <class T, std::size_t N>
class Ring {
    std::array<Slot<T>, N> slots_{};
    std::atomic<std::uint64_t> count_{0};  // entries ever added
    std::atomic<std::uint64_t> from_{0};   // the first one reset() left; only reset() writes it

public:
    [[nodiscard]] std::uint64_t added() const noexcept { return count_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t count() const noexcept { return count_.load(std::memory_order_acquire); }
    void add(const T& entry) noexcept {
        const std::uint64_t i = count_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);  // who reads a word of this entry also sees the count i, which gives up the entry it replaces
        slots_[i % N].store(entry);
        count_.store(i + 1, std::memory_order_release);
    }
    void forget() noexcept { from_.store(count(), std::memory_order_release); }
    [[nodiscard]] std::uint64_t from() const noexcept { return from_.load(std::memory_order_acquire); }
    [[nodiscard]] const Slot<T>& slot(std::uint64_t i) const noexcept { return slots_[i % N]; }
    // how many entries a reader finds in a full ring: the slot another thread writes next is not read
    [[nodiscard]] static constexpr std::uint64_t kept(bool own) noexcept { return own ? N : N - 1; }
    // the first entry a reader takes of those before `end`
    [[nodiscard]] std::uint64_t oldest(std::uint64_t end, bool own) const noexcept {
        return std::max(end < kept(own) ? 0 : end - kept(own), std::min(from(), end));
    }
    // the first entry that was still whole when everything read so far was read
    [[nodiscard]] std::uint64_t whole_from(bool own) const noexcept {
        std::atomic_thread_fence(std::memory_order_acquire);
        const std::uint64_t end = count_.load(std::memory_order_relaxed);
        return end < kept(own) ? 0 : end - kept(own);
    }
    // entries `begin` to `end` - 1 to the back of `out`; the first one it could keep
    std::uint64_t copy(std::uint64_t begin, std::uint64_t end, bool own, std::vector<T>& out) const {
        for (std::uint64_t i = begin; i < end; ++i) out.push_back(slot(i).load());
        const std::uint64_t whole = std::clamp(whole_from(own), begin, end);
        out.erase(out.end() - static_cast<std::ptrdiff_t>(end - begin), out.end() - static_cast<std::ptrdiff_t>(end - whole));
        return whole;
    }
    // True if the copy includes everything since reset.
    bool copy_all(bool own, std::vector<T>& out) const {
        const auto end = count();
        return copy(oldest(end, own), end, own, out) == from();
    }
};

struct ThreadRing {
    Ring<Zone, kZonesPerThread> zones;
    Ring<CounterSample, kCountersPerThread> counters;
    std::array<Zone, kOpenZones> open{};            // the stack of zones not yet ended
    std::array<bool, kOpenZones> timed{};           // per open zone: begun while recording, so its end records it
    std::uint32_t depth = 0;     // open zones, the unrecorded ones included
    std::uint32_t recorded = 0;  // open zones that record when they end: the depth of the next recorded zone
    std::uint32_t overflow = 0;  // zones begun beyond the stack, ended before any zone on it
    std::uint32_t id = 0;
};

// Fixed producer lanes bound contention and memory independently of the number of transient threads.
struct Lane {
    std::atomic_flag producer = ATOMIC_FLAG_INIT;
    std::atomic<std::uint64_t> head{0}, tail{0};
    std::atomic<std::int64_t> lost{0};
    std::atomic<Nanoseconds> first_loss{0};
    std::span<TracePacket> packets;
};
struct Stream {
    static constexpr std::size_t workers = 30;
    std::array<Lane, workers+2> lanes;
    std::array<std::array<TracePacket,1024>,workers+1> events;
    std::array<TracePacket,4096> owner;
    Stream() {
        for (std::size_t i=0;i<workers;++i) lanes[i].packets = events[i];
        lanes[workers].packets = owner;
        lanes.back().packets = events.back();
    }
    std::size_t next = 0;
};
constinit thread_local bool writer = false;
constinit thread_local std::uint64_t owner_epoch = 0;
std::atomic_flag claimed = ATOMIC_FLAG_INIT;
std::atomic<Stream*> active_stream{nullptr};
std::atomic<std::uint64_t> generation{0};
std::atomic<std::uint64_t> stream_bytes{0};
Stream& stream() {
    static Stream* storage = new Stream();
    return *storage;
}

template <std::size_t N>
void label(char (&out)[N], std::string_view text) noexcept {
    std::size_t n = std::min(N - 1, text.size());
    while (n && n < text.size() && (static_cast<unsigned char>(text[n]) & 0xc0u) == 0x80u) --n;
    if (n) std::memcpy(out, text.data(), n);
    out[n] = 0;
}

void publish(TraceKind kind, const Zone& z, std::int64_t value = 0) noexcept {
    const auto epoch = generation.load(std::memory_order_acquire);
    Stream* s = active_stream.load(std::memory_order_acquire);
    if (!s || writer) return;
    const bool priority = kind == TraceKind::Step || kind == TraceKind::Heartbeat;
    const auto index = owner_epoch == epoch ? Stream::workers : z.thread % Stream::workers;
    auto& lane = priority ? s->lanes.back() : s->lanes[index];
    const auto drop = [&] {
        Nanoseconds empty = 0;
        (void)lane.first_loss.compare_exchange_strong(empty,z.end,std::memory_order_release);
        lane.lost.fetch_add(1,std::memory_order_release);
    };
    if (lane.producer.test_and_set(std::memory_order_acquire)) { drop(); return; }
    const auto at = lane.head.load(std::memory_order_relaxed);
    if (at - lane.tail.load(std::memory_order_acquire) >= lane.packets.size()) drop();
    else if (epoch == generation.load(std::memory_order_acquire) && active_stream.load(std::memory_order_acquire)) {
        auto& p = lane.packets[at % lane.packets.size()];
        p.kind = kind;
        p.start = z.start;
        p.end = z.end;
        p.thread = z.thread;
        p.depth = z.depth;
        p.frame = z.frame;
        p.worker = z.worker;
        p.id = z.id;
        p.signal = z.signal;
        p.dependency = z.dependency;
        p.value = value;
        label(p.name, z.name);
        label(p.area, z.subsystem);
        lane.head.store(at + 1, std::memory_order_release);
    }
    lane.producer.clear(std::memory_order_release);
}

std::atomic<std::uint64_t> g_frame{0};
std::atomic<std::uint32_t> g_thread_count{0};
std::atomic<std::uint32_t> g_consumers{0};
std::atomic<bool> g_always{true};
std::atomic<std::size_t> g_ring_bytes{0};
// every thread that ever recorded and their lock; immortal: a thread still running at exit records into its ring
std::mutex& rings_mutex() {
    static auto* m = new std::mutex();
    return *m;
}
std::vector<std::unique_ptr<ThreadRing>>& rings() {
    static auto* r = new std::vector<std::unique_ptr<ThreadRing>>();
    return *r;
}

const std::chrono::steady_clock::time_point g_epoch = std::chrono::steady_clock::now();

// the rings of threads that ended, longest first; their zones stay readable until the next owner overwrites them
std::vector<ThreadRing*>& free_rings() {
    static auto* f = new std::vector<ThreadRing*>();
    return *f;
}

constinit thread_local ThreadRing* t_ring = nullptr;
constinit thread_local bool t_ended = false;  // the thread gave its ring back; what it still records at its end keeps a ring for good

ThreadRing* make_ring() {
    std::lock_guard lock(rings_mutex());
    if (std::vector<ThreadRing*>& free = free_rings(); !free.empty()) {
        ThreadRing* r = free.front();
        free.erase(free.begin());
        return r;
    }
    rings().push_back(std::make_unique<ThreadRing>());
    ThreadRing* r = rings().back().get();
    r->id = g_thread_count.fetch_add(1, std::memory_order_relaxed);
    g_ring_bytes.fetch_add(sizeof(ThreadRing), std::memory_order_relaxed);
    return r;
}

void give_back(ThreadRing* r) noexcept {
    std::lock_guard lock(rings_mutex());
    r->depth = r->recorded = r->overflow = 0;
    free_rings().push_back(r);
}

struct ThreadEnd {
    ThreadRing* ring = nullptr;
    ~ThreadEnd() {
        t_ended = true;
        t_ring = nullptr;
        give_back(ring);
    }
};

ThreadRing& ring() {
    if (t_ring == nullptr) {
        t_ring = make_ring();
        if (!t_ended) {
            thread_local ThreadEnd end;
            end.ring = t_ring;
        }
    }
    return *t_ring;
}

bool recording() noexcept { return g_always.load(std::memory_order_relaxed) || g_consumers.load(std::memory_order_relaxed) != 0; }

// newest first, so a ring's first match is its newest entry of the name
template <class T, std::size_t N, class Take>
void newest(const Ring<T, N>& ring, bool own, std::string_view name, Take take) {
    const std::uint64_t end = ring.count(), first = ring.oldest(end, own);
    for (std::uint64_t i = end; i-- > first;) {
        if (ring.slot(i).name().size() != name.size()) continue;
        const T entry = ring.slot(i).load();
        if (i < ring.whole_from(own)) return;
        if (entry.name != name) continue;
        take(entry);
        return;
    }
}

}  // namespace

struct ZoneCpuSamples {
    ZoneCpuScope::Clock clock;
    ZoneCpuSamples* previous;
    std::uint32_t owner;
    std::array<Nanoseconds, kOpenZones> start{};
    std::array<Nanoseconds, kZonesPerThread> elapsed{};
};

namespace {
constinit thread_local ZoneCpuSamples* cpu_samples = nullptr;
}

ZoneCpuScope::ZoneCpuScope(Clock clock) : samples_(std::make_unique<ZoneCpuSamples>()) {
    samples_->clock = clock;
    samples_->previous = cpu_samples;
    samples_->owner = ring().id;
    samples_->start.fill(-1);
    cpu_samples = samples_.get();
}
ZoneCpuScope::~ZoneCpuScope() { cpu_samples = samples_->previous; }

bool start_profile_stream() noexcept {
    Stream& s = stream();
    if (claimed.test_and_set(std::memory_order_acquire)) return false;
    owner_epoch = generation.fetch_add(1, std::memory_order_acq_rel)+1;
    for (auto& lane : s.lanes) {
        lane.tail.store(lane.head.load(std::memory_order_acquire), std::memory_order_release);
        lane.lost.store(0, std::memory_order_relaxed);
        lane.first_loss.store(0, std::memory_order_relaxed);
    }
    stream_bytes.store(sizeof(Stream), std::memory_order_relaxed);
    profiler_attach();
    active_stream.store(&s, std::memory_order_release);
    return true;
}

void mute_profile_writer() noexcept { writer = true; }

void seal_profile_stream() noexcept {
    if (active_stream.exchange(nullptr, std::memory_order_acq_rel)) profiler_detach();
    for (auto& lane : stream().lanes)
        while (lane.producer.test(std::memory_order_acquire)) std::this_thread::yield();
}

void stop_profile_stream() noexcept {
    seal_profile_stream();
    claimed.clear(std::memory_order_release);
}

bool profile_stream_active() noexcept { return active_stream.load(std::memory_order_relaxed) != nullptr; }

void profile_point(TraceKind kind, std::string_view name, std::string_view area, std::int64_t value, Nanoseconds start, Nanoseconds end) noexcept {
    if (!profile_stream_active()) return;
    if (end < 0) end = now();
    if (start < 0) start = end;
    publish(kind, Zone{name, area, start, end, t_ring ? t_ring->id : 0u, t_ring ? t_ring->recorded : 0u, current_frame(), 0, 0, 0, kNoWorker}, value);
}

bool read_profile_packet(TracePacket& p) noexcept {
    Stream& s = stream();
    for (std::size_t i = 0; i < s.lanes.size(); ++i) {
        Lane& lane = s.lanes[s.next++ % s.lanes.size()];
        const auto at = lane.tail.load(std::memory_order_relaxed);
        if (at != lane.head.load(std::memory_order_acquire)) {
            p = lane.packets[at % lane.packets.size()];
            lane.tail.store(at + 1, std::memory_order_release);
            return true;
        }
        if (const auto lost = lane.lost.exchange(0, std::memory_order_acquire); lost > 0) {
            p = {};
            p.kind = TraceKind::Gap;
            p.end = now();
            const auto first = lane.first_loss.exchange(0,std::memory_order_acq_rel);
            p.start = first > 0 && first <= p.end ? first : p.end;
            p.value = lost;
            label(p.name, "Recorder queue full");
            label(p.area, &lane == &s.lanes.back() ? "Window" : "Events");
            return true;
        }
    }
    return false;
}

PreparedThread::PreparedThread() : ring_(make_ring()) {}
PreparedThread::~PreparedThread() { give_back(static_cast<ThreadRing*>(ring_)); }
PreparedThreadScope::PreparedThreadScope(const PreparedThread& thread) noexcept : previous_(t_ring) { t_ring = static_cast<ThreadRing*>(thread.ring_); }
PreparedThreadScope::~PreparedThreadScope() { t_ring = static_cast<ThreadRing*>(previous_); }

void prepare_thread() noexcept { if (recording()) (void)ring(); }

Nanoseconds now() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_epoch).count();
}

void begin_zone(std::string_view name, std::string_view subsystem, std::uint64_t id, std::uint64_t signal, std::uint64_t dependency, std::uint32_t worker) noexcept {
    const bool timed = recording();
    // without recording a zone still holds its place on a ring's stack, so its end does not end the zone around it
    ThreadRing* open = timed ? &ring() : t_ring;
    if (open == nullptr) return;
    ThreadRing& r = *open;
    if (r.depth >= r.open.size()) { ++r.overflow; return; }
    r.timed[r.depth] = timed;
    if (!timed) { ++r.depth; return; }
    Zone& z = r.open[r.depth];
    z.name = name;
    z.subsystem = subsystem;
    z.start = now();
    z.end = 0;
    z.thread = r.id;
    z.depth = r.recorded;
    z.frame = g_frame.load(std::memory_order_relaxed);
    z.id = id;
    z.signal = signal;
    z.dependency = dependency;
    z.worker = worker;
    if (cpu_samples && cpu_samples->owner == r.id) cpu_samples->start[r.depth] = cpu_samples->clock();
    ++r.depth;
    ++r.recorded;
}

void end_zone() noexcept {
    ThreadRing* open = t_ring;  // a zone that began while recording ends there even if a consumer detached since; no ring, no zone
    if (open == nullptr) return;
    ThreadRing& r = *open;
    if (r.overflow != 0) { --r.overflow; return; }
    if (r.depth == 0) return;
    --r.depth;
    if (!r.timed[r.depth]) return;
    --r.recorded;
    Zone z = r.open[r.depth];
    z.end = now();
    // only a reset moves the frame counter back: a zone open across one carries the frame it ends in
    if (const std::uint64_t frame = g_frame.load(std::memory_order_relaxed); z.frame > frame) z.frame = frame;
    if (cpu_samples && cpu_samples->owner == r.id) {
        const auto start = cpu_samples->start[r.depth];
        const auto stop = cpu_samples->clock();
        cpu_samples->elapsed[r.zones.added() % kZonesPerThread] = start >= 0 && stop > start ? stop - start : 0;
    }
    r.zones.add(z);
    if (profile_stream_active()) publish(TraceKind::Zone, z);
}

bool name_zone(std::string_view was, std::string_view name) noexcept {
    ThreadRing* r = t_ring;
    if (r == nullptr || r->depth == 0 || r->overflow != 0 || !r->timed[r->depth - 1] || r->open[r->depth - 1].name != was) return false;
    r->open[r->depth - 1].name = name;
    return true;
}
void record_zone(std::string_view name, std::string_view subsystem, Nanoseconds start, Nanoseconds end) noexcept {
    if (!recording()) return;
    ThreadRing& r = ring();
    const Zone z{name, subsystem, start, end, r.id, r.recorded, g_frame.load(std::memory_order_relaxed), 0, 0, 0, kNoWorker};
    if (cpu_samples && cpu_samples->owner == r.id) cpu_samples->elapsed[r.zones.added() % kZonesPerThread] = 0;
    r.zones.add(z);
    if (profile_stream_active()) publish(TraceKind::Zone, z);
}

void counter(std::string_view name, std::string_view subsystem, std::int64_t value) noexcept {
    if (!recording()) return;
    ThreadRing& r = ring();
    r.counters.add(CounterSample{name, subsystem, value, g_frame.load(std::memory_order_relaxed), r.id});
    profile_point(TraceKind::Counter, name, subsystem, value);
}

void mark_frame() noexcept { g_frame.fetch_add(1, std::memory_order_relaxed); profile_point(TraceKind::Frame, "Frame", "frame"); }

std::uint64_t current_frame() noexcept { return g_frame.load(std::memory_order_relaxed); }

std::uint64_t thread_zone_cursor() noexcept {
    return ring().zones.added();
}

void thread_zones(std::uint64_t cursor, std::vector<Zone>& out) {
    out.clear();
    const auto& r = ring();
    const auto end = r.zones.added();
    for (auto i = std::max(r.zones.oldest(end, true), cursor); i < end; ++i) {
        Zone z = r.zones.slot(i).load();
        if (cpu_samples && cpu_samples->owner == r.id) {
            z.start = 0;
            z.end = cpu_samples->elapsed[i % kZonesPerThread];
        }
        out.push_back(z);
    }
}

Capture capture() {
    thread_local std::vector<Zone> zones;
    thread_local std::vector<CounterSample> counters;
    std::lock_guard lock(rings_mutex());
    zones.clear();
    std::uint64_t complete_from = 0;
    for (const auto& r : rings()) {
        const auto begin = zones.size();
        if (!r->zones.copy_all(r.get() == t_ring, zones)) {
            const auto frame = begin == zones.size() ? current_frame() : zones[begin].frame;
            complete_from = std::max(complete_from, frame + 1);
        }
    }
    counters.clear();
    for (const auto& r : rings()) r->counters.copy_all(r.get() == t_ring, counters);
    return Capture{std::span<const Zone>(zones), g_frame.load(std::memory_order_relaxed),
                   static_cast<std::uint32_t>(rings().size()), std::span<const CounterSample>(counters), complete_from};
}

bool ZoneTable::collect(std::uint64_t first, std::uint64_t end, ZoneTable* thread_cpu) {
    if (thread_cpu && (thread_cpu == this || !cpu_samples)) return false;
    if (thread_cpu) thread_cpu->batch_.clear();
    bool complete = true;
    batch_.clear();
    {
        std::lock_guard lock(rings_mutex());
        next_.resize(rings().size());
        for (const auto& r : rings()) {
            std::uint64_t& next = next_[r->id];
            const bool own = r.get() == t_ring;
            const auto written = r->zones.count();
            if (next == written) continue;
            const auto wanted = std::max(next, r->zones.from());
            next = std::max(next, r->zones.oldest(written, own));
            // Children end before their parent. Leave the open tail in the ring until its outer frame is known.
            auto limit = written;
            while (limit > next) {
                const Zone root = r->zones.slot(limit - 1).load();
                if (root.depth == 0 && root.frame < end) break;
                --limit;
            }
            if (end > first) {
                const auto whole = r->zones.copy(next, limit, own, batch_);
                const std::size_t taken = batch_.size() - static_cast<std::size_t>(limit - whole);
                if (whole > wanted && (whole == limit || batch_[taken].frame >= first)) complete = false;
                if (thread_cpu && cpu_samples->owner == r->id) {
                    for (auto i = whole; i < limit; ++i) {
                        Zone z = batch_[taken + static_cast<std::size_t>(i - whole)];
                        z.start = 0;
                        z.end = cpu_samples->elapsed[i % kZonesPerThread];
                        thread_cpu->batch_.push_back(z);
                    }
                }
            }
            next = limit;
        }
    }
    if (thread_cpu && end > first) thread_cpu->accumulate(Capture{thread_cpu->batch_, end, 1}, first, end, true);
    if (end > first) accumulate(Capture{batch_, end, static_cast<std::uint32_t>(next_.size())}, first, end, true);
    return complete;
}

std::int64_t latest_value(std::string_view name, bool counter) {
    std::lock_guard lock(rings_mutex());
    std::int64_t value = -1;
    std::uint64_t frame = 0;
    Nanoseconds end = 0;
    for (const auto& r : rings()) {
        const bool own = r.get() == t_ring;
        if (counter) {
            newest(r->counters, own, name, [&](const CounterSample& c) {
                if (value < 0 || c.frame >= frame) { value = c.value; frame = c.frame; }
            });
        } else {
            newest(r->zones, own, name, [&](const Zone& z) {
                if (z.end >= end) { value = z.end - z.start; end = z.end; }
            });
        }
    }
    return value;
}

std::string format_zone(const Zone& z) {
    std::string line = std::to_string(z.thread) + " " + std::to_string(z.depth) + " " + std::to_string(z.frame) + " " + std::string(z.subsystem) + " " + std::string(z.name) + " " +
                       std::to_string(z.start) + " " + std::to_string(z.end) + " ";
    line += (z.worker == kNoWorker ? std::string("-") : std::to_string(z.worker)) + " " + std::to_string(z.id) + " " + std::to_string(z.signal) + " " + std::to_string(z.dependency);
    return line;
}

void profiler_attach() noexcept { g_consumers.fetch_add(1, std::memory_order_relaxed); }
void profiler_detach() noexcept {
    std::uint32_t n = g_consumers.load(std::memory_order_relaxed);
    while (n != 0 && !g_consumers.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {}
}
std::uint32_t profiler_consumers() noexcept { return g_consumers.load(std::memory_order_relaxed); }
void set_profiler_always(bool always) noexcept { g_always.store(always, std::memory_order_relaxed); }
bool profiler_always() noexcept { return g_always.load(std::memory_order_relaxed); }
bool profiler_recording() noexcept { return recording(); }
std::size_t profiler_ring_bytes() noexcept { return g_ring_bytes.load(std::memory_order_relaxed); }
JAGE_MEMORY_POOL("profiler-stream", "core", "bounded recording lanes retained across captures", MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return stream_bytes.load(std::memory_order_relaxed); });
JAGE_MEMORY_POOL("profiler-rings", "core", "one ring per thread that records, made when a consumer attaches or in a development process; a thread that ends leaves its ring to the next", MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return profiler_ring_bytes(); });

// forgets what every thread recorded so far, without writing what its thread writes: a thread may be inside a zone, which it records when
// it ends (manual 02)
void reset() noexcept {
    std::lock_guard lock(rings_mutex());
    for (const auto& r : rings()) {
        r->zones.forget();
        r->counters.forget();
    }
    g_frame.store(0, std::memory_order_relaxed);
}

}  // namespace jage::core
