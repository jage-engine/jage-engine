#include "jage/core/profiler.hpp"
#include "jage/core/zone_table.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

#include <atomic>
#include <cstdio>
#include <list>
#include <optional>
#include <thread>

JAGE_TEST(profiler, zones_record_name_depth_frame_and_order) {
    jage::core::reset();
    {
        JAGE_PROFILE_ZONE("outer", "test");
        { JAGE_PROFILE_ZONE("inner", "test"); }
    }
    jage::core::mark_frame();
    { JAGE_PROFILE_ZONE("next", "test"); }
    const auto c = jage::core::capture();
    JAGE_CHECK(c.zones.size() == 3);
    JAGE_CHECK(c.zones[0].name == "inner" && c.zones[0].depth == 1 && c.zones[0].frame == 0);
    JAGE_CHECK(c.zones[1].name == "outer" && c.zones[1].depth == 0);
    JAGE_CHECK(c.zones[1].start <= c.zones[0].start && c.zones[1].end >= c.zones[0].end);
    JAGE_CHECK(c.zones[2].name == "next" && c.zones[2].frame == 1);
    JAGE_CHECK(c.frame == 1);
}

JAGE_TEST(profiler, an_open_zone_takes_its_name_when_it_is_known_and_no_other_does) {
    jage::core::reset();
    JAGE_CHECK(!jage::core::name_zone("part", "early"));
    jage::core::begin_zone("part", "test");
    JAGE_CHECK(!jage::core::name_zone("other", "wrong"));
    jage::core::begin_zone("inner", "test");
    JAGE_CHECK(!jage::core::name_zone("part", "through"));
    jage::core::end_zone();
    JAGE_CHECK(jage::core::name_zone("part", "known"));
    jage::core::end_zone();
    const auto c = jage::core::capture();
    JAGE_CHECK(c.zones.size() == 2 && c.zones[0].name == "inner" && c.zones[1].name == "known");
}

JAGE_TEST(profiler, a_capture_on_another_thread_has_its_own_zone_and_counter_storage) {
    jage::core::reset();
    jage::core::record_zone("held", "test", 10, 20);
    jage::core::counter("held", "test", 42);
    const auto held = jage::core::capture();
    bool separate = false;
    jage::test::Thread reader([&] {
        const auto other = jage::core::capture();
        separate = other.zones.size() == 1 && other.counters.size() == 1 &&
                   other.zones.data() != held.zones.data() && other.counters.data() != held.counters.data();
    });
    reader.join();
    JAGE_CHECK(separate);
    JAGE_CHECK(held.zones.size() == 1 && held.zones.front().name == "held");
    JAGE_CHECK(held.counters.size() == 1 && held.counters.front().value == 42);
}

JAGE_TEST(profiler, every_thread_has_its_own_ring) {
    jage::core::reset();
    jage::test::Thread t([] { JAGE_PROFILE_ZONE("worker", "test"); });
    t.join();
    { JAGE_PROFILE_ZONE("main", "test"); }
    const auto c = jage::core::capture();
    JAGE_CHECK(c.zones.size() == 2);
    JAGE_CHECK(c.zones[0].thread != c.zones[1].thread);
}

// a reset while another thread is inside a zone: that thread's open zone survives and is recorded when it ends, after the reset, in the
// frame it ends in
JAGE_TEST(profiler, reset_beside_a_thread_inside_a_zone_keeps_its_zone) {
    jage::core::reset();
    for (int i = 0; i < 3; ++i) jage::core::mark_frame();
    std::atomic<int> step{0};
    jage::test::Thread t([&] {
        { JAGE_PROFILE_ZONE("before", "test"); }
        JAGE_PROFILE_ZONE("across", "test");
        step.store(1, std::memory_order_release);
        for (const jage::test::HangDeadline deadline; step.load(std::memory_order_acquire) != 2 && deadline.open();) std::this_thread::yield();
    });
    for (const jage::test::HangDeadline deadline; step.load(std::memory_order_acquire) != 1 && deadline.open();) std::this_thread::yield();
    jage::core::reset();
    step.store(2, std::memory_order_release);
    t.join();
    const auto c = jage::core::capture();
    bool across = false, before = false;
    for (const jage::core::Zone& z : c.zones) {
        across = across || (z.name == "across" && z.depth == 0 && z.end >= z.start && z.frame == 0);
        before = before || z.name == "before";
    }
    JAGE_CHECK(across);
    JAGE_CHECK(!before);
}

