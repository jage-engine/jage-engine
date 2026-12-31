// core.memory (manual 02, "Memory pools"): registered pools, the heap and footprint sources, the rows that add up to the totals.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace c = jage::core;

namespace {
std::atomic<std::uint64_t> g_test_pool{0};
std::atomic<std::uint64_t> g_test_committed{0};
constexpr std::uint64_t kMiB = 1u << 20;
}  // namespace

JAGE_MEMORY_POOL("test-pool", "core", "the test's own block", c::MemoryKind::Heap, []() noexcept -> std::uint64_t { return g_test_pool.load(); });
JAGE_MEMORY_POOL("test-committed", "core", "committed virtual pages the test owns", c::MemoryKind::Committed, []() noexcept -> std::uint64_t { return g_test_committed.load(); });
JAGE_MEMORY_POOL("test-mapping", "core", "a file mapping the test names", c::MemoryKind::Mapped, []() noexcept -> std::uint64_t { return 5 * kMiB; });

namespace {
const c::MemoryRow* row(const c::MemoryReport& r, std::string_view name) {
    for (const c::MemoryRow& x : r.rows)
        if (x.name == name) return &x;
    return nullptr;
}

// Restores the platform's heap and footprint sources after a case overrides them.
struct ScopedMemorySources {
    c::HeapSource previous;
    [[nodiscard]] ScopedMemorySources(c::MemoryBytesFn heap, std::string_view heap_source, c::MemoryBytesFn footprint, c::HeapSampling sampling = c::HeapSampling::Allowed)
        : previous(c::exchange_heap_source({heap, std::string(heap_source), sampling})) {
        c::set_footprint_source(footprint);
    }
    ~ScopedMemorySources() noexcept {
        c::exchange_heap_source(std::move(previous));
        c::set_footprint_source(&jage::platform::resident_bytes);
    }
    ScopedMemorySources(const ScopedMemorySources&) = delete;
    ScopedMemorySources& operator=(const ScopedMemorySources&) = delete;
};
}  // namespace

JAGE_TEST(memory, automatic_samples_never_walk_a_heap_that_stops_allocations) {
    const c::ProfilerConsumer consumer;
    c::reset();
    static int reads;
    reads = 0;
    ScopedMemorySources sources([]() noexcept -> std::uint64_t { ++reads; return 100 * kMiB; }, "exclusive heap",
                                []() noexcept -> std::uint64_t { return 200 * kMiB; }, c::HeapSampling::BlocksAllocations);
    if (sources.previous.name == "HeapSummary") JAGE_CHECK(sources.previous.sampling == c::HeapSampling::BlocksAllocations);
    g_test_pool.store(3 * kMiB);
    g_test_committed.store(kMiB);
    const c::MemoryDeviceSource device("preview", [](void*) noexcept -> std::uint64_t { return 4 * kMiB; }, nullptr, nullptr, c::DeviceMemoryModel::SeparateDeviceMemory);
    const auto sample = c::profile_memory_report();
    c::profile_memory_counters();
    const int automatic = reads;
    JAGE_CHECK(automatic == 0);
    JAGE_CHECK(sample.heap_source == c::kNamedHeap && sample.footprint == 200 * kMiB);
    JAGE_CHECK(row(sample, "heap-kept") == nullptr && row(sample, "heap (not named)") == nullptr);
    JAGE_CHECK(row(sample, "test-pool") != nullptr && row(sample, "test-pool")->bytes == 3 * kMiB);
    JAGE_CHECK(c::latest_value("memory.named_heap_bytes", true) == static_cast<std::int64_t>(sample.heap_in_use));
    JAGE_CHECK(c::latest_value("memory.footprint_bytes", true) == 200 * kMiB);
    JAGE_CHECK(c::latest_value("memory.committed_bytes", true) == kMiB && c::latest_value("memory.device_bytes", true) == 4 * kMiB);
    JAGE_CHECK(c::latest_value("memory.heap_bytes", true) == -1 && c::latest_value("memory.engine_owned_bytes", true) == -1);
    const auto report = c::memory_report();
    JAGE_CHECK(report.heap_in_use == 100 * kMiB && report.heap_source == "exclusive heap" && row(report, "heap-kept") != nullptr);
    JAGE_CHECK(c::memory_totals().engine_owned() == 105 * kMiB);
    std::printf("    heap reads in automatic samples %d, in explicit reports %d\n", automatic, reads - automatic);
    JAGE_CHECK(reads - automatic == 2);
    g_test_pool.store(0);
    g_test_committed.store(0);
}

