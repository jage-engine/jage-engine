#include "jage/platform/large_blocks.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <ctime>

#include <mach/vm_statistics.h>
#include <os/lock.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/qos.h>

namespace jage::platform {
namespace {
constexpr std::uint32_t kUnits = 1u << 16;  // of kLargeBlock: 64 GiB of addresses, no memory until a block is written
constexpr std::size_t kPage = std::size_t{16} << 10, kPagesPerUnit = kLargeBlock / kPage;
constexpr std::uint64_t kWaitNs = 1'000'000'000;
constexpr std::uint32_t kMostWaitingUnits = 256;
constexpr std::size_t kMostWaiting = 1024;
constexpr std::uint32_t kInside = ~0u, kWindow = 1024;  // free addresses are one region of the system within a window

struct Waiting {
    std::uint32_t at = 0, units = 0;
    std::uint64_t since = 0;
};

// Everything here is constant-initialised: operator new runs before any constructor and operator delete after any destructor.
constinit std::atomic<char*> g_base{nullptr};
constinit std::atomic<bool> g_refused{false};
constinit os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
constinit std::uint32_t g_pages[kUnits] = {};  // 0: free; a block's first unit: its pages, all of its units while it waits; its others: kInside
constinit std::uint32_t g_next = 0;            // where the last new block ended
constinit Waiting g_waiting[kMostWaiting] = {};
constinit std::size_t g_waiting_count = 0;
constinit std::uint32_t g_waiting_units = 0;
constinit std::uint64_t g_live_pages = 0, g_taken = 0, g_reused = 0;

constinit pthread_mutex_t g_wake_lock = PTHREAD_MUTEX_INITIALIZER;
constinit pthread_cond_t g_wake = PTHREAD_COND_INITIALIZER;
constinit std::atomic<int> g_thread{0};  // 0: none yet, 1: runs, -1: the system gave none
constinit std::atomic<bool> g_awake{false}, g_much{false};

struct Hold {
    Hold() noexcept { ::os_unfair_lock_lock(&g_lock); }
    ~Hold() { ::os_unfair_lock_unlock(&g_lock); }
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;
};

std::uint64_t now_ns() noexcept { return ::clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
constexpr std::uint32_t units_of(std::uint32_t pages) noexcept { return static_cast<std::uint32_t>((pages + kPagesPerUnit - 1) / kPagesPerUnit); }
char* address(char* base, std::uint32_t unit) noexcept { return base + kLargeBlock * unit; }
void mark(std::uint32_t from, std::uint32_t to, std::uint32_t value) noexcept { std::fill(g_pages + from, g_pages + to, value); }
constexpr int kTag = VM_MAKE_TAG(VM_MEMORY_APPLICATION_SPECIFIC_1);  // vmmap: "App-Specific Tag 1"

char* base() noexcept {
    if (char* b = g_base.load(std::memory_order_acquire); b != nullptr || g_refused.load(std::memory_order_relaxed)) return b;
    const Hold hold;
    if (char* b = g_base.load(std::memory_order_relaxed); b != nullptr) return b;
    void* p = ::mmap(nullptr, kLargeBlock * (std::size_t{kUnits} + 1), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, kTag, 0);
    if (p == MAP_FAILED) { g_refused.store(true, std::memory_order_relaxed); return nullptr; }
    char* b = reinterpret_cast<char*>((reinterpret_cast<std::uintptr_t>(p) + kLargeBlock - 1) & ~(std::uintptr_t{kLargeBlock} - 1));
    g_base.store(b, std::memory_order_release);
    return b;
}

// The smallest waiting block that holds `units`; what it has more goes on waiting. kUnits: none.
std::uint32_t reuse(std::uint32_t units) noexcept {
    std::size_t best = g_waiting_count;
    for (std::size_t i = 0; i < g_waiting_count; ++i) if (g_waiting[i].units >= units && (best == g_waiting_count || g_waiting[i].units < g_waiting[best].units)) best = i;
    if (best == g_waiting_count) return kUnits;
    Waiting& w = g_waiting[best];
    const std::uint32_t at = w.at;
    g_waiting_units -= units;
    if (w.units > units) {
        w.at += units;
        w.units -= units;
        g_pages[w.at] = static_cast<std::uint32_t>(w.units * kPagesPerUnit);
    } else {
        w = g_waiting[--g_waiting_count];
    }
    return at;
}

// The next free run of `units` behind the last new block, round once. kUnits: none.
std::uint32_t free_run(std::uint32_t units) noexcept {
    std::uint32_t at = g_next, run = 0;
    for (std::uint32_t seen = 0; seen < kUnits + units;) {
        if (at == kUnits) { at = 0; run = 0; }
        const std::uint32_t pages = g_pages[at], step = pages == 0 || pages == kInside ? 1 : units_of(pages);
        run = pages == 0 ? run + 1 : 0;
        at += step;
        seen += step;
        if (run == units) { g_next = at == kUnits ? 0 : at; return at - units; }
    }
    return kUnits;
}

// Memory and addresses of a block nobody holds go back, in one mapping with the free ones beside it: the system never joins two itself.
void back(std::uint32_t at, std::uint32_t units) noexcept {
    std::uint32_t from = at, to = at + units;
    {
        const Hold hold;
        while (from % kWindow != 0 && g_pages[from - 1] == 0) --from;
        while (to % kWindow != 0 && g_pages[to] == 0) ++to;
        mark(from, at, kInside);
        mark(at + units, to, kInside);
    }
    char* const p = address(g_base.load(std::memory_order_acquire), from);
    if (::mmap(p, kLargeBlock * (to - from), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, kTag, 0) != p) return;  // it keeps its addresses and is never taken again
    const Hold hold;
    mark(from, to, 0);
}

// Gives back what waited its second or is more than may wait; returns the nanoseconds until the next one is due, 0 when none waits.
std::uint64_t give_due() noexcept {
    for (;;) {
        Waiting w;
        {
            const Hold hold;
            if (g_waiting_count == 0) { g_awake.store(false, std::memory_order_relaxed); return 0; }
            Waiting* const oldest = std::min_element(g_waiting, g_waiting + g_waiting_count, [](const Waiting& a, const Waiting& b) { return a.since < b.since; });
            const std::uint64_t age = now_ns() - oldest->since;
            if (g_waiting_units <= kMostWaitingUnits && age < kWaitNs) return kWaitNs - age;
            w = *oldest;
            *oldest = g_waiting[--g_waiting_count];
            g_waiting_units -= w.units;
        }
        back(w.at, w.units);
    }
}

void* giver(void*) noexcept {
    ::pthread_setname_np("jage-large-blocks");
    for (;;) {
        const std::uint64_t due = give_due();
        ::pthread_mutex_lock(&g_wake_lock);
        if (due == 0) {
            while (!g_awake.load(std::memory_order_relaxed)) ::pthread_cond_wait(&g_wake, &g_wake_lock);
        } else if (!g_much.exchange(false, std::memory_order_relaxed)) {
            const timespec until{static_cast<time_t>(due / 1'000'000'000), static_cast<long>(due % 1'000'000'000)};
            ::pthread_cond_timedwait_relative_np(&g_wake, &g_wake_lock, &until);
        }
        ::pthread_mutex_unlock(&g_wake_lock);
    }
}

// Not start_thread_with_stack: operator delete starts this thread, so its start may not allocate through the engine.
bool giver_runs() noexcept {
    int state = g_thread.load(std::memory_order_acquire);
    if (state != 0) return state > 0;
    ::pthread_mutex_lock(&g_wake_lock);
    state = g_thread.load(std::memory_order_relaxed);
    if (state == 0) {
        pthread_attr_t attributes;
        pthread_t thread;
        ::pthread_attr_init(&attributes);
        ::pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        ::pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_UTILITY, 0);
        state = ::pthread_create(&thread, &attributes, &giver, nullptr) == 0 ? 1 : -1;
        ::pthread_attr_destroy(&attributes);
        g_thread.store(state, std::memory_order_release);
    }
    ::pthread_mutex_unlock(&g_wake_lock);
    return state > 0;
}
}  // namespace

void* take_large_block(std::size_t bytes) noexcept {
    if (bytes < kLargeBlock || bytes > kLargeBlock * (kUnits / 4)) return nullptr;
    char* const b = base();
    if (b == nullptr) return nullptr;
    const auto pages = static_cast<std::uint32_t>((bytes + kPage - 1) / kPage);
    const std::uint32_t units = units_of(pages);
    std::uint32_t at;
    bool fresh = false;
    {
        const Hold hold;
        at = reuse(units);
        if (at == kUnits) { at = free_run(units); fresh = true; }
        if (at == kUnits) return nullptr;
        if (fresh) mark(at, at + units, kInside);
        g_pages[at] = pages;
        g_live_pages += pages;
        ++g_taken;
        g_reused += fresh ? 0u : 1u;
    }
    if (fresh && ::mprotect(address(b, at), kLargeBlock * units, PROT_READ | PROT_WRITE) != 0) {
        const Hold hold;
        mark(at, at + units, 0);
        g_live_pages -= pages;
        --g_taken;
        return nullptr;
    }
    return address(b, at);
}

bool give_large_block(void* block) noexcept {
    char* const b = g_base.load(std::memory_order_acquire);
    const std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(block) - reinterpret_cast<std::uintptr_t>(b);
    if (b == nullptr || offset >= kLargeBlock * std::size_t{kUnits}) return false;
    const auto at = static_cast<std::uint32_t>(offset / kLargeBlock);
    const bool waits = giver_runs();
    std::uint32_t units = 0;
    bool much = false, queued = false;
    {
        const Hold hold;
        const std::uint32_t pages = g_pages[at];
        if (pages == 0 || pages == kInside || offset % kLargeBlock != 0) std::abort();  // freed twice, or no start of a block
        units = units_of(pages);
        g_live_pages -= pages;
        g_pages[at] = static_cast<std::uint32_t>(units * kPagesPerUnit);
        if (waits && g_waiting_count < kMostWaiting) {
            g_waiting[g_waiting_count++] = {at, units, now_ns()};
            g_waiting_units += units;
            much = g_waiting_units > kMostWaitingUnits;
            queued = true;
        }
    }
    if (!queued) { back(at, units); return true; }
    const bool slept = !g_awake.exchange(true, std::memory_order_relaxed);
    if (slept || (much && !g_much.exchange(true, std::memory_order_relaxed))) {
        ::pthread_mutex_lock(&g_wake_lock);
        ::pthread_cond_signal(&g_wake);
        ::pthread_mutex_unlock(&g_wake_lock);
    }
    return true;
}

LargeBlocks large_blocks() noexcept {
    const Hold hold;
    return {g_live_pages * kPage, std::uint64_t{g_waiting_units} * kLargeBlock, g_taken, g_reused};
}

}  // namespace jage::platform