JAGE_TEST(profiler, ring_keeps_the_newest_zones) {
    jage::core::reset();
    for (int i = 0; i < 5000; ++i) { JAGE_PROFILE_ZONE("z", "test"); }
    const auto c = jage::core::capture();
    JAGE_CHECK(c.zones.size() == jage::core::kZonesPerThread);
}

JAGE_TEST(profiler, latest_value_reads_the_newest_sample_of_a_name_in_place) {
    jage::core::reset();
    jage::core::counter("draws", "test", 3);
    jage::core::mark_frame();
    jage::test::Thread t([] { jage::core::counter("draws", "test", 7); });
    t.join();
    jage::core::counter("other", "test", 1);
    jage::core::record_zone("frame", "test", 100, 130);
    jage::core::record_zone("frame", "test", 200, 245);
    JAGE_CHECK(jage::core::latest_value("draws", true) == 7);    // the other thread's sample is a frame newer
    JAGE_CHECK(jage::core::latest_value("frame", false) == 45);  // the zone that ended last
    JAGE_CHECK(jage::core::latest_value("absent", true) == -1);
}

// Bug: a reader took entries of another thread's full ring while that thread wrote over them, half an old entry and half a new one.
JAGE_TEST(profiler, readers_beside_a_thread_that_records_take_whole_entries_in_order) {
    namespace core = jage::core;
    core::reset();
    // Three names change the text and length in each slot on every lap.
    static constexpr char labels[3][24] = {"beside", "another-longer-name", "third"};
    constexpr std::string_view names[3] = {labels[0], labels[1], labels[2]};
    std::atomic<std::uint64_t> laps{0};
    std::atomic<bool> stop{false}, idle{false}, leave{false};
    jage::test::Thread writer([&] {
        for (std::int64_t n = 0; !stop.load(std::memory_order_relaxed); ++n) {
            const std::string_view name = names[n % 3];
            core::counter(name, "test", n);
            core::record_zone(name, "test", n, n + static_cast<std::int64_t>(name.size()));
            if (n % static_cast<std::int64_t>(core::kCountersPerThread) == 0) laps.fetch_add(1, std::memory_order_release);
        }
        idle.store(true, std::memory_order_release);
        while (!leave.load(std::memory_order_acquire)) std::this_thread::yield();
    });
    while (laps.load(std::memory_order_acquire) < 3) std::this_thread::yield();
    std::uint64_t torn = 0, out_of_order = 0;
    std::size_t counters = 0, zones = 0;
    const auto look = [&] {
        counters = zones = 0;
        std::int64_t before = -1;
        const core::Capture c = core::capture();
        for (const core::CounterSample& s : c.counters) {
            if (s.subsystem != "test") continue;
            torn += s.value < 0 || s.name != names[s.value % 3] ? 1 : 0;
            out_of_order += before >= 0 && s.value != before + 1 ? 1 : 0;
            before = s.value;
            ++counters;
        }
        before = -1;
        for (const core::Zone& z : c.zones) {
            if (z.subsystem != "test") continue;
            torn += z.start < 0 || z.name != names[z.start % 3] || z.end - z.start != static_cast<std::int64_t>(z.name.size()) ? 1 : 0;
            out_of_order += before >= 0 && z.start != before + 1 ? 1 : 0;
            before = z.start;
            ++zones;
        }
    };
    for (int i = 0; i < 40; ++i) {
        look();
        JAGE_CHECK(core::latest_value("absent", true) == -1 && core::latest_value("absent", false) == -1);
        const std::int64_t value = core::latest_value(names[0], true), length = core::latest_value(names[1], false);
        JAGE_CHECK(value % 3 == 0 || value == -1);
        JAGE_CHECK(length == static_cast<std::int64_t>(names[1].size()) || length == -1);
        core::ZoneTable table;
        (void)table.collect(0, 1);
        for (const auto& row : table.rows()) {
            JAGE_CHECK(row.path == names[0] || row.path == names[1] || row.path == names[2]);
            JAGE_CHECK(row.mean_ns == static_cast<double>(row.path.size()) * row.calls_per_frame);
        }
    }
    stop.store(true, std::memory_order_relaxed);
    while (!idle.load(std::memory_order_acquire)) std::this_thread::yield();
    look();
    std::printf("    %llu torn, %llu out of order; at rest %zu counters and %zu zones of the other thread\n", static_cast<unsigned long long>(torn), static_cast<unsigned long long>(out_of_order), counters, zones);
    JAGE_CHECK(torn == 0 && out_of_order == 0);
    JAGE_CHECK(counters == core::kCountersPerThread - 1 && zones == core::kZonesPerThread - 1);
    JAGE_CHECK(core::latest_value(names[0], true) % 3 == 0);
    JAGE_CHECK(core::latest_value(names[1], false) == static_cast<std::int64_t>(names[1].size()));
    leave.store(true, std::memory_order_release);
    writer.join();
}

