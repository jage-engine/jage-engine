#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"

#include <algorithm>
#include <mutex>
#include <optional>
#include <utility>

namespace jage::core {
namespace {

struct DeviceEntry {
    std::uint64_t id = 0;
    std::uint64_t counter_id = 0;
    DeviceMemoryModel memory_model = DeviceMemoryModel::None;
    std::string source;
    MemoryDeviceSource::AllocatedFn allocated = nullptr;
    MemoryDeviceSource::RowsFn rows = nullptr;
    void* user = nullptr;
};

struct Sources {
    std::mutex mutex;
    HeapSource heap;
    MemoryBytesFn footprint = nullptr;
    std::uint64_t next_device_id = 1;
    std::vector<DeviceEntry> devices;
};
Sources& sources() {
    static auto* s = new Sources();
    return *s;
}

enum class Read { Report, Profile };

// Never hold the device registrations while the allocator walks the process heap.
std::optional<std::uint64_t> read_heap(Read mode, std::string* name) {
    MemoryBytesFn read;
    {
        Sources& s = sources();
        std::lock_guard lock(s.mutex);
        if (mode == Read::Profile && s.heap.sampling == HeapSampling::BlocksAllocations) return std::nullopt;
        read = s.heap.bytes;
        if (name != nullptr) *name = s.heap.name;
    }
    if (read == nullptr) return 0;
    if (mode == Read::Report && name == nullptr) return read();
    JAGE_PROFILE_ZONE("memory.heap", "core");
    return read();
}

}  // namespace

MemoryDeviceSource::MemoryDeviceSource(std::string_view source, AllocatedFn allocated, RowsFn rows, void* user, DeviceMemoryModel memory_model, std::uint64_t counter_id) {
    Sources& s = sources();
    std::lock_guard lock(s.mutex);
    id_ = s.next_device_id++;
    s.devices.push_back(DeviceEntry{id_, counter_id, memory_model, source.empty() ? std::string("none") : std::string(source), allocated, rows, user});
}

MemoryDeviceSource::~MemoryDeviceSource() { reset(); }

MemoryDeviceSource::MemoryDeviceSource(MemoryDeviceSource&& other) noexcept : id_(std::exchange(other.id_, 0)) {}

MemoryDeviceSource& MemoryDeviceSource::operator=(MemoryDeviceSource&& other) noexcept {
    if (this != &other) {
        reset();
        id_ = std::exchange(other.id_, 0);
    }
    return *this;
}

void MemoryDeviceSource::reset() noexcept {
    if (id_ == 0) return;
    Sources& s = sources();
    std::lock_guard lock(s.mutex);
    std::erase_if(s.devices, [id = id_](const DeviceEntry& e) { return e.id == id; });
    id_ = 0;
}

constinit Registry<MemoryPool> memory_pool_registry{"memory pools", "core", [](const MemoryPool& p) noexcept { return p.name; }};

std::span<const MemoryPool> memory_pools() noexcept { return memory_pool_registry.all(); }

void set_heap_source(MemoryBytesFn fn, std::string_view source) noexcept {
    exchange_heap_source({fn, std::string(source)});
}

HeapSource exchange_heap_source(HeapSource source) noexcept {
    if (source.bytes == nullptr) source = {};
    Sources& s = sources();
    std::lock_guard lock(s.mutex);
    return std::exchange(s.heap, std::move(source));
}

void set_footprint_source(MemoryBytesFn fn) noexcept {
    Sources& s = sources();
    std::lock_guard lock(s.mutex);
    s.footprint = fn;
}

std::string_view memory_kind_name(MemoryKind kind) noexcept {
    switch (kind) {
        case MemoryKind::Heap: return "heap";
        case MemoryKind::Device: return "device";
        case MemoryKind::Committed: return "committed";
        case MemoryKind::Mapped: return "mapped";
        case MemoryKind::Managed: return "managed";
        case MemoryKind::Kept: return "kept";
    }
    return "heap";
}

std::string_view device_memory_model_name(DeviceMemoryModel model) noexcept {
    switch (model) {
        case DeviceMemoryModel::None: return "none";
        case DeviceMemoryModel::UnifiedFootprint: return "unified_footprint";
        case DeviceMemoryModel::SeparateDeviceMemory: return "separate_device_memory";
        case DeviceMemoryModel::SoftwareHostMemory: return "software_host_memory";
    }
    return "none";
}

bool device_memory_model_from_name(std::string_view name, DeviceMemoryModel& out) noexcept {
    if (name == "none") { out = DeviceMemoryModel::None; return true; }
    if (name == "unified_footprint") { out = DeviceMemoryModel::UnifiedFootprint; return true; }
    if (name == "separate_device_memory") { out = DeviceMemoryModel::SeparateDeviceMemory; return true; }
    if (name == "software_host_memory") { out = DeviceMemoryModel::SoftwareHostMemory; return true; }
    return false;
}

DriverFloor compute_driver_floor(const MemoryReport& report) noexcept {
    switch (report.device_memory_model) {
        case DeviceMemoryModel::None: return DriverFloor{0, false, "no_device"};
        case DeviceMemoryModel::UnifiedFootprint: {
            const std::uint64_t owned = report.engine_owned();
            if (report.footprint > owned) return DriverFloor{report.footprint - owned, true, "measured"};
            return DriverFloor{0, false, "footprint_below_engine_owned"};
        }
        case DeviceMemoryModel::SeparateDeviceMemory: return DriverFloor{0, false, "footprint_excludes_device_memory"};
        case DeviceMemoryModel::SoftwareHostMemory: return DriverFloor{0, false, "software_host_memory_device"};
    }
    return DriverFloor{0, false, "no_device"};
}

namespace {
struct TotalsSample {
    MemoryTotals totals;
    std::uint64_t footprint = 0;
    bool named_only = false;
};

TotalsSample read_totals(Read mode) noexcept {
    TotalsSample sample;
    auto& t = sample.totals;
    const auto heap = read_heap(mode, nullptr);
    sample.named_only = !heap;
    t.heap_in_use = heap.value_or(0);
    {
        Sources& s = sources();
        std::lock_guard lock(s.mutex);
        if (sample.named_only && s.footprint != nullptr) sample.footprint = s.footprint();
        for (std::size_t i = 0; i < s.devices.size(); ++i) {
            const DeviceEntry& e = s.devices[i];
            if (e.allocated == nullptr) continue;
            bool dup = false;
            if (e.counter_id != 0)
                for (std::size_t j = 0; j < i; ++j)
                    if (s.devices[j].allocated != nullptr && s.devices[j].counter_id == e.counter_id) { dup = true; break; }
            if (!dup) t.device_allocated += e.allocated(e.user);
        }
    }
    for (const MemoryPool& p : memory_pools()) {
        if (p.bytes == nullptr) continue;
        if (p.kind == MemoryKind::Committed) t.committed += p.bytes();
        if (sample.named_only && p.kind == MemoryKind::Heap) t.heap_in_use += p.bytes();
    }
    return sample;
}

MemoryReport read_report(Read mode) {
    JAGE_PROFILE_ZONE("memory.report", "core");
    MemoryReport r;
    const auto heap = read_heap(mode, &r.heap_source);
    std::vector<MemoryRow> device_rows;
    bool has_device = false;
    {
        JAGE_PROFILE_ZONE("memory.devices", "core");
        Sources& s = sources();
        std::lock_guard lock(s.mutex);
        if (s.footprint != nullptr) r.footprint = s.footprint();
        if (!s.devices.empty()) {
            has_device = true;
            r.device_source.clear();
            for (std::size_t i = 0; i < s.devices.size(); ++i) {
                const DeviceEntry& e = s.devices[i];
                if (static_cast<std::uint8_t>(e.memory_model) > static_cast<std::uint8_t>(r.device_memory_model))
                    r.device_memory_model = e.memory_model;
                if (e.allocated != nullptr) {
                    bool dup = false;
                    if (e.counter_id != 0)
                        for (std::size_t j = 0; j < i; ++j)
                            if (s.devices[j].allocated != nullptr && s.devices[j].counter_id == e.counter_id) { dup = true; break; }
                    if (!dup) r.device_allocated += e.allocated(e.user);
                }
                if (e.rows != nullptr) e.rows(e.user, device_rows);
                bool seen_source = false;
                for (std::size_t j = 0; j < i; ++j)
                    if (s.devices[j].source == e.source) { seen_source = true; break; }
                if (!seen_source) {
                    if (!r.device_source.empty()) r.device_source += ", ";
                    r.device_source += e.source;
                }
            }
            if (r.device_source.empty()) r.device_source = "none";
        }
    }
    std::uint64_t named_heap = 0, named_device = 0;
    for (const MemoryPool& p : memory_pools()) {
        if (!heap && p.kind == MemoryKind::Kept) continue;
        MemoryRow row{std::string(p.name), std::string(p.subsystem), std::string(p.rule), p.kind, p.bytes != nullptr ? p.bytes() : 0, 1, false, 0};
        if (p.kind == MemoryKind::Heap) named_heap += row.bytes;
        else if (p.kind == MemoryKind::Committed) r.committed += row.bytes;
        else if (p.kind == MemoryKind::Device) named_device += row.bytes;
        r.rows.push_back(std::move(row));
    }
    for (MemoryRow& row : device_rows) {
        row.kind = MemoryKind::Device;
        named_device += row.bytes;
        bool merged = false;
        for (MemoryRow& existing : r.rows) {
            if (existing.kind == MemoryKind::Device && existing.name == row.name && existing.deferred == row.deferred && existing.texture == row.texture && existing.subsystem == row.subsystem) {
                existing.bytes += row.bytes;
                existing.count += row.count;
                existing.transient_reserved += row.transient_reserved;
                merged = true;
                break;
            }
        }
        if (!merged) r.rows.push_back(std::move(row));
    }
    std::sort(r.rows.begin(), r.rows.end(), [](const MemoryRow& a, const MemoryRow& b) {
        if (a.bytes != b.bytes) return a.bytes > b.bytes;
        if (a.name != b.name) return a.name < b.name;
        return a.deferred != b.deferred ? a.deferred < b.deferred : a.texture < b.texture;
    });
    r.heap_in_use = heap.value_or(named_heap);
    if (!heap) r.heap_source = kNamedHeap;
    else r.rows.push_back(MemoryRow{"heap (not named)", "", "the heap in use that no pool names", MemoryKind::Heap, r.heap_in_use > named_heap ? r.heap_in_use - named_heap : 0, 1, false, 0});
    if (has_device || r.device_allocated != 0 || named_device != 0)
        r.rows.push_back(MemoryRow{"device (not named)", "", "the device's allocations that no resource names", MemoryKind::Device, r.device_allocated > named_device ? r.device_allocated - named_device : 0, 1, false, 0});
    return r;
}
}  // namespace

MemoryReport memory_report() { return read_report(Read::Report); }

MemoryReport profile_memory_report() { return read_report(Read::Profile); }

MemoryTotals memory_totals() noexcept { return read_totals(Read::Report).totals; }

void profile_memory_counters() noexcept {
    const auto sample = read_totals(Read::Profile);
    const auto& totals = sample.totals;
    counter(sample.named_only ? "memory.named_heap_bytes" : "memory.heap_bytes", "memory", static_cast<std::int64_t>(totals.heap_in_use));
    counter("memory.committed_bytes", "memory", static_cast<std::int64_t>(totals.committed));
    counter("memory.device_bytes", "memory", static_cast<std::int64_t>(totals.device_allocated));
    if (!sample.named_only) counter("memory.engine_owned_bytes", "memory", static_cast<std::int64_t>(totals.engine_owned()));
    else if (sample.footprint) counter("memory.footprint_bytes", "memory", static_cast<std::int64_t>(sample.footprint));
}

}  // namespace jage::core