JAGE_TEST(memory, a_registered_pool_shows_its_bytes_and_the_heap_rows_add_up_to_the_heap_in_use) {
    const c::MemoryReport live = c::memory_report();
    JAGE_CHECK(live.heap_source != "unknown" && live.heap_in_use > 0 && live.footprint > 0);
    {
        ScopedMemorySources sources([]() noexcept -> std::uint64_t { return 100 * kMiB; }, "test heap", []() noexcept -> std::uint64_t { return 300 * kMiB; });
        g_test_pool.store(3 * kMiB);
        const c::MemoryReport r = c::memory_report();
        const c::MemoryRow* pool = row(r, "test-pool");
        JAGE_CHECK(pool != nullptr && pool->bytes == 3 * kMiB && pool->kind == c::MemoryKind::Heap && pool->subsystem == "core" && pool->rule == "the test's own block");
        JAGE_CHECK(row(r, "profiler-rings") != nullptr);
        std::uint64_t heap = 0;
        for (const c::MemoryRow& x : r.rows)
            if (x.kind == c::MemoryKind::Heap) heap += x.bytes;
        JAGE_CHECK(heap == r.heap_in_use && r.heap_in_use == 100 * kMiB);
        const c::MemoryRow* mapping = row(r, "test-mapping");
        JAGE_CHECK(mapping != nullptr && mapping->kind == c::MemoryKind::Mapped && mapping->bytes == 5 * kMiB);
        JAGE_CHECK(r.engine_owned() == 100 * kMiB && r.footprint == 300 * kMiB && r.heap_source == "test heap" && r.device_source == "none");
        JAGE_CHECK(row(r, "device (not named)") == nullptr);
        for (std::size_t i = 1; i + 1 < r.rows.size(); ++i) JAGE_CHECK(r.rows[i - 1].bytes >= r.rows[i].bytes);  // largest first, the rest last
        JAGE_CHECK(r.rows.back().name == "heap (not named)");
        JAGE_CHECK(c::memory_pool_registry.refused() == 0 && c::memory_pools().size() >= 3);
        g_test_pool.store(0);
    }
    const c::MemoryReport restored = c::memory_report();
    JAGE_CHECK(restored.heap_source == live.heap_source && restored.heap_in_use > 0 && restored.footprint > 0);
}

JAGE_TEST(memory, a_share_counts_for_its_owner_and_leaves_the_pool_with_it) {
    std::atomic<std::uint64_t> total{0};
    {
        c::MemoryShare a(total);
        a.set(100);
        c::MemoryShare copy = a, moved = std::move(a);
        JAGE_CHECK(total.load() == 200 && copy.bytes() == 100 && moved.bytes() == 100);
        copy.set(30);
        moved = copy;
        JAGE_CHECK(total.load() == 60);
        copy = c::MemoryShare(total);
        JAGE_CHECK(total.load() == 30);
    }
    JAGE_CHECK(total.load() == 0);
    const std::string inside = "a", outside(1000, 'x');
    JAGE_CHECK(c::held_bytes(inside) == 0 && c::held_bytes(outside) >= 1001 && c::held_bytes(std::vector<std::uint32_t>(10)) == 40);
    c::json::Value tree(c::json::Array{});
    for (int i = 0; i < 10; ++i) tree.as_array().push_back(c::json::Value(c::json::Object{{"text", c::json::Value(outside)}}));
    JAGE_CHECK(tree.held_bytes() >= 10 * (1001 + sizeof(c::json::Value)) && tree.held_bytes() < 20 * 1001);
}

