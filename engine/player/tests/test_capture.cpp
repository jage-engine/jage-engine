// player.capture_recorder (manual 26, "Photos and recordings"): the recording's state machine with a stand-in encoder.
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/player/capture.hpp"
#include "jage/test/test.hpp"

namespace cap = jage::player::capture;

namespace {

constexpr std::int64_t kMs = 1'000'000;

// What the recorder asked of its encoder; `open_status` and `poll_status` script the encoder's answers.
struct Log {
    int opens = 0, finishes = 0, deleted = 0;
    std::vector<std::int64_t> pts, paused;
    std::vector<std::int64_t> audio_pts;
    std::uint64_t audio_values = 0;
    std::int64_t base = 0;
    cap::AudioFormat audio;
    cap::Status open_status = cap::Status::Ok, poll_status = cap::Status::Ok;
};

class StandIn final : public cap::Encoder {
public:
    explicit StandIn(Log& log) : log_(log) {}
    ~StandIn() override { ++log_.deleted; }
    cap::Status open(const std::string&, const cap::RecordingDesc& desc, const cap::AudioFormat& audio, std::int64_t base, cap::RecordingDesc& taken, std::string& error) override {
        ++log_.opens;
        log_.base = base;
        log_.audio = audio;
        taken = desc;
        if (log_.open_status != cap::Status::Ok) error = "the stand-in refuses";
        return log_.open_status;
    }
    jage::platform::NativeSurface surface() const noexcept override { return {}; }
    void frame(std::int64_t pts, std::int64_t paused, bool) override {
        log_.pts.push_back(pts);
        log_.paused.push_back(paused);
    }
    void audio(std::span<const float> samples, std::uint32_t, std::uint32_t, std::int64_t pts) override {
        log_.audio_pts.push_back(pts);
        log_.audio_values += samples.size();
    }
    cap::Status poll(std::string& error) override {
        if (log_.poll_status != cap::Status::Ok) error = "the stand-in failed";
        return log_.poll_status;
    }
    cap::Status finish(std::string&) override {
        ++log_.finishes;
        return cap::Status::Ok;
    }

private:
    Log& log_;
};

cap::RecordingDesc desc(std::uint32_t fps = 30) {
    cap::RecordingDesc d;
    d.name = "run.mp4";
    d.width = 1920;
    d.height = 1080;
    d.fps = fps;
    return d;
}

// Frames at `hz` from `from` for `count` frames; each due one is sent.
void run_frames(cap::Recorder& r, std::int64_t from, std::uint32_t hz, int count) {
    for (int i = 0; i < count; ++i) {
        std::int64_t pts = 0;
        if (r.frame_due(from + static_cast<std::int64_t>(i) * 1'000'000'000 / hz, pts)) r.frame_sent(pts, true);
    }
}

}  // namespace

JAGE_TEST(capture_recorder, a_ten_second_recording_at_60_hz_sends_one_frame_per_slot_of_30) {
    Log log;
    cap::Recorder r;
    std::string error;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", desc(30), {}, 1000 * kMs, error) == cap::Status::Ok);
    JAGE_CHECK(r.state() == cap::State::Recording && log.opens == 1 && log.base == 1000 * kMs);
    run_frames(r, 1000 * kMs, 60, 600);
    JAGE_CHECK(log.pts.size() == 300);
    bool monotonic = true;
    for (std::size_t i = 1; i < log.pts.size(); ++i) monotonic = monotonic && log.pts[i] > log.pts[i - 1];
    JAGE_CHECK(monotonic && log.pts.front() == 0 && log.pts.back() == 299LL * 1'000'000'000 / 30);
    JAGE_CHECK(r.stats().missed == 0);
    JAGE_CHECK(r.stop(error) == cap::Status::Ok && log.finishes == 1 && r.state() == cap::State::Idle);
    JAGE_CHECK(log.deleted == 0);  // kept until the swapchain on its surface is gone
    r.release();
    JAGE_CHECK(log.deleted == 1);
}

JAGE_TEST(capture_recorder, a_late_frame_takes_its_own_slot_and_counts_the_one_it_missed) {
    Log log;
    cap::Recorder r;
    std::string error;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", desc(30), {}, 1, error) == cap::Status::Ok);
    std::int64_t pts = 0;
    JAGE_CHECK(r.frame_due(1, pts) && pts == 0);
    r.frame_sent(pts, true);
    JAGE_CHECK(!r.frame_due(1 + 20 * kMs, pts));  // still the first slot
    JAGE_CHECK(r.frame_due(1 + 70 * kMs, pts) && pts == 2'000'000'000LL / 30);
    JAGE_CHECK(r.stats().missed == 1);
}

JAGE_TEST(capture_recorder, a_due_frame_without_an_encoder_image_counts_as_a_missed_slot) {
    Log log;
    cap::Recorder r;
    std::string error;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", desc(30), {}, 1, error) == cap::Status::Ok);
    std::int64_t pts = 0;
    JAGE_CHECK(r.frame_due(1, pts));
    r.slot_dropped();
    JAGE_CHECK(r.frame_due(1 + 40 * kMs, pts) && pts == 1'000'000'000LL / 30);
    r.frame_sent(pts, true);
    JAGE_CHECK(r.stats().frames == 1 && r.stats().missed == 1);
}

JAGE_TEST(capture_recorder, ten_minutes_of_fixed_60_hz_frames_fill_every_slot_at_30_60_and_59_94) {
    // the host clock under --fixed-hz 60: frame n at floor(n 10^9 / 60) ns, the recording asked at frame k0 of each phase, 10 days in
    struct Rate { std::uint32_t fps, den; std::uint64_t frames; };
    const Rate rates[] = {{30, 1, 18000}, {60, 1, 36000}, {60000, 1001, 35964}};
    bool all = true;
    for (const Rate& rate : rates)
        for (std::uint64_t k0 : {std::uint64_t{51840000}, std::uint64_t{51840001}, std::uint64_t{51840002}}) {
            Log log;
            cap::Recorder r;
            std::string error;
            cap::RecordingDesc d = desc(rate.fps);
            d.fps_den = rate.den;
            const auto at = [](std::uint64_t n) { return static_cast<std::int64_t>((n / 60) * 1'000'000'000 + (n % 60) * 1'000'000'000 / 60); };
            JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", d, {}, at(k0), error) == cap::Status::Ok);
            for (std::uint64_t n = k0; n < k0 + 36000; ++n) {
                std::int64_t pts = 0;
                if (r.frame_due(at(n), pts)) r.frame_sent(pts, true);
            }
            std::printf("%u/%u fps from frame %llu: %llu frames, %llu slots missed (want %llu, 0)\n", rate.fps, rate.den, static_cast<unsigned long long>(k0),
                        static_cast<unsigned long long>(r.stats().frames), static_cast<unsigned long long>(r.stats().missed), static_cast<unsigned long long>(rate.frames));
            all = all && r.stats().frames == rate.frames && r.stats().missed == 0 && log.pts.back() == cap::slot_time_ns(rate.frames - 1, rate.fps, rate.den);
        }
    JAGE_CHECK(all);
    // a slot past 2^63 / 120 ns of recording: t times fps overflowed int64
    Log log;
    cap::Recorder r;
    std::string error;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", desc(120), {}, 1, error) == cap::Status::Ok);
    std::int64_t pts = 0;
    JAGE_CHECK(r.frame_due(1, pts) && pts == 0);
    const std::int64_t far = 80'000'000'000'000'000;
    JAGE_CHECK(r.frame_due(1 + far, pts) && pts == far);
}

JAGE_TEST(capture_recorder, a_paused_fixed_rate_recording_fills_every_slot_after_it) {
    // the slots after a pause counted from the start less the paused time: two floor differences, a third of the frames dropped
    Log log;
    cap::Recorder r;
    std::string error;
    const auto at = [](std::uint64_t n) { return static_cast<std::int64_t>((n / 60) * 1'000'000'000 + (n % 60) * 1'000'000'000 / 60); };
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", desc(60), {}, at(0), error) == cap::Status::Ok);
    for (std::uint64_t n = 0; n < 3600; ++n) {
        if (n == 1) r.pause(at(n));
        if (n == 6) r.resume(at(n));
        std::int64_t pts = 0;
        if (r.frame_due(at(n), pts)) r.frame_sent(pts, true);
    }
    bool rising = true;
    for (std::size_t i = 1; i < log.pts.size(); ++i) rising = rising && log.pts[i] > log.pts[i - 1];
    std::printf("60 on 60 paused over frames 1 to 5: %llu frames, %llu slots missed (want 3595, 0)\n", static_cast<unsigned long long>(r.stats().frames), static_cast<unsigned long long>(r.stats().missed));
    JAGE_CHECK(r.stats().frames == 3595 && r.stats().missed == 0 && rising && log.pts[1] == cap::slot_time_ns(1, 60, 1));
}

JAGE_TEST(capture_recorder, a_pause_leaves_its_time_and_its_sound_out_of_the_file) {
    Log log;
    cap::Recorder r;
    std::string error;
    cap::RecordingDesc d = desc(30);
    d.audio = true;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", d, {48000, 2}, 1, error) == cap::Status::Ok);
    JAGE_CHECK(log.audio.rate == 48000 && log.audio.channels == 2);
    run_frames(r, 1, 30, 30);  // one second
    const std::vector<float> block(960 * 2, 0.25f);
    r.audio(block, 48000, 2);
    r.pause(1 + 1000 * kMs);
    std::int64_t pts = 0;
    JAGE_CHECK(!r.frame_due(1 + 2000 * kMs, pts));
    r.audio(block, 48000, 2);  // dropped
    r.resume(1 + 6000 * kMs);
    JAGE_CHECK(r.frame_due(1 + 6000 * kMs, pts) && pts == 1'000'000'000);
    r.frame_sent(pts, false);
    JAGE_CHECK(log.paused.back() == 5000 * kMs && r.stats().paused_ns == 5000 * kMs);
    r.audio(block, 48000, 2);
    JAGE_CHECK(log.audio_pts.size() == 2 && log.audio_pts[0] == 0 && log.audio_pts[1] == 20 * kMs);
    JAGE_CHECK(r.stop(error) == cap::Status::Ok);
}

// Bug: samples * 10^9 overflowed int64 after 53 h 22 min of 48 kHz sound: a negative timestamp.
JAGE_TEST(capture_recorder, sound_after_two_days_keeps_its_timestamp) {
    JAGE_CHECK(cap::sample_time_ns(9'300'000'000, 48000) == 193'750'000'000'000);
    JAGE_CHECK(cap::sample_time_ns(48001, 48000) == 1'000'020'833);
}

JAGE_TEST(capture_recorder, refusals_and_failures_leave_the_recorder_idle_with_the_reason) {
    Log log;  // outlives the recorder, which keeps a failed encoder until release()
    cap::Recorder r;
    std::string error;
    JAGE_CHECK(r.start(nullptr, "/tmp/run.mp4", desc(), {}, 1, error) == cap::Status::NoEncoder);
    cap::RecordingDesc odd = desc();
    odd.width = 1921;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", odd, {}, 1, error) == cap::Status::BadRequest && log.opens == 0);
    cap::RecordingDesc loud = desc();
    loud.audio = true;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", loud, {}, 1, error) == cap::Status::EncoderError && log.opens == 0);
    log.open_status = cap::Status::FileError;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", desc(), {}, 1, error) == cap::Status::FileError && error == "the stand-in refuses");
    JAGE_CHECK(r.state() == cap::State::Idle && r.stop(error) == cap::Status::Idle);
    log.open_status = cap::Status::Ok;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", desc(), {}, 1, error) == cap::Status::Ok);
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/b.mp4", desc(), {}, 1, error) == cap::Status::Busy);
    log.poll_status = cap::Status::EncoderError;
    JAGE_CHECK(r.poll(error) == cap::Status::EncoderError && error == "the stand-in failed");
    JAGE_CHECK(r.state() == cap::State::Idle && log.finishes == 1 && log.deleted == 4);
    std::int64_t pts = 0;
    JAGE_CHECK(!r.frame_due(1'000'000'000, pts));
    r.release();
    JAGE_CHECK(log.deleted == 5);
}

JAGE_TEST(capture_recorder, the_first_frame_is_the_start_and_sound_before_it_is_left_out) {
    Log log;
    cap::Recorder r;
    std::string error;
    cap::RecordingDesc d = desc(30);
    d.audio = true;
    JAGE_CHECK(r.start(std::make_unique<StandIn>(log), "/tmp/run.mp4", d, {48000, 2}, 1, error) == cap::Status::Ok);
    const std::vector<float> block(960 * 2, 0.25f);
    r.audio(block, 48000, 2);  // the encoder still opening: before the first frame
    std::int64_t pts = 0;
    JAGE_CHECK(r.frame_due(1 + 200 * kMs, pts) && pts == 0 && r.clock_base() == 1 + 200 * kMs);
    r.frame_sent(pts, true);
    r.audio(block, 48000, 2);
    run_frames(r, 1 + 200 * kMs, 60, 600);
    JAGE_CHECK(log.pts.size() == 300 && r.stats().missed == 0);
    JAGE_CHECK(log.audio_pts.size() == 1 && log.audio_pts[0] == 200 * kMs);  // after the open's base, at the first frame
    std::unique_ptr<cap::Encoder> e = r.end();
    JAGE_CHECK(e != nullptr && r.state() == cap::State::Idle && log.finishes == 0 && r.end() == nullptr);
}

JAGE_TEST(capture_recorder, android_encoder_refuses_below_api_26_before_opening) {
    std::string error;
    JAGE_CHECK(!cap::android_encoder_supported(24, error) && error == "recording needs Android 8.0");
    error.clear();
    JAGE_CHECK(!cap::android_encoder_supported(25, error) && error == "recording needs Android 8.0");
    error.clear();
    JAGE_CHECK(cap::android_encoder_supported(26, error) && error.empty());
    JAGE_CHECK(cap::android_encoder_supported(36, error) && error.empty());
    JAGE_CHECK(cap::no_encoder_message_for(true, 24) == "recording needs Android 8.0");
    JAGE_CHECK(cap::no_encoder_message_for(true, 25) == "recording needs Android 8.0");
    JAGE_CHECK(cap::no_encoder_message_for(true, 26).empty());
    JAGE_CHECK(cap::no_encoder_message_for(false, 0).starts_with("this platform has no video encoder"));

    Log log;
    cap::Recorder r;
    JAGE_CHECK(r.start(cap::guard_android_encoder_api(25, std::make_unique<StandIn>(log)), "/tmp/api25.mp4", desc(), {}, 1, error) == cap::Status::NoEncoder);
    JAGE_CHECK(error == "recording needs Android 8.0" && log.opens == 0 && r.state() == cap::State::Idle);
    error.clear();
    JAGE_CHECK(r.start(cap::guard_android_encoder_api(24, std::make_unique<StandIn>(log)), "/tmp/api24.mp4", desc(), {}, 1, error) == cap::Status::NoEncoder);
    JAGE_CHECK(error == "recording needs Android 8.0" && log.opens == 0 && r.state() == cap::State::Idle);
    error.clear();
    JAGE_CHECK(r.start(cap::guard_android_encoder_api(26, std::make_unique<StandIn>(log)), "/tmp/api26.mp4", desc(), {}, 1, error) == cap::Status::Ok);
    JAGE_CHECK(log.opens == 1 && r.state() == cap::State::Recording);
    run_frames(r, 1, 30, 3);
    JAGE_CHECK(log.pts.size() == 3 && r.stop(error) == cap::Status::Ok && log.finishes == 1);
    r.release();
}
