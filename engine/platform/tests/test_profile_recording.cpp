#include "jage/platform/profile_recording.hpp"

#include <algorithm>
#include "jage/core/command.hpp"
#include <string>

#include "jage/platform/file.hpp"
#include "jage/platform/output_commands.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace jage::platform::detail {
struct RecorderTest {
    static unsigned unjoined(const ProfileRecorder& recorder) { return recorder.thread_.joinable ? 1u : 0u; }
    static bool refused_start(ProfileRecorder& recorder, std::string_view project) {
        return recorder.start_with(project, true, {}, kRecordingLimit, [](ThreadKind, std::size_t, void (*)(void*), void*, ThreadHandle&) noexcept { return false; });
    }
};
}  // namespace jage::platform::detail

namespace {
namespace p = jage::platform;
namespace c = jage::core;

bool drain(p::ProfileRecorder& recorder) {
    recorder.finish();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    return !recorder.busy();
}

JAGE_TEST(profiler, stream_keeps_labels_across_reset_and_counts_lost_entries) {
    JAGE_CHECK(c::start_profile_stream());
    std::string name = "Before reset";
    c::profile_point(c::TraceKind::Step, name, "Play");
    name.assign("Overwritten");
    c::reset();
    for (int i = 0; i < 5000; ++i) c::counter("Count", "Play", i);
    c::seal_profile_stream();
    c::TracePacket packet;
    bool found = false;
    std::int64_t recorded = 0, lost = 0;
    while (c::read_profile_packet(packet)) {
        if (packet.kind == c::TraceKind::Step) found = std::string_view(packet.name) == "Before reset";
        if (packet.kind == c::TraceKind::Counter) ++recorded;
        if (packet.kind == c::TraceKind::Gap) lost += packet.value;
    }
    c::stop_profile_stream();
    JAGE_CHECK(found && recorded == 4096 && recorded + lost == 5000);
}

JAGE_TEST(profiler, the_last_play_releases_its_writer_without_a_restart_or_another_stop) {
    const jage::test::TempDir dir("trace-last-play");
    auto& recorder = p::play_recorder();
    for (const auto reason : {p::RecordingEnd::Complete, p::RecordingEnd::Cancelled}) {
        JAGE_CHECK(recorder.start(dir.path(), true));
        c::profile_point(c::TraceKind::Step, "Last step", "Play");
        recorder.finish(reason);
        for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
        JAGE_CHECK(!recorder.busy() && recorder.result() == reason);
        JAGE_CHECK(p::detail::RecorderTest::unjoined(recorder) == 0);
        p::Recording capture;
        std::string error;
        JAGE_CHECK(p::read_recording(recorder.path(), capture, error) && capture.result == reason);
        JAGE_CHECK(std::ranges::any_of(capture.rows, [](const auto& row) { return std::string_view(row.name) == "Last step"; }));
    }
}

JAGE_TEST(profiler, a_refused_writer_releases_the_stream_for_the_next_play) {
    const jage::test::TempDir dir("trace-no-writer");
    auto& recorder = p::play_recorder();
    JAGE_CHECK(!p::detail::RecorderTest::refused_start(recorder, dir.path()));
    JAGE_CHECK(!recorder.busy() && recorder.result() == p::RecordingEnd::WriteError);
    JAGE_CHECK(!c::profile_stream_active() && p::detail::RecorderTest::unjoined(recorder) == 0);
    JAGE_CHECK(recorder.start(dir.path(), true) && drain(recorder));
    JAGE_CHECK(recorder.result() == p::RecordingEnd::Complete);
}

JAGE_TEST(profiler, recording_joins_child_and_recovers_a_torn_tail) {
    const jage::test::TempDir dir("trace-child");
    p::ProfileRecorder recorder;
    JAGE_CHECK(recorder.start(dir.path(), true));
    c::profile_point(c::TraceKind::Step, "Play", "Editor");
    JAGE_CHECK(drain(recorder));
    JAGE_CHECK(p::detail::RecorderTest::unjoined(recorder) == 1);
    p::ProfileRecorder child;
    JAGE_CHECK(child.start(dir.path(), true, recorder.token()));
    c::profile_point(c::TraceKind::Step, "Compile", "Scripting");
    JAGE_CHECK(drain(child));
    JAGE_CHECK(p::detail::RecorderTest::unjoined(child) == 1);
    p::Recording capture;
    std::string error;
    JAGE_CHECK(p::read_recording(recorder.path(), capture, error));
    JAGE_CHECK(capture.result == p::RecordingEnd::Complete);
    JAGE_CHECK(std::any_of(capture.rows.begin(),capture.rows.end(),[](const auto& row) {
        return row.kind == c::TraceKind::Memory && std::string_view(row.name) == "Resident";
    }));
    JAGE_CHECK(std::any_of(capture.rows.begin(), capture.rows.end(), [](const auto& row) {
        return (row.thread & 0x80000000u) && std::string_view(row.name) == "Compile" && row.start > 0;
    }));
    JAGE_CHECK(!p::save_recording(recorder.path(),capture));
    JAGE_CHECK(p::save_recording(dir.child("export.jprof"),capture));
    p::Recording portable;
    JAGE_CHECK(p::read_recording(dir.child("export.jprof"),portable,error));
    JAGE_CHECK(portable.rows.size() == capture.rows.size() && portable.origin == capture.origin);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file_bounded(recorder.path(), p::kRecordingLimit, bytes));
    if (bytes.empty()) return;
    bytes.pop_back();
    JAGE_CHECK(p::write_file(dir.child("torn.jprof"), bytes));
    JAGE_CHECK(p::read_recording(dir.child("torn.jprof"), capture, error));
    JAGE_CHECK(capture.result == p::RecordingEnd::Interrupted);
    JAGE_CHECK(!capture.rows.empty() && capture.rows.back().kind == c::TraceKind::Gap);
}

