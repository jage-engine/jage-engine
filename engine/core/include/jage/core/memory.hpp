#pragma once
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/registry.hpp"

namespace jage::core {

// The engine-owned memory of the process as named pools (manual 02, "Memory pools").
enum class MemoryKind : std::uint8_t {
    Heap,       // malloc in use: counts into engine-owned
    Device,     // the graphics device's allocations: counts into engine-owned
    Committed,  // engine-owned virtual pages committed outside malloc: counts into engine-owned
    Mapped,     // clean file mappings: shown, not summed
    Managed,    // the .NET heap, which is not malloc: shown, not summed
    Kept,       // address space the system's allocator keeps beyond the blocks in use, not all of it resident: shown, not summed
};

using MemoryBytesFn = std::uint64_t (*)() noexcept;

enum class HeapSampling { Allowed, BlocksAllocations };
struct HeapSource {
    MemoryBytesFn bytes = nullptr;
    std::string name = "unknown";
    HeapSampling sampling = HeapSampling::Allowed;
};

// A block of memory with one owner and one size rule; `bytes` reads a counter the owner keeps and is called only by a report.
struct MemoryPool {
    std::string_view name;
    std::string_view subsystem;
    std::string_view rule;
    MemoryKind kind = MemoryKind::Heap;
    MemoryBytesFn bytes = nullptr;
};

extern Registry<MemoryPool> memory_pool_registry;

// One owner's part of a pool's counter: set where its blocks are made or freed, gone from the counter with the owner.
class MemoryShare {
public:
    explicit MemoryShare(std::atomic<std::uint64_t>& total) noexcept : total_(&total) {}
    MemoryShare(const MemoryShare& o) noexcept : total_(o.total_) { set(o.bytes_); }
    MemoryShare(MemoryShare&& o) noexcept : total_(o.total_), bytes_(std::exchange(o.bytes_, 0)) {}
    MemoryShare& operator=(MemoryShare o) noexcept { std::swap(total_, o.total_); std::swap(bytes_, o.bytes_); return *this; }
    ~MemoryShare() { set(0); }
    void set(std::uint64_t bytes) noexcept { if (bytes != bytes_) total_->fetch_add(bytes - bytes_, std::memory_order_relaxed); bytes_ = bytes; }
    [[nodiscard]] std::uint64_t bytes() const noexcept { return bytes_; }
private:
    std::atomic<std::uint64_t>* total_;
    std::uint64_t bytes_ = 0;
};

// The heap block of a string (0 while its text lies inside the object) and of a vector, without what its elements hold themselves.
[[nodiscard]] inline std::uint64_t held_bytes(const std::string& s) noexcept {
    const auto text = reinterpret_cast<std::uintptr_t>(s.data()), self = reinterpret_cast<std::uintptr_t>(&s);
    return text >= self && text < self + sizeof s ? 0 : s.capacity() + 1;
}
template <typename T>
[[nodiscard]] std::uint64_t held_bytes(const std::vector<T>& v) noexcept { return static_cast<std::uint64_t>(v.capacity()) * sizeof(T); }

struct MemoryRow {
    std::string name, subsystem, rule;
    MemoryKind kind = MemoryKind::Heap;
    std::uint64_t bytes = 0, count = 0;
    bool deferred = false;  // resources destroyed and still waiting for the frames in flight
    std::uint64_t transient_reserved = 0;
    bool texture = false;  // of a graphics device: its textures of the name, its buffers are a row of their own
};

// How a graphics device's allocations relate to platform::resident_bytes() (manual 02, "Memory pools").
enum class DeviceMemoryModel : std::uint8_t {
    None = 0,
    UnifiedFootprint = 1,
    SeparateDeviceMemory = 2,
    SoftwareHostMemory = 3,
};

struct DriverFloor {
    std::uint64_t bytes = 0;
    bool measured = false;
    std::string_view reason = "no_device";
};

struct MemoryReport {
    std::uint64_t heap_in_use = 0, committed = 0, device_allocated = 0, footprint = 0;
    std::string heap_source = "unknown", device_source = "none";
    DeviceMemoryModel device_memory_model = DeviceMemoryModel::None;
    std::vector<MemoryRow> rows;  // each kind's rows add up to its total: "heap (not named)" and "device (not named)" hold the rest
    [[nodiscard]] std::uint64_t engine_owned() const noexcept { return heap_in_use + committed + device_allocated; }
};

// Lightweight totals for periodic profiler counters (no row walk, no allocation).
struct MemoryTotals {
    std::uint64_t heap_in_use = 0, committed = 0, device_allocated = 0;
    [[nodiscard]] std::uint64_t engine_owned() const noexcept { return heap_in_use + committed + device_allocated; }
};

// A live graphics device's contribution to memory_report(); counter_id 0 is unique per source, non-zero deduplicates shared counters.
class MemoryDeviceSource {
public:
    using AllocatedFn = std::uint64_t (*)(void* user) noexcept;
    using RowsFn = void (*)(void* user, std::vector<MemoryRow>& out);

    MemoryDeviceSource() noexcept = default;
    MemoryDeviceSource(std::string_view source, AllocatedFn allocated, RowsFn rows, void* user, DeviceMemoryModel memory_model, std::uint64_t counter_id = 0);
    ~MemoryDeviceSource();
    MemoryDeviceSource(const MemoryDeviceSource&) = delete;
    MemoryDeviceSource& operator=(const MemoryDeviceSource&) = delete;
    MemoryDeviceSource(MemoryDeviceSource&& other) noexcept;
    MemoryDeviceSource& operator=(MemoryDeviceSource&& other) noexcept;

    void reset() noexcept;

private:
    std::uint64_t id_ = 0;
};

[[nodiscard]] std::span<const MemoryPool> memory_pools() noexcept;  // sorted by name; a name registered twice is refused
// The heap's and the footprint's counters, set once by the platform layer; nullptr unsets.
void set_heap_source(MemoryBytesFn fn, std::string_view source) noexcept;
HeapSource exchange_heap_source(HeapSource source) noexcept;
void set_footprint_source(MemoryBytesFn fn) noexcept;
// Reads every source and pool once: for reports and tests, never per frame.
[[nodiscard]] MemoryReport memory_report();
[[nodiscard]] MemoryTotals memory_totals() noexcept;
// Automatic samples use named pools when reading the whole heap would stop allocations.
inline constexpr std::string_view kNamedHeap = "named pools";
[[nodiscard]] MemoryReport profile_memory_report();
void profile_memory_counters() noexcept;
[[nodiscard]] std::string_view memory_kind_name(MemoryKind kind) noexcept;
[[nodiscard]] std::string_view device_memory_model_name(DeviceMemoryModel model) noexcept;
[[nodiscard]] bool device_memory_model_from_name(std::string_view name, DeviceMemoryModel& out) noexcept;
[[nodiscard]] DriverFloor compute_driver_floor(const MemoryReport& report) noexcept;

}  // namespace jage::core

#define JAGE_MEMORY_POOL(name, subsystem, rule, kind, fn) JAGE_REGISTER(::jage::core::memory_pool_registry, ::jage::core::MemoryPool{name, subsystem, rule, kind, fn})