JAGE_TEST(memory, what_the_allocator_keeps_reserved_has_a_row_beside_the_heap) {
    const c::MemoryReport r = c::memory_report();
    const c::MemoryRow* kept = row(r, "heap-kept");
    JAGE_CHECK(kept != nullptr && kept->kind == c::MemoryKind::Kept && c::memory_kind_name(kept->kind) == "kept");
    JAGE_CHECK(kept == nullptr || r.engine_owned() == r.heap_in_use + r.committed + r.device_allocated);
}

JAGE_TEST(memory, without_a_heap_source_the_report_names_it_unknown_and_counts_no_heap) {
    ScopedMemorySources sources(nullptr, "ignored", nullptr);
    const c::MemoryReport r = c::memory_report();
    JAGE_CHECK(r.heap_in_use == 0 && r.heap_source == "unknown" && r.engine_owned() == 0);
    const c::MemoryRow* rest = row(r, "heap (not named)");
    JAGE_CHECK(rest != nullptr && rest->bytes == 0);
}

JAGE_TEST(memory, a_memory_device_source_adds_device_rows_and_unregisters_on_destruction) {
    ScopedMemorySources sources([]() noexcept -> std::uint64_t { return 20 * kMiB; }, "test heap", []() noexcept -> std::uint64_t { return 120 * kMiB; });
    struct FakeDevice {
        std::uint64_t allocated = 40 * kMiB;
    } fake;
    {
        c::MemoryDeviceSource src(
            "test-device",
            [](void* u) noexcept -> std::uint64_t { return static_cast<const FakeDevice*>(u)->allocated; },
            [](void*, std::vector<c::MemoryRow>& out) {
                out.push_back(c::MemoryRow{"shadow-atlas", "rhi", "graphics device resource", c::MemoryKind::Device, 16 * kMiB, 1, false, 0});
                out.push_back(c::MemoryRow{"frame-ubo", "rhi", "graphics device resource", c::MemoryKind::Device, 4 * kMiB, 2, true, 0});
            },
            &fake, c::DeviceMemoryModel::UnifiedFootprint);
        const c::MemoryReport r = c::memory_report();
        JAGE_CHECK(r.device_allocated == 40 * kMiB && r.device_source == "test-device");
        JAGE_CHECK(r.engine_owned() == 60 * kMiB);
        const c::MemoryRow* atlas = row(r, "shadow-atlas");
        const c::MemoryRow* ubo = row(r, "frame-ubo");
        const c::MemoryRow* rest = row(r, "device (not named)");
        JAGE_CHECK(atlas != nullptr && atlas->bytes == 16 * kMiB && atlas->count == 1 && !atlas->deferred);
        JAGE_CHECK(ubo != nullptr && ubo->bytes == 4 * kMiB && ubo->count == 2 && ubo->deferred);
        JAGE_CHECK(rest != nullptr && rest->bytes == 20 * kMiB && rest->kind == c::MemoryKind::Device);
        std::uint64_t device_sum = 0;
        for (const c::MemoryRow& x : r.rows)
            if (x.kind == c::MemoryKind::Device) device_sum += x.bytes;
        JAGE_CHECK(device_sum == 40 * kMiB);
        const c::MemoryTotals totals = c::memory_totals();
        JAGE_CHECK(totals.heap_in_use == 20 * kMiB && totals.device_allocated == 40 * kMiB && totals.engine_owned() == 60 * kMiB);
    }
    const c::MemoryReport after = c::memory_report();
    JAGE_CHECK(after.device_allocated == 0 && after.device_source == "none" && row(after, "device (not named)") == nullptr);
}