// A built player without the development mark has no consumer: it allocates no thread ring and records nothing until one attaches.
JAGE_TEST(profiler, rings_wait_for_a_consumer_when_the_process_is_not_a_development_one) {
    namespace core = jage::core;
    core::reset();
    std::list<core::PreparedThread> held;  // takes every ring an ended thread left, so the next one is a new one
    for (const std::size_t start = core::profiler_ring_bytes(); core::profiler_ring_bytes() == start;) held.emplace_back();
    core::set_profiler_always(false);
    const std::size_t before = core::profiler_ring_bytes();
    jage::test::Thread quiet([] {
        core::prepare_thread();
        JAGE_PROFILE_ZONE("quiet", "test");
        core::counter("quiet", "test", 1);
    });
    quiet.join();
    JAGE_CHECK(!core::profiler_recording() && core::profiler_consumers() == 0);
    JAGE_CHECK(core::profiler_ring_bytes() == before);
    {
        const core::ProfilerConsumer consumer;
        JAGE_CHECK(core::profiler_recording() && core::profiler_consumers() == 1);
        jage::test::Thread loud([] { JAGE_PROFILE_ZONE("loud", "test"); });
        loud.join();
        JAGE_CHECK(core::profiler_ring_bytes() >= before + sizeof(core::Zone) * core::kZonesPerThread);
        bool loud_found = false, quiet_found = false;
        for (const auto profile_snapshot = core::capture(); const core::Zone& z : profile_snapshot.zones) {
            loud_found = loud_found || z.name == "loud";
            quiet_found = quiet_found || z.name == "quiet";
        }
        JAGE_CHECK(loud_found && !quiet_found);
    }
    JAGE_CHECK(!core::profiler_recording() && core::profiler_consumers() == 0);
    core::set_profiler_always(true);
    JAGE_CHECK(core::profiler_recording());
}

JAGE_TEST(profiler, threads_that_end_leave_their_rings_to_the_next_ones) {
    namespace core = jage::core;
    core::reset();
    std::size_t bytes = 0;
    for (int i = 0; i < 8; ++i) {
        jage::test::Thread thread([] { JAGE_PROFILE_ZONE("short", "test"); });
        thread.join();
        const core::PreparedThread prepared;
        if (i == 0) bytes = core::profiler_ring_bytes();
    }
    JAGE_CHECK(core::profiler_ring_bytes() == bytes);
    std::size_t found = 0;
    for (const core::Capture shot = core::capture(); const core::Zone& z : shot.zones) found += z.name == "short" ? 1 : 0;
    JAGE_CHECK(found == 8);
}