JAGE_TEST(profiler, bounded_files_keep_ten_starts_and_report_the_limit) {
    const jage::test::TempDir dir("trace-limit");
    p::ProfileRecorder recorder;
    for (int i = 0; i < 11; ++i) {
        JAGE_CHECK(recorder.start(dir.path(), true, {}, 2048));
        for (int j = 0; j < 100; ++j) c::counter("Count", "Play", j);
        JAGE_CHECK(drain(recorder));
    }
    JAGE_CHECK(p::play_recordings(dir.path()).size() == 10);
    p::Recording capture;
    std::string error;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file_bounded(recorder.path(), 2048, bytes));
    JAGE_CHECK(p::read_recording(recorder.path(), capture, error));
    JAGE_CHECK(capture.result == p::RecordingEnd::Limit && recorder.lost() > 0);
    JAGE_CHECK(std::any_of(capture.rows.begin(), capture.rows.end(), [](const auto& row) {
        return row.kind == c::TraceKind::Gap && row.value > 0 && row.end >= row.start;
    }));
}
JAGE_TEST(profiler, a_full_play_preserves_the_pulses_before_the_picture) {
    const jage::test::TempDir dir("trace-full-play");
    p::ProfileRecorder recorder;
    JAGE_CHECK(recorder.start(dir.path(), true, {}, 8192));
    const auto zero = c::now();
    p::sleep_ns(121'000'000);
    c::profile_point(c::TraceKind::Heartbeat, "Play pressed", "Window", 0, zero, zero);
    for (int j = 0; j < 200; ++j) c::counter("Count", "Play", j);
    for (const jage::test::HangDeadline wait; !recorder.lost() && wait.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(recorder.lost() > 0);
    c::profile_point(c::TraceKind::Heartbeat, "Pulse", "Window", 0, zero + 60'000'000, zero + 60'000'000);
    c::profile_point(c::TraceKind::Heartbeat, "First picture", "Window", 1, zero + 120'000'000, zero + 120'000'000);
    recorder.end_start();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(!recorder.busy());
    p::Recording capture;
    std::string error;
    JAGE_CHECK(p::read_recording(recorder.path(), capture, error));
    JAGE_CHECK(capture.result == p::RecordingEnd::Limit && capture.first_picture > 0);
    JAGE_CHECK(std::count_if(capture.rows.begin(),capture.rows.end(),[](const auto& r) { return r.kind == c::TraceKind::Heartbeat; }) == 3);
    JAGE_CHECK(capture.stood_still(0,capture.first_picture) == 0);
}

JAGE_TEST(profiler, a_manual_capture_closes_at_the_limit_and_rejects_future_rows) {
    const jage::test::TempDir dir("trace-full-manual");
    p::ProfileRecorder recorder;
    JAGE_CHECK(recorder.start(dir.path(), false, {}, 4096));
    c::profile_point(c::TraceKind::Zone, "Wrong clock", "audio", 0, 0, c::now() + 1'000'000'000LL);
    for (int j = 0; j < 100; ++j) c::counter("Count", "Play", j);
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(!recorder.busy());
    JAGE_CHECK(drain(recorder));
    p::Recording capture;
    std::string error;
    JAGE_CHECK(p::read_recording(recorder.path(), capture, error));
    JAGE_CHECK(capture.result == p::RecordingEnd::Limit);
    JAGE_CHECK(std::none_of(capture.rows.begin(),capture.rows.end(),[](const auto& r) { return std::string_view(r.name) == "Wrong clock"; }));
}

JAGE_TEST(profiler, window_spans_clip_to_the_step_and_skip_missing_pulses) {
    p::Recording capture;
    for (const auto ms : {0, 100, 200, 400, 420, 800, 900, 1400}) {
        c::TracePacket pulse;
        if (ms == 420) std::copy_n("Window",7,pulse.area);
        pulse.kind = ms == 420 || ms == 200 ? c::TraceKind::Gap : c::TraceKind::Heartbeat;
        pulse.start = pulse.end = ms * 1'000'000LL;
        pulse.value = ms == 900 ? 1 : ms == 1400 ? 2 : 0;
        capture.rows.push_back(pulse);
    }
    capture.index_window();
    JAGE_CHECK(capture.stood_still(900'000'000,1'400'000'000) == 0);
    JAGE_CHECK(capture.first_picture == 900'000'000);
    JAGE_CHECK(capture.stood_still(0, capture.first_picture) == 300'000'000);
    JAGE_CHECK(capture.stood_still(250'000'000, 850'000'000) == 150'000'000);
}
JAGE_TEST(profiler, long_play_keeps_back_to_back_pauses_separate_and_clips_to_each_phase) {
    p::Recording capture;
    for (const int ms : {0, 37951, 169456, 185053, 186152, 217003}) {
        c::TracePacket pulse;
        pulse.kind = c::TraceKind::Heartbeat;
        pulse.start = pulse.end = ms*1'000'000LL;
        pulse.value = ms == 217003 ? 1 : (ms == 37951 || ms == 186152 ? 2 : 0);
        capture.rows.push_back(pulse);
    }
    capture.index_window();
    std::int64_t longest = 0;
    for (const auto& span : capture.window) if (span.stopped) longest = std::max(longest,span.end-span.start);
    JAGE_CHECK(longest == 131'505'000'000LL);
    JAGE_CHECK(capture.stood_still(0,capture.first_picture) == 177'953'000'000LL);
    const int ends[] = {0,39701,40357,47674,50377,54812,83173,97551,169468,215300,217003};
    const int stops[] = {1750,656,7317,2703,4435,28361,14378,71917,44733,1703};
    for (int i=0;i<10;++i)
        JAGE_CHECK(capture.stood_still(ends[i]*1'000'000LL,ends[i+1]*1'000'000LL) == stops[i]*1'000'000LL);
}

JAGE_TEST(profiler, comparison_exit_codes_distinguish_regression_allowance_and_missing_data) {
    p::link_output_commands();
    const jage::test::TempDir dir("trace-diff");
    const auto before = dir.child("before.jprof"), after = dir.child("after.jprof");
    p::Recording capture;
    capture.result = p::RecordingEnd::Complete;
    c::TracePacket sample;
    sample.kind = c::TraceKind::Step;
    sample.end = 100;
    sample.name[0] = 'A';
    capture.rows.push_back(sample);
    JAGE_CHECK(p::save_recording(before,capture));
    capture.rows[0].end += 10;
    JAGE_CHECK(p::save_recording(after,capture));
    const auto* command = c::find_command("profile");
    JAGE_CHECK(command != nullptr);
    if (!command) return;
    const std::string_view args[] = {"compare",before,after,"--allow-ns","10"};
    std::string output;
    JAGE_CHECK(c::run_command(*command,args,nullptr,&output) == 0);
    JAGE_CHECK(output.find("\"pass\"") != std::string::npos && output.find("delta_ns") != std::string::npos);
    output.clear();
    JAGE_CHECK(c::run_command(*command,std::span<const std::string_view>(args).first(3),nullptr,&output) == 1);
    JAGE_CHECK(output.find("\"regressed\"") != std::string::npos);
    output.clear();
    c::TracePacket phase{.kind = c::TraceKind::Step, .end = 300, .name = "reading the sounds", .area = "Play start"};
    capture.rows.push_back(phase);
    JAGE_CHECK(p::save_recording(after,capture));
    JAGE_CHECK(c::run_command(*command,args,nullptr,&output) == 0);
    JAGE_CHECK(output.find("Play start/reading the sounds") != std::string::npos);
    output.clear();
    capture.rows.back().area[0] = 'X';
    JAGE_CHECK(p::save_recording(after,capture));
    JAGE_CHECK(c::run_command(*command,args,nullptr,&output) == 2);
    output.clear();
    capture.rows.pop_back();
    capture.result = p::RecordingEnd::Interrupted;
    JAGE_CHECK(p::save_recording(after,capture));
    JAGE_CHECK(c::run_command(*command,args,nullptr,&output) == 2);
    JAGE_CHECK(output.find("\"incomplete\"") != std::string::npos);
}
}  // namespace