JAGE_TEST(memory, two_device_sources_deduplicate_shared_counter_ids_and_sum_distinct_ones) {
    ScopedMemorySources sources([]() noexcept -> std::uint64_t { return 10 * kMiB; }, "test heap", []() noexcept -> std::uint64_t { return 200 * kMiB; });
    struct FakeDevice {
        std::uint64_t allocated = 0;
    };
    FakeDevice shared_a{40 * kMiB}, shared_b{40 * kMiB}, other_gpu{10 * kMiB}, unique_a{6 * kMiB}, unique_b{7 * kMiB};
    const auto alloc_fn = [](void* u) noexcept -> std::uint64_t { return static_cast<const FakeDevice*>(u)->allocated; };
    {
        c::MemoryDeviceSource src_a(
            "shared-counter", alloc_fn,
            [](void*, std::vector<c::MemoryRow>& out) {
                out.push_back(c::MemoryRow{"shadow-atlas", "rhi", "graphics device resource", c::MemoryKind::Device, 16 * kMiB, 1, false, 0});
                out.push_back(c::MemoryRow{"shared-buf", "rhi", "graphics device resource", c::MemoryKind::Device, 2 * kMiB, 1, false, 0});
            },
            &shared_a, c::DeviceMemoryModel::UnifiedFootprint, 0x101);
        c::MemoryDeviceSource src_b(
            "shared-counter", alloc_fn,
            [](void*, std::vector<c::MemoryRow>& out) {
                out.push_back(c::MemoryRow{"shared-buf", "rhi", "graphics device resource", c::MemoryKind::Device, 3 * kMiB, 2, false, 0});
                out.push_back(c::MemoryRow{"viewport-rt", "rhi", "graphics device resource", c::MemoryKind::Device, 5 * kMiB, 1, false, 0});
            },
            &shared_b, c::DeviceMemoryModel::UnifiedFootprint, 0x101);
        const c::MemoryReport r = c::memory_report();
        JAGE_CHECK(r.device_allocated == 40 * kMiB && r.device_source == "shared-counter");
        JAGE_CHECK(r.engine_owned() == 50 * kMiB);
        const c::MemoryRow* merged = row(r, "shared-buf");
        const c::MemoryRow* atlas = row(r, "shadow-atlas");
        const c::MemoryRow* viewport = row(r, "viewport-rt");
        const c::MemoryRow* rest = row(r, "device (not named)");
        JAGE_CHECK(merged != nullptr && merged->bytes == 5 * kMiB && merged->count == 3);
        JAGE_CHECK(atlas != nullptr && atlas->bytes == 16 * kMiB && viewport != nullptr && viewport->bytes == 5 * kMiB);
        JAGE_CHECK(rest != nullptr && rest->bytes == 14 * kMiB);
        const c::MemoryTotals t = c::memory_totals();
        JAGE_CHECK(t.device_allocated == 40 * kMiB && t.engine_owned() == 50 * kMiB);

        c::MemoryDeviceSource src_other(
            "shared", alloc_fn,
            [](void*, std::vector<c::MemoryRow>& out) {
                out.push_back(c::MemoryRow{"aux-rt", "rhi", "graphics device resource", c::MemoryKind::Device, 4 * kMiB, 1, false, 0});
            },
            &other_gpu, c::DeviceMemoryModel::UnifiedFootprint, 0x202);
        c::MemoryDeviceSource src_u1("unique-counter", alloc_fn, nullptr, &unique_a, c::DeviceMemoryModel::SeparateDeviceMemory, 0);
        c::MemoryDeviceSource src_u2("unique-counter", alloc_fn, nullptr, &unique_b, c::DeviceMemoryModel::SeparateDeviceMemory, 0);
        const c::MemoryReport all = c::memory_report();
        JAGE_CHECK(all.device_allocated == 63 * kMiB);
        JAGE_CHECK(all.device_source == "shared-counter, shared, unique-counter");
        JAGE_CHECK(all.engine_owned() == 73 * kMiB);
        const c::MemoryTotals tall = c::memory_totals();
        JAGE_CHECK(tall.device_allocated == 63 * kMiB && tall.engine_owned() == 73 * kMiB);
    }
    JAGE_CHECK(c::memory_totals().device_allocated == 0);
}