JAGE_TEST(profiler, an_external_callback_binds_a_preallocated_ring) {
    namespace core = jage::core;
    core::reset();
    const core::PreparedThread prepared;
    const std::size_t bytes = core::profiler_ring_bytes();
    jage::test::Thread thread([&] {
        const core::PreparedThreadScope binding(prepared);
        core::record_zone("callback", "test", 1, 2);
    });
    thread.join();
    JAGE_CHECK(core::profiler_ring_bytes() == bytes);
    const auto capture = core::capture();
    JAGE_CHECK(capture.zones.size() == 1);
    JAGE_CHECK(capture.zones[0].name == "callback");
}

JAGE_TEST(profiler, a_zone_table_sums_each_path_per_frame_and_finds_dropped_zones) {
    namespace core = jage::core;
    core::reset();
    for (int f = 0; f < 4; ++f) {
        {
            JAGE_PROFILE_ZONE("frame", "test");
            {
                core::ZoneSequence part("a", "test");
                part.next("b");
            }
            if (f % 2 == 0) { JAGE_PROFILE_ZONE("c", "test"); }
        }
        core::mark_frame();
    }
    core::ZoneTable table;
    JAGE_CHECK(table.add(core::capture(), 0, 4));
    JAGE_CHECK(table.frames() == 4);
    const std::vector<core::ZoneRow> rows = table.rows();
    JAGE_CHECK(rows.size() == 4);
    if (rows.size() != 4) return;
    JAGE_CHECK(rows[0].path == "frame" && rows[0].depth == 0 && !rows[0].leaf && rows[0].calls_per_frame == 1.0);
    JAGE_CHECK(rows[1].path == "frame/a" && rows[1].depth == 1 && rows[1].leaf && rows[1].calls_per_frame == 1.0);
    JAGE_CHECK(rows[2].path == "frame/b" && rows[2].calls_per_frame == 1.0);
    JAGE_CHECK(rows[3].path == "frame/c" && rows[3].calls_per_frame == 0.5);
    JAGE_CHECK(rows[0].mean_ns >= rows[1].mean_ns + rows[2].mean_ns + rows[3].mean_ns && rows[0].self_ns >= 0);
    core::reset();
    for (int i = 0; i < 5000; ++i) { JAGE_PROFILE_ZONE("z", "test"); }
    core::ZoneTable dropped;
    JAGE_CHECK(!dropped.add(core::capture(), 0, 1));
}

JAGE_TEST(profiler, a_zone_report_detects_loss_in_another_ring_even_when_the_capture_holds_less_than_capacity) {
    namespace core = jage::core;
    const core::PreparedThread prepared;
    const auto record = [&](std::size_t count) {
        const core::PreparedThreadScope binding(prepared);
        for (std::size_t i = 0; i < count; ++i) core::record_zone("item", "test", 0, 1);
    };
    record(1);
    core::reset();
    record(core::kZonesPerThread - 1);
    core::ZoneTable fits, live;
    JAGE_CHECK(fits.add(core::capture(), 0, 1));
    JAGE_CHECK(live.collect(0, 1));
    record(1);
    core::mark_frame();
    core::record_zone("later", "test", 1, 2);
    const auto shot = core::capture();
    core::ZoneTable lost, later, late_reader;
    JAGE_CHECK(!lost.add(shot, 0, 1));
    JAGE_CHECK(later.add(shot, 1, 2));
    JAGE_CHECK(!late_reader.collect(0, 1));
    JAGE_CHECK(live.collect(0, 1));
}