JAGE_TEST(memory, a_committed_pool_counts_into_engine_owned_while_mapped_does_not) {
    ScopedMemorySources sources([]() noexcept -> std::uint64_t { return 10 * kMiB; }, "test heap", []() noexcept -> std::uint64_t { return 100 * kMiB; });
    g_test_committed.store(7 * kMiB);
    struct FakeDevice {
        std::uint64_t allocated = 20 * kMiB;
    } fake;
    c::MemoryDeviceSource src("test-device", [](void* u) noexcept -> std::uint64_t { return static_cast<const FakeDevice*>(u)->allocated; }, nullptr, &fake, c::DeviceMemoryModel::UnifiedFootprint);
    const c::MemoryReport r = c::memory_report();
    const c::MemoryRow* committed = row(r, "test-committed");
    JAGE_CHECK(committed != nullptr && committed->kind == c::MemoryKind::Committed && committed->bytes == 7 * kMiB);
    JAGE_CHECK(c::memory_kind_name(c::MemoryKind::Committed) == "committed");
    JAGE_CHECK(r.committed == 7 * kMiB && r.engine_owned() == 37 * kMiB);
    const c::MemoryTotals t = c::memory_totals();
    JAGE_CHECK(t.committed == 7 * kMiB && t.engine_owned() == 37 * kMiB);
    g_test_committed.store(0);
}

JAGE_TEST(memory, driver_floor_handles_lavapipe_software_separate_unified_and_underflow) {
    for (const c::DeviceMemoryModel m : {c::DeviceMemoryModel::None, c::DeviceMemoryModel::UnifiedFootprint, c::DeviceMemoryModel::SeparateDeviceMemory, c::DeviceMemoryModel::SoftwareHostMemory}) {
        c::DeviceMemoryModel parsed = c::DeviceMemoryModel::None;
        JAGE_CHECK(c::device_memory_model_from_name(c::device_memory_model_name(m), parsed) && parsed == m);
    }
    c::DeviceMemoryModel bogus = c::DeviceMemoryModel::UnifiedFootprint;
    JAGE_CHECK(!c::device_memory_model_from_name("bogus", bogus) && bogus == c::DeviceMemoryModel::UnifiedFootprint);

    ScopedMemorySources sources([]() noexcept -> std::uint64_t { return 41'936'736; }, "mallinfo2", []() noexcept -> std::uint64_t { return 116'154'368; });
    {
        const c::MemoryReport no_dev = c::memory_report();
        JAGE_CHECK(no_dev.device_memory_model == c::DeviceMemoryModel::None);
        const c::DriverFloor f = c::compute_driver_floor(no_dev);
        JAGE_CHECK(!f.measured && f.bytes == 0 && f.reason == "no_device");
    }
    struct FakeDevice {
        std::uint64_t allocated = 0;
    };
    const auto alloc_fn = [](void* u) noexcept -> std::uint64_t { return static_cast<const FakeDevice*>(u)->allocated; };
    {
        FakeDevice lavapipe{134'217'728};
        c::MemoryDeviceSource src("vkAllocateMemory", alloc_fn, nullptr, &lavapipe, c::DeviceMemoryModel::SoftwareHostMemory, 0);
        const c::MemoryReport r = c::memory_report();
        JAGE_CHECK(r.device_memory_model == c::DeviceMemoryModel::SoftwareHostMemory);
        JAGE_CHECK(r.engine_owned() == 176'154'464 && r.footprint == 116'154'368);
        const c::DriverFloor f = c::compute_driver_floor(r);
        JAGE_CHECK(!f.measured && f.bytes == 0 && f.reason == "software_host_memory_device");
    }
    {
        FakeDevice discrete{134'217'728};
        c::MemoryDeviceSource src("vkAllocateMemory", alloc_fn, nullptr, &discrete, c::DeviceMemoryModel::SeparateDeviceMemory, 0);
        const c::MemoryReport r = c::memory_report();
        JAGE_CHECK(r.device_memory_model == c::DeviceMemoryModel::SeparateDeviceMemory);
        const c::DriverFloor f = c::compute_driver_floor(r);
        JAGE_CHECK(!f.measured && f.bytes == 0 && f.reason == "footprint_excludes_device_memory");
    }
    c::set_heap_source([]() noexcept -> std::uint64_t { return 14'638'592; }, "malloc_zone_statistics");
    c::set_footprint_source([]() noexcept -> std::uint64_t { return 109'265'544; });
    {
        FakeDevice metal{2'326'528};
        c::MemoryDeviceSource src("MTLDevice.currentAllocatedSize", alloc_fn, nullptr, &metal, c::DeviceMemoryModel::UnifiedFootprint, 1);
        const c::MemoryReport r = c::memory_report();
        JAGE_CHECK(r.device_memory_model == c::DeviceMemoryModel::UnifiedFootprint);
        const c::DriverFloor f = c::compute_driver_floor(r);
        JAGE_CHECK(f.measured && f.bytes == 92'300'424 && f.reason == "measured");
    }
    c::set_footprint_source([]() noexcept -> std::uint64_t { return 16'965'120; });
    {
        FakeDevice metal{2'326'528};
        c::MemoryDeviceSource src("MTLDevice.currentAllocatedSize", alloc_fn, nullptr, &metal, c::DeviceMemoryModel::UnifiedFootprint, 1);
        const c::DriverFloor tie = c::compute_driver_floor(c::memory_report());
        JAGE_CHECK(!tie.measured && tie.bytes == 0 && tie.reason == "footprint_below_engine_owned");
    }
    c::set_footprint_source([]() noexcept -> std::uint64_t { return 10'000'000; });
    {
        FakeDevice metal{2'326'528};
        c::MemoryDeviceSource src("MTLDevice.currentAllocatedSize", alloc_fn, nullptr, &metal, c::DeviceMemoryModel::UnifiedFootprint, 1);
        const c::DriverFloor under = c::compute_driver_floor(c::memory_report());
        JAGE_CHECK(!under.measured && under.bytes == 0 && under.reason == "footprint_below_engine_owned");
    }
}