JAGE_TEST(profiler, dense_frames_keep_every_zone_once_and_a_real_overrun_is_reported) {
    namespace core = jage::core;
    core::reset();
    core::ZoneTable table;
    for (int f = 0; f < 32; ++f) {
        {
            JAGE_PROFILE_ZONE("frame", "test");
            for (int i = 0; i < 400; ++i) core::record_zone("item", "test", 0, 1);
        }
        core::mark_frame();
        JAGE_CHECK(table.collect(2, core::current_frame()));
    }
    core::ZoneTable late;
    JAGE_CHECK(!late.add(core::capture(), 16, 32));
    JAGE_CHECK(table.collect(2, 32));
    const auto rows = table.rows();
    JAGE_CHECK(table.frames() == 30 && rows.size() == 2);
    if (rows.size() == 2) {
        JAGE_CHECK(rows[0].path == "frame" && rows[0].calls_per_frame == 1);
        JAGE_CHECK(rows[1].path == "frame/item" && rows[1].calls_per_frame == 400 && rows[1].p50_ns == 400);
    }
    for (std::size_t i = 0; i < core::kZonesPerThread; ++i) core::record_zone("fits", "test", 0, 1);
    JAGE_CHECK(table.collect(2, 33));
    core::mark_frame();
    for (std::size_t i = 0; i <= core::kZonesPerThread; ++i) core::record_zone("overflow", "test", 0, 1);
    JAGE_CHECK(!table.collect(2, 34));
}

JAGE_TEST(profiler, frame_intervals_show_only_their_own_nonzero_path_totals) {
    namespace core = jage::core;
    core::reset();
    core::ZoneTable table;
    core::record_zone("first", "test", 0, 1000000);
    core::mark_frame();
    core::record_zone("second", "test", 0, 2000000);
    core::record_zone("second", "test", 0, 3000000);
    core::mark_frame();
    JAGE_CHECK(table.collect(0, 2));
    const auto both = table.totals_ms(0, 2);
    const auto last = table.totals_ms(1, 2);
    JAGE_CHECK(both.find("first") != nullptr && both.find("first")->as_double() == 1);
    JAGE_CHECK(last.find("first") == nullptr && last.find("second") != nullptr && last.find("second")->as_double() == 5);
    JAGE_CHECK(table.totals_ms(1, 1).as_object().empty() && table.totals_ms(0, 3).as_object().empty());
}

JAGE_TEST(profiler, thread_cpu_keeps_the_parent_frame_and_excludes_other_threads_and_retrospective_zones) {
    namespace core = jage::core;
    core::reset();
    static thread_local core::Nanoseconds ticks;
    ticks = 0;
    core::ZoneCpuScope scope([]() noexcept { return ticks; });
    core::ZoneTable wall, cpu;
    core::begin_zone("frame", "test");
    ticks = 1'000'000;
    core::begin_zone("child", "test");
    ticks = 3'000'000;
    core::end_zone();
    core::mark_frame();
    JAGE_CHECK(wall.collect(0, 1, &cpu));
    JAGE_CHECK(cpu.rows().empty());
    std::thread worker([] { JAGE_PROFILE_ZONE("worker", "test"); });
    worker.join();
    core::record_zone("external", "test", 0, 1000000);
    ticks = 5'000'000;
    core::end_zone();
    core::mark_frame();
    JAGE_CHECK(wall.collect(0, 2, &cpu));
    const auto totals = cpu.totals_ms(0, 2);
    JAGE_CHECK(totals.as_object().size() == 2);
    JAGE_CHECK(totals.find("frame") && totals.find("frame")->as_double() == 5);
    JAGE_CHECK(totals.find("frame/child") && totals.find("frame/child")->as_double() == 2);
    JAGE_CHECK(cpu.totals_ms(1, 2).as_object().empty());
}