JAGE_TEST(memory, two_device_sources_merge_device_memory_model_independent_of_registration_order) {
    const std::string live_heap_source = c::memory_report().heap_source;
    JAGE_CHECK(live_heap_source != "unknown");
    {
        ScopedMemorySources sources([]() noexcept -> std::uint64_t { return 10 * kMiB; }, "test heap", []() noexcept -> std::uint64_t { return 200 * kMiB; });
        struct FakeDevice {
            std::uint64_t allocated = 16 * kMiB;
        } a, b;
        const auto alloc_fn = [](void* u) noexcept -> std::uint64_t { return static_cast<const FakeDevice*>(u)->allocated; };
        const auto check_pair = [&](c::DeviceMemoryModel m1, c::DeviceMemoryModel m2, c::DeviceMemoryModel want, std::string_view reason) {
            c::MemoryReport r12, r21;
            {
                c::MemoryDeviceSource s1("dev-a", alloc_fn, nullptr, &a, m1, 0);
                c::MemoryDeviceSource s2("dev-b", alloc_fn, nullptr, &b, m2, 0);
                r12 = c::memory_report();
            }
            {
                c::MemoryDeviceSource s2("dev-b", alloc_fn, nullptr, &b, m2, 0);
                c::MemoryDeviceSource s1("dev-a", alloc_fn, nullptr, &a, m1, 0);
                r21 = c::memory_report();
            }
            JAGE_CHECK(r12.device_memory_model == want && r21.device_memory_model == want);
            const c::DriverFloor f12 = c::compute_driver_floor(r12);
            const c::DriverFloor f21 = c::compute_driver_floor(r21);
            JAGE_CHECK(!f12.measured && !f21.measured && f12.bytes == 0 && f21.bytes == 0 && f12.reason == reason && f21.reason == reason);
        };
        check_pair(c::DeviceMemoryModel::UnifiedFootprint, c::DeviceMemoryModel::SeparateDeviceMemory, c::DeviceMemoryModel::SeparateDeviceMemory, "footprint_excludes_device_memory");
        check_pair(c::DeviceMemoryModel::SeparateDeviceMemory, c::DeviceMemoryModel::SoftwareHostMemory, c::DeviceMemoryModel::SoftwareHostMemory, "software_host_memory_device");
        check_pair(c::DeviceMemoryModel::UnifiedFootprint, c::DeviceMemoryModel::SoftwareHostMemory, c::DeviceMemoryModel::SoftwareHostMemory, "software_host_memory_device");
    }
    const c::MemoryReport after = c::memory_report();
    JAGE_CHECK(after.heap_source == live_heap_source && after.heap_in_use > 0 && after.footprint > 0);
}