JAGE_TEST(profiler, an_open_parent_keeps_its_children_until_its_frame_can_be_counted) {
    namespace core = jage::core;
    core::reset();
    core::ZoneTable table;
    core::begin_zone("record", "test");
    core::record_zone("first", "test", 0, 1);
    core::mark_frame();
    JAGE_CHECK(table.collect(0, 1) && table.rows().empty());
    core::record_zone("second", "test", 1, 2);
    core::end_zone();
    core::mark_frame();
    JAGE_CHECK(table.collect(0, 2));
    const auto rows = table.rows();
    JAGE_CHECK(rows.size() == 3 && table.frames() == 2);
    const auto first = table.totals_ms(0, 1);
    JAGE_CHECK(first.find("record/second") != nullptr && table.totals_ms(1, 2).as_object().empty());
    if (rows.size() == 3) {
        JAGE_CHECK(rows[0].path == "record" && rows[0].calls_per_frame == 0.5);
        JAGE_CHECK(rows[1].path == "record/first" && rows[1].calls_per_frame == 0.5);
        JAGE_CHECK(rows[2].path == "record/second" && rows[2].calls_per_frame == 0.5);
    }
}

namespace {
// waits until the clock has moved past `t`, so the next reading is later
jage::core::Nanoseconds after(jage::core::Nanoseconds t) {
    jage::core::Nanoseconds n = jage::core::now();
    for (const jage::test::HangDeadline deadline; n <= t && deadline.open(); n = jage::core::now()) std::this_thread::yield();
    return n;
}
}  // namespace

// A zone open while the consumer leaves and comes back ends as itself: the zones begun in between end their own begin, not it.
JAGE_TEST(profiler, a_zone_open_across_a_detach_ends_with_its_own_time) {
    namespace core = jage::core;
    core::reset();
    core::set_profiler_always(false);
    core::Nanoseconds unrecorded_end = 0, recorded_end = 0, outer_end = 0;
    jage::test::Thread t([&] {
        std::optional<core::ProfilerConsumer> consumer(std::in_place);
        core::begin_zone("outer", "test");
        consumer.reset();
        core::begin_zone("unrecorded", "test");
        consumer.emplace();
        { JAGE_PROFILE_ZONE("inner", "test"); }
        recorded_end = after(core::now());
        core::end_zone();
        unrecorded_end = after(recorded_end);
        core::end_zone();
        outer_end = after(unrecorded_end);
    });
    t.join();
    const auto c = core::capture();
    core::set_profiler_always(true);
    std::size_t outers = 0;
    bool inner = false;
    for (const core::Zone& z : c.zones) {
        JAGE_CHECK(z.name != "unrecorded");
        if (z.name == "inner") inner = z.depth == 1;
        if (z.name != "outer") continue;
        ++outers;
        std::printf("    outer ends at %lld, the unrecorded zone's end at %lld, the outer end_zone at %lld\n", static_cast<long long>(z.end), static_cast<long long>(unrecorded_end), static_cast<long long>(outer_end));
        JAGE_CHECK(z.depth == 0 && z.end >= unrecorded_end && z.end <= outer_end);
    }
    JAGE_CHECK(outers == 1);
    JAGE_CHECK(inner);
}

// A zone deeper than the open-zone stack is not recorded, and its end leaves the zone around it open.
JAGE_TEST(profiler, a_zone_deeper_than_the_stack_leaves_the_zone_around_it_open) {
    namespace core = jage::core;
    core::reset();
    core::Nanoseconds deep_end = 0;
    jage::test::Thread t([&] {
        for (int i = 0; i < 70; ++i) core::begin_zone("level", "test");
        core::end_zone();
        deep_end = after(core::now());
        for (int i = 0; i < 69; ++i) core::end_zone();
    });
    t.join();
    std::size_t levels = 0;
    for (const auto profile_snapshot = core::capture(); const core::Zone& z : profile_snapshot.zones) {
        if (z.name != "level") continue;
        ++levels;
        if (z.depth == 63) JAGE_CHECK(z.end >= deep_end);
    }
    JAGE_CHECK(levels == 64);
}
