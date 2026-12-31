// jage::ar: replay, anchors, the hit test, the session lifecycle, the recording format and the projection (manual 40, "Tests").
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "arcore_translate.hpp"
#include "jage/ar/backend.hpp"
#include "jage/ar/inspect.hpp"
#include "jage/ar/recording.hpp"
#include "jage/ar/report.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace ar = jage::ar;

namespace {

const std::string kFixture = std::string(JAGE_AR_FIXTURES) + "/orbit.jagear";
const std::string kFixtureV2 = std::string(JAGE_AR_FIXTURES) + "/orbit-v2.jagear";
constexpr std::int64_t kStep = 1000000000 / 60;

ar::SessionConfig fixture_config() {
    ar::SessionConfig c;
    c.backend = ar::BackendKind::Null;
    c.recording = kFixture;
    return c;
}

ar::Recording fixture() {
    ar::Recording r;
    std::string error;
    JAGE_CHECK(ar::read_recording(kFixture, r, error) == ar::Status::Ok);
    return r;
}

bool same_bits(const ar::Pose& a, const ar::Pose& b) {
    const float x[7] = {a.position.x, a.position.y, a.position.z, a.rotation.x, a.rotation.y, a.rotation.z, a.rotation.w};
    const float y[7] = {b.position.x, b.position.y, b.position.z, b.rotation.x, b.rotation.y, b.rotation.z, b.rotation.w};
    for (int i = 0; i < 7; ++i) if (std::bit_cast<std::uint32_t>(x[i]) != std::bit_cast<std::uint32_t>(y[i])) return false;
    return true;
}

// Steps until the session shows the frame with this index (1-based).
void run_to(ar::Session& s, std::int64_t& clock, std::uint64_t index) {
    while (s.frame().index < index && s.state() == ar::SessionState::Running) (void)s.update(clock += kStep);
}

std::vector<std::uint64_t> replay_hashes(std::vector<ar::Pose>& cameras) {
    ar::Session s;
    std::vector<std::uint64_t> out;
    JAGE_CHECK(s.open(fixture_config()) == ar::Status::Ok);
    JAGE_CHECK(s.resume() == ar::Status::Ok);
    std::int64_t clock = 0;
    while (s.state() == ar::SessionState::Running) {
        JAGE_CHECK(s.update(clock += kStep) == ar::Status::Ok);
        out.push_back(s.state_hash());
        if (s.frame().new_image) cameras.push_back(s.frame().camera);
    }
    return out;
}

ar::Vec2 to_screen(const ar::Frame& f, ar::Vec3 world) {
    const ar::Vec3 v = ar::apply(ar::inverse(f.camera), world);
    const jage::schema::Vec4 clip = ar::projection(f.lens, 0.1f, 100).transform({v.x, v.y, v.z, 1});
    return {(clip.x / clip.w + 1) * 0.5f * static_cast<float>(f.view_width), (1 - clip.y / clip.w) * 0.5f * static_cast<float>(f.view_height)};
}

}  // namespace

// Acceptance: the recorded session replays through the null backend with the same state hash after every step in two runs, shows
// every recorded camera pose, and a capture of the replay with the recorded taps is the recording's bytes again.
JAGE_TEST(replay, two_replays_are_bit_identical_and_a_capture_writes_the_recording_back) {
    const ar::Recording r = fixture();
    std::vector<ar::Pose> first, second;
    const std::vector<std::uint64_t> a = replay_hashes(first), b = replay_hashes(second);
    JAGE_CHECK(!a.empty() && a == b);
    JAGE_CHECK(first.size() == r.frames.size());
    for (std::size_t i = 0; i < first.size() && i < r.frames.size(); ++i) JAGE_CHECK(same_bits(first[i], r.frames[i].frame.camera));
    ar::Session s;
    const jage::test::TempDir out_tmp_1("ar-capture.jagear", false);
    const std::string& out = out_tmp_1.path();
    JAGE_CHECK(s.open(fixture_config()) == ar::Status::Ok);
    JAGE_CHECK(s.start_capture(out) == ar::Status::Ok);
    JAGE_CHECK(s.resume() == ar::Status::Ok);
    std::int64_t clock = 0;
    while (s.state() == ar::SessionState::Running) {
        (void)s.update(clock += kStep);
        if (!s.frame().new_image) continue;
        std::vector<ar::Hit> hits;
        for (const ar::Tap& t : r.frames[static_cast<std::size_t>(s.frame().index - 1)].taps) (void)s.hit_test(t.screen, hits);
    }
    JAGE_CHECK(s.stop_capture() == ar::Status::Ok);
    std::vector<std::uint8_t> written, original;
    JAGE_CHECK(jage::platform::read_file(out, written) && jage::platform::read_file(kFixture, original));
    // the capture is version 2; written as version 1 it is the version 1 recording's bytes again
    ar::Recording captured;
    std::string error;
    JAGE_CHECK(ar::decode_recording(written, captured, error) == ar::Status::Ok && captured.version == 2 && captured.frames.size() == r.frames.size());
    captured.version = 1;
    JAGE_CHECK(ar::encode_recording(captured) == original);
}

// Acceptance: a version 2 recording replays bit for bit, the physical pose, exposure and skew included, two replays give one hash chain,
// and a capture of the replay with the recorded taps is the recording's bytes again, its motion samples where they were.
JAGE_TEST(replay, a_version_2_recording_replays_bit_for_bit_and_its_capture_is_the_same_bytes) {
    ar::Recording r;
    std::string error;
    JAGE_CHECK(ar::read_recording(kFixtureV2, r, error) == ar::Status::Ok && r.version == 2);
    ar::SessionConfig c = fixture_config();
    c.recording = kFixtureV2;
    const auto run = [&](const std::string& capture, std::vector<std::uint64_t>& hashes) {
        ar::Session s;
        JAGE_CHECK(s.open(c) == ar::Status::Ok);
        if (!capture.empty()) JAGE_CHECK(s.start_capture(capture) == ar::Status::Ok);
        JAGE_CHECK(s.resume() == ar::Status::Ok);
        std::int64_t clock = 0;
        while (s.state() == ar::SessionState::Running) {
            (void)s.update(clock += kStep);
            hashes.push_back(s.state_hash());
            if (!s.frame().new_image) continue;
            const ar::RecordedFrame& rf = r.frames[static_cast<std::size_t>(s.frame().index - 1)];
            JAGE_CHECK(same_bits(s.frame().sensor.physical, rf.frame.sensor.physical) && s.frame().sensor.exposure_ns == rf.frame.sensor.exposure_ns &&
                       s.frame().sensor.rolling_shutter_skew_ns == rf.frame.sensor.rolling_shutter_skew_ns && s.frame().sensor.present == rf.frame.sensor.present);
            std::vector<ar::Hit> hits;
            for (const ar::Tap& t : rf.taps) (void)s.hit_test(t.screen, hits);
        }
        ar::CaptureStats stats;
        if (!capture.empty()) JAGE_CHECK(s.stop_capture(&stats) == ar::Status::Ok && stats.frames == r.frames.size() && stats.frames_dropped == 0);
    };
    std::vector<std::uint64_t> a, b;
    const jage::test::TempDir out_tmp_2("ar-capture-v2.jagear", false);
    const std::string& out = out_tmp_2.path();
    run(out, a);
    run({}, b);
    JAGE_CHECK(!a.empty() && a == b);
    std::vector<std::uint8_t> written, original;
    JAGE_CHECK(jage::platform::read_file(out, written) && jage::platform::read_file(kFixtureV2, original));
    JAGE_CHECK(written == original);
}

// Acceptance: an entity anchored at a pose keeps that world pose bit for bit while the recorded camera moves; one anchored on the floor
// plane rides the plane's recorded refinement; the ECS replay ends at the same world hash twice.
JAGE_TEST(anchor, an_anchored_entity_keeps_its_world_pose_while_the_camera_moves) {
    ar::link_ar_components();
    std::uint64_t hashes[2] = {};
    for (std::uint64_t& world_hash : hashes) {
        jage::ecs::World w;
        jage::sim::Simulation sim(w, 60);
        const jage::ecs::Entity session = w.create<ar::ArSession>();
        w.get<ar::ArSession>(session)->backend = ar::BackendKind::Null;
        w.get<ar::ArSession>(session)->recording = jage::schema::intern(kFixture);
        const jage::ecs::Entity camera = w.create<jage::scene::Transform, ar::ArCamera>();
        while (w.get_read<ar::ArSession>(session)->frame < 11u) sim.run(1);
        JAGE_CHECK(w.get_read<ar::ArSession>(session)->state == ar::SessionState::Running);
        const ar::Pose pose{{0.3f, 0.0f, 0.2f}, {0, 0.38268343f, 0, 0.92387953f}};
        const jage::ecs::Entity free = w.create();
        const jage::ecs::Entity riding = w.create();
        JAGE_CHECK(ar::anchor_entity(w, free, pose, 0) == ar::Status::Ok);
        JAGE_CHECK(ar::anchor_entity(w, riding, pose, 1) == ar::Status::Ok);
        const jage::scene::Transform start_camera = *w.get_read<jage::scene::Transform>(camera);
        bool camera_moved = false;
        while (w.get_read<ar::ArSession>(session)->state == ar::SessionState::Running) {
            sim.run(1);
            const jage::scene::Transform& t = *w.get_read<jage::scene::Transform>(free);
            JAGE_CHECK(same_bits({t.position, t.rotation}, pose));
            camera_moved = camera_moved || w.get_read<jage::scene::Transform>(camera)->position.x != start_camera.position.x;
        }
        JAGE_CHECK(camera_moved);
        JAGE_CHECK(w.get_read<ar::ArAnchor>(free)->tracking != ar::TrackingState::Stopped);
        const jage::scene::Transform& rode = *w.get_read<jage::scene::Transform>(riding);
        JAGE_CHECK(std::fabs(rode.position.x - (pose.position.x + 0.02f)) < 1e-6f && std::fabs(rode.position.z - pose.position.z) < 1e-6f);
        JAGE_CHECK(ar::release_anchor(w, free) == ar::Status::Ok && !w.has<ar::ArAnchor>(free));
        world_hash = jage::ecs::world_hash(w);
    }
    JAGE_CHECK(hashes[0] == hashes[1]);
}

// A worker thread copies the camera image through the world while the main thread steps the session to its end and closes it: the
// session's state is read across threads without a race (the thread sanitizer presets check it).
JAGE_TEST(lifecycle, the_camera_image_is_copied_from_a_worker_while_the_session_runs_and_closes) {
    ar::link_ar_components();
    // delay_ns: the worker starts that late, as a thread the scheduler runs after the session has ended (300 ms is far longer than the run)
    for (const std::int64_t delay_ns : {std::int64_t{0}, std::int64_t{300000000}}) {
        jage::ecs::World w;
        jage::sim::Simulation sim(w, 60);
        const jage::ecs::Entity e = w.create<ar::ArSession>();
        w.get<ar::ArSession>(e)->backend = ar::BackendKind::Null;
        w.get<ar::ArSession>(e)->recording = jage::schema::intern(kFixture);
        sim.run(1);
        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> copies{0};
        struct Worker {
            jage::ecs::World* world;
            std::atomic<bool>* stop;
            std::atomic<std::uint64_t>* copies;
            std::int64_t delay_ns;
            static void run(void* self) {
                Worker& k = *static_cast<Worker*>(self);
                const std::int64_t start = jage::platform::monotonic_ns() + k.delay_ns;
                while (!k.stop->load() && jage::platform::monotonic_ns() < start) jage::platform::yield_thread();
                std::vector<std::uint8_t> pixels(16 * 12);
                while (!k.stop->load()) {
                    ar::ImageView info;
                    if (const ar::Session* s = ar::session_of(*k.world); s != nullptr && s->copy_camera_image(pixels, info) == ar::Status::Ok) ++*k.copies;
                }
            }
        } worker{&w, &stop, &copies, delay_ns};
        jage::platform::ThreadHandle thread{};
        JAGE_CHECK(jage::platform::start_thread_with_stack(jage::platform::ThreadKind::Work, std::size_t{256} << 10, &Worker::run, &worker, thread));
        // the copies race the steps only once the worker runs: wait for its first copy, bounded at 10 s, before stepping the session out
        const std::int64_t deadline = jage::platform::monotonic_ns() + 10000000000LL;
        while (copies.load() == 0 && jage::platform::monotonic_ns() < deadline) jage::platform::yield_thread();
        const std::uint64_t before_steps = copies.load();
        while (w.get_read<ar::ArSession>(e)->state == ar::SessionState::Running) sim.run(1);
        w.destroy(e);
        sim.run(1);
        stop = true;
        jage::platform::join_thread(thread);
        ar::release(w);
        std::printf("lifecycle: worker delayed %lld ms: %llu copies before the session ran out, %llu in all\n", static_cast<long long>(delay_ns / 1000000),
                    static_cast<unsigned long long>(before_steps), static_cast<unsigned long long>(copies.load()));
        JAGE_CHECK(before_steps > 0);
    }
}

// An ArSession whose open failed (here its recording was missing) opens again when made anew after the last one went.
JAGE_TEST(lifecycle, an_ar_session_refused_at_open_opens_when_made_anew) {
    ar::link_ar_components();
    const jage::test::TempDir path_tmp_3("ar-refused-then-there.jagear", false);
    const std::string& path = path_tmp_3.path();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const auto make = [&] {
        const jage::ecs::Entity e = w.create<ar::ArSession>();
        w.get<ar::ArSession>(e)->backend = ar::BackendKind::Null;
        w.get<ar::ArSession>(e)->recording = jage::schema::intern(path);
        return e;
    };
    const jage::ecs::Entity refused = make();
    sim.run(2);
    JAGE_CHECK(ar::session_of(w) == nullptr);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::platform::read_file(kFixture, bytes) && jage::platform::write_file(path, bytes));
    w.destroy(refused);
    sim.run(1);
    make();
    sim.run(2);
    JAGE_CHECK(ar::session_of(w) != nullptr);
    ar::release(w);
    (void)jage::platform::remove_file(path);
}

// Acceptance: a hit test where the recording tapped returns the recorded poses; elsewhere the cast hits planes inside their polygon
// and feature points, misses a plane outside its polygon and answers nothing while tracking is paused.
JAGE_TEST(hit, a_tap_on_a_recorded_plane_returns_the_recorded_pose) {
    const ar::Recording r = fixture();
    ar::Session s;
    JAGE_CHECK(s.open(fixture_config()) == ar::Status::Ok);
    JAGE_CHECK(s.resume() == ar::Status::Ok);
    std::int64_t clock = 0;
    run_to(s, clock, 11);
    const ar::Tap& tap = r.frames[10].taps.front();
    JAGE_CHECK(!tap.hits.empty() && tap.hits.front().kind == ar::HitKind::Plane);
    std::vector<ar::Hit> hits;
    JAGE_CHECK(s.hit_test(tap.screen, hits) == ar::Status::Ok);
    JAGE_CHECK(hits.size() == tap.hits.size());
    for (std::size_t i = 0; i < hits.size() && i < tap.hits.size(); ++i) JAGE_CHECK(same_bits(hits[i].pose, tap.hits[i].pose) && hits[i].trackable == tap.hits[i].trackable);

    const ar::Frame& f = s.frame();
    JAGE_CHECK(s.hit_test(to_screen(f, {-0.5f, 0, 0.4f}), hits) == ar::Status::Ok);
    JAGE_CHECK(!hits.empty() && hits.front().kind == ar::HitKind::Plane && hits.front().trackable == 1);
    if (!hits.empty()) {
        JAGE_CHECK(std::fabs(hits.front().pose.position.x + 0.5f) < 1e-4f && std::fabs(hits.front().pose.position.y) < 1e-6f && std::fabs(hits.front().pose.position.z - 0.4f) < 1e-4f);
        const ar::Vec3 up = ar::rotate(hits.front().pose.rotation, {0, 1, 0});
        JAGE_CHECK(up.y > 0.99999f);
        const ar::Vec3 back = ar::rotate(hits.front().pose.rotation, {0, 0, 1});
        const ar::Vec3 to_camera{f.camera.position.x - hits.front().pose.position.x, 0, f.camera.position.z - hits.front().pose.position.z};
        JAGE_CHECK(back.x * to_camera.x + back.z * to_camera.z > 0);
    }
    JAGE_CHECK(s.hit_test(to_screen(f, {-2.4f, 0, -1.6f}), hits) == ar::Status::Ok);
    for (const ar::Hit& h : hits) JAGE_CHECK(h.kind != ar::HitKind::Plane || h.trackable != 1);
    JAGE_CHECK(s.hit_test(to_screen(f, {1.2f, 0, 1.1f}), hits) == ar::Status::Ok);
    bool point = false;
    for (const ar::Hit& h : hits) point = point || (h.kind == ar::HitKind::Point && h.trackable == 100);
    JAGE_CHECK(point);
    run_to(s, clock, 21);
    JAGE_CHECK(s.frame().tracking == ar::TrackingState::Paused);
    JAGE_CHECK(s.hit_test(tap.screen, hits) == ar::Status::Ok && hits.empty());
}

// Acceptance: pause holds the playback where it was, the camera config changes only while paused, a session that ran out is finished,
// the recording's image is the frame's background, and the device functions the null backend has not answer Unsupported instead of pretending.
JAGE_TEST(lifecycle, pause_holds_the_replay_and_the_camera_changes_only_while_paused) {
    ar::Session s;
    JAGE_CHECK(s.update(0) == ar::Status::NotOpen);
    ar::SessionConfig none;
    none.backend = ar::BackendKind::Null;
    JAGE_CHECK(s.open(none) == ar::Status::InvalidArgument);
    ar::SessionConfig device = fixture_config();
    device.backend = ar::BackendKind::ArCore;
    JAGE_CHECK(s.open(device) == ar::Status::Unsupported);
    JAGE_CHECK(s.open(fixture_config()) == ar::Status::Ok && s.state() == ar::SessionState::Paused);
    JAGE_CHECK(s.update(kStep) == ar::Status::NotRunning);
    const ar::CameraRequest request{16, 12, 30, ar::Facing::Back};
    JAGE_CHECK(s.set_camera(request) == ar::Status::Ok);
    JAGE_CHECK(s.camera_config().image_width == 16 && s.camera_config().max_fps == 30);
    JAGE_CHECK(s.resume() == ar::Status::Ok);
    JAGE_CHECK(s.set_camera(request) == ar::Status::NotPaused);
    std::int64_t clock = 0;
    run_to(s, clock, 5);
    const std::uint64_t held = s.frame().index;
    JAGE_CHECK(s.pause() == ar::Status::Ok);
    JAGE_CHECK(s.update(clock += 10 * 1000000000LL) == ar::Status::NotRunning && s.frame().index == held);
    JAGE_CHECK(s.resume() == ar::Status::Ok);
    JAGE_CHECK(s.update(clock += kStep) == ar::Status::Ok);
    JAGE_CHECK(s.frame().index == held || s.frame().index == held + 1);
    ar::PlatformImage texture;
    JAGE_CHECK(s.camera_texture(texture) == ar::Status::Ok && texture.handle == nullptr && texture.width == 16 && texture.height == 12 && texture.luminance.size() == 16u * 12u);
    JAGE_CHECK(s.frame().background.valid && s.frame().background.width == 16 && s.frame().background.height == 12 && s.frame().background.buffer == 0);
    const jage::test::TempDir ar_video("ar-video");
    JAGE_CHECK(s.start_video(ar_video.child("ar.mp4")) == ar::Status::Unsupported);
    ar::ImageView image;
    JAGE_CHECK(s.camera_image(image) == ar::Status::Ok && image.width == 16 && image.luminance.size() == 16u * 12u);
    run_to(s, clock, 1000);
    JAGE_CHECK(s.state() == ar::SessionState::Finished);
    JAGE_CHECK(s.update(clock += kStep) == ar::Status::NotRunning);
}

// Acceptance: a replayed image carries the intrinsics of its own size, even from a recording whose frames name another stream size;
// the copy for other threads is the packed plane, and none after the close.
JAGE_TEST(replay, a_replayed_image_carries_the_intrinsics_of_its_size) {
    ar::Recording r = fixture();
    const ar::Intrinsics own = r.frames[5].frame.intrinsics;
    for (ar::RecordedFrame& rf : r.frames) {
        ar::Intrinsics& k = rf.frame.intrinsics;
        k = {k.fx * 2, k.fy * 2, k.cx * 2, k.cy * 2, k.width * 2, k.height * 2};
    }
    ar::SessionConfig c = fixture_config();
    c.data = std::make_shared<const ar::Recording>(r);
    ar::Session s;
    std::int64_t clock = 0;
    JAGE_CHECK(s.open(c) == ar::Status::Ok && s.resume() == ar::Status::Ok);
    run_to(s, clock, 6);
    ar::ImageView image, info;
    JAGE_CHECK(s.camera_image(image) == ar::Status::Ok && image.width == own.width && image.intrinsics == own);
    std::vector<std::uint8_t> packed(16u * 12u);
    JAGE_CHECK(s.copy_camera_image(packed, info) == ar::Status::Ok && info.intrinsics == own && std::equal(packed.begin(), packed.end(), image.luminance.begin()));
    s.close();
    JAGE_CHECK(s.copy_camera_image(packed, info) == ar::Status::NotOpen);
}

// Acceptance: the checked-in fixtures are the synthetic orbit's bytes in versions 1 and 2, both decode and encode back byte for byte, a version 2
// recording with anchors, detections and dropped counts round-trips, and the reader refuses malformed input with a reason.
JAGE_TEST(format, the_fixtures_are_the_synthetic_orbit_and_malformed_bytes_are_refused) {
    std::vector<std::uint8_t> bytes, v2;
    JAGE_CHECK(jage::platform::read_file(kFixture, bytes) && jage::platform::read_file(kFixtureV2, v2));
    ar::SynthesisOptions first;
    first.version = 1;
    JAGE_CHECK(bytes == ar::encode_recording(ar::synthesize_recording(first)));
    JAGE_CHECK(v2 == ar::encode_recording(ar::synthesize_recording({})));
    ar::Recording r;
    std::string error;
    JAGE_CHECK(ar::decode_recording(bytes, r, error) == ar::Status::Ok && r.frames.size() == 24 && r.version == 1 && ar::encode_recording(r) == bytes);
    JAGE_CHECK(ar::decode_recording(v2, r, error) == ar::Status::Ok && r.frames.size() == 24 && r.version == 2 && ar::encode_recording(r) == v2);
    JAGE_CHECK(r.frames[0].frame.index == 1 && r.frames[0].frame.sensor.present == 7 && !r.frames[0].imu.empty());
    std::vector<std::uint8_t> cut(bytes.begin(), bytes.end() - 1);
    JAGE_CHECK(ar::decode_recording(cut, r, error) == ar::Status::Corrupt && error.find("truncated") != std::string::npos);
    std::vector<std::uint8_t> many = bytes;
    many[8] = 0xFF;
    many[9] = 0xFF;
    many[10] = 0xFF;
    JAGE_CHECK(ar::decode_recording(many, r, error) == ar::Status::Corrupt && error.find("frame count") != std::string::npos);
    std::vector<std::uint8_t> state = bytes;
    state[52 + 8] = 9;
    JAGE_CHECK(ar::decode_recording(state, r, error) == ar::Status::Corrupt && error.find("tracking state") != std::string::npos);
    // version 2: anchors, a detection and the dropped counts survive the round trip
    JAGE_CHECK(ar::decode_recording(v2, r, error) == ar::Status::Ok);
    r.frames[3].anchors.push_back({5, {{0.5f, 0, -1}, {0, 0, 0, 1}}, ar::TrackingState::Tracking, 1});
    ar::Detection d;
    d.frame_timestamp_ns = r.frames[2].frame.timestamp_ns;
    d.id = 17;
    d.hamming = 1;
    d.margin = 61.25f;
    d.corners[0] = {2, 3};
    d.corners[1] = {9, 3};
    d.corners[2] = {9, 8};
    d.corners[3] = {2, 8};
    r.frames[3].detections.push_back(d);
    r.footer.frames_dropped = 4;
    r.footer.imu_dropped = 9;
    r.footer.taps_dropped = 1;
    const std::vector<std::uint8_t> full = ar::encode_recording(r);
    ar::Recording again;
    JAGE_CHECK(ar::decode_recording(full, again, error) == ar::Status::Ok && ar::encode_recording(again) == full);
    JAGE_CHECK(again.frames[3].anchors.size() == 1 && again.frames[3].detections.size() == 1 && again.frames[3].detections[0].margin == 61.25f && again.footer.frames_dropped == 4);
    // no footer, a record out of order, a footer that miscounts, an unknown version
    std::vector<std::uint8_t> open(full.begin(), full.end() - 64);
    JAGE_CHECK(ar::decode_recording(open, again, error) == ar::Status::Corrupt && error.find("no footer") != std::string::npos);
    std::vector<std::uint8_t> late = full;
    late[late.size() - 56] = 99;
    JAGE_CHECK(ar::decode_recording(late, again, error) == ar::Status::Corrupt && error.find("footer counts") != std::string::npos);
    std::vector<std::uint8_t> version = v2;
    version[6] = 3;
    JAGE_CHECK(ar::decode_recording(version, again, error) == ar::Status::Corrupt && error.find("reads 1 and 2") != std::string::npos);
    // the gap after a frame holds taps, detections and motion samples in that order: an imu record in front of a detections record is refused
    ar::RecordingReader reader;
    JAGE_CHECK(reader.open(full, error) == ar::Status::Ok);
    std::size_t detections_at = 0, imu_at = 0, imu_end = 0;
    for (ar::RecordKind k = ar::RecordKind::Frame; k != ar::RecordKind::End && imu_end == 0;) {
        const std::size_t at = reader.offset();
        JAGE_CHECK(reader.next(k, error) == ar::Status::Ok);
        if (k == ar::RecordKind::Detections) detections_at = at;
        if (k == ar::RecordKind::Imu && detections_at != 0) { imu_at = at; imu_end = reader.offset(); }
    }
    JAGE_CHECK(detections_at > 0 && imu_end > imu_at);
    std::vector<std::uint8_t> order(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(detections_at));
    order.insert(order.end(), full.begin() + static_cast<std::ptrdiff_t>(imu_at), full.begin() + static_cast<std::ptrdiff_t>(imu_end));
    order.insert(order.end(), full.begin() + static_cast<std::ptrdiff_t>(detections_at), full.begin() + static_cast<std::ptrdiff_t>(imu_at));
    order.insert(order.end(), full.begin() + static_cast<std::ptrdiff_t>(imu_end), full.end());
    JAGE_CHECK(order.size() == full.size() && ar::decode_recording(order, again, error) == ar::Status::Corrupt && error.find("out of order") != std::string::npos);
}

// The reader refuses timestamps, exposures and skews outside 0 to 2^60 ns and a negative zero in a pose without its flag, so whatever it
// accepts is safe to subtract and encodes back to its bytes.
JAGE_TEST(format, timestamps_out_of_range_and_a_negative_zero_without_its_flag_are_refused) {
    ar::SynthesisOptions o;
    o.frames = 4;
    o.image_width = 4, o.image_height = 2;
    o.imu_hz = 60;
    const ar::Recording base = ar::synthesize_recording(o);
    const auto refused = [](const ar::Recording& r, std::string_view why) {
        ar::Recording back;
        std::string error;
        const ar::Status s = ar::decode_recording(ar::encode_recording(r), back, error);
        return s == ar::Status::Corrupt && error.find(why) != std::string::npos;
    };
    ar::Recording first = base;
    first.frames[0].frame.timestamp_ns = INT64_MIN;
    JAGE_CHECK(refused(first, "timestamp out of range"));
    ar::Recording v1 = base;
    v1.version = 1;
    v1.frames[0].frame.timestamp_ns = -1;
    JAGE_CHECK(refused(v1, "timestamp out of range"));
    ar::Recording late = base;
    late.frames.back().imu.back().timestamp_ns = INT64_MAX;
    JAGE_CHECK(refused(late, "imu timestamp out of range"));
    ar::Recording exposure = base;
    exposure.frames[1].frame.sensor.exposure_ns = INT64_MAX;
    JAGE_CHECK(refused(exposure, "exposure or skew out of range"));
    ar::Recording zero = base;
    ar::CameraSensor& sensor = zero.frames[2].frame.sensor;
    sensor.present = static_cast<std::uint8_t>(sensor.present & ~ar::kSensorPose);
    sensor.physical = {};
    sensor.physical.position.y = -0.0f;
    JAGE_CHECK(refused(zero, "without its flag"));
    ar::Recording back;
    std::string error;
    JAGE_CHECK(ar::decode_recording(ar::encode_recording(base), back, error) == ar::Status::Ok);
}

// A detection of a frame the writer dropped, a frame that goes back in time (a looped replay starting over) and values the reader refuses
// are dropped and counted: the file the writer leaves always reads.
JAGE_TEST(capture, the_writer_drops_and_counts_what_its_reader_would_refuse) {
    const ar::Recording r = fixture();
    ar::RecordingWriter w;
    ar::RecordingHeader h;
    h.camera = r.camera;
    h.view_width = r.view_width;
    h.view_height = r.view_height;
    h.images = ar::CaptureImages::None;
    const jage::test::TempDir out_tmp_4("ar-capture-refusable.jagear", false);
    const std::string& out = out_tmp_4.path();
    JAGE_CHECK(w.open(out, h, std::size_t{64} << 20) == ar::Status::Ok);
    std::vector<std::uint8_t> payload;
    const auto frame = [&](std::size_t k, std::uint64_t index) {
        ar::Frame f = r.frames[k].frame;
        f.index = index;
        ar::encode_frame_payload({&f, nullptr, false, {}, {}, {}}, payload);
        std::vector<ar::ImuSample> none;
        payload = w.submit(std::move(payload), false, none, 0, nullptr);
    };
    frame(5, 1);
    ar::Detection d;
    d.frame_timestamp_ns = r.frames[6].frame.timestamp_ns;
    d.id = 3;
    w.submit_detections({&d, 1});
    d.frame_timestamp_ns = r.frames[5].frame.timestamp_ns;
    d.margin = std::numeric_limits<float>::quiet_NaN();
    w.submit_detections({&d, 1});
    d.margin = 40;
    w.submit_detections({&d, 1});
    std::vector<ar::ImuSample> imu{{ar::ImuKind::Gyroscope, 2000000000, {0, 0, 1}}, {ar::ImuKind::Gyroscope, 1000000000, {0, 0, 1}}};
    w.submit_imu(imu, 0);
    frame(2, 2);
    frame(7, 3);
    JAGE_CHECK(w.close() == ar::Status::Ok);
    ar::Recording got;
    std::string error;
    JAGE_CHECK(ar::read_recording(out, got, error) == ar::Status::Ok);
    JAGE_CHECK(got.frames.size() == 2 && got.footer.frames_dropped == 1 && got.footer.detections == 1 && got.footer.detections_dropped == 2);
    JAGE_CHECK(got.footer.imu == 1 && got.footer.imu_dropped == 1 && got.frames[0].detections.size() == 1 && got.frames[1].frame.index == 3);
    const ar::CaptureStats stats = w.stats();
    JAGE_CHECK(stats.frames == 2 && stats.frames_dropped == 1 && stats.detections == 1 && stats.detections_dropped == 2);
}

// A capture stopped before its first frame whose file cannot be written any more says so.
JAGE_TEST(capture, a_capture_stopped_before_its_first_frame_reports_a_file_it_cannot_write) {
    ar::Session s;
    const jage::test::TempDir out_tmp_5("ar-capture-unwritable.jagear", false);
    const std::string& out = out_tmp_5.path();
    JAGE_CHECK(s.open(fixture_config()) == ar::Status::Ok);
    JAGE_CHECK(s.start_capture(out) == ar::Status::Ok);
    JAGE_CHECK(jage::platform::remove_file(out) && jage::platform::create_directories(out));
    JAGE_CHECK(s.stop_capture() == ar::Status::Io && !s.capturing());
    (void)jage::platform::remove_directory(out);
}

// Acceptance: the writer counts what it drops, never leaves it out silently: a frame larger than the whole queue is dropped and named in
// the footer; half images are the 2 x 2 mean, every k-th frame keeps its image; a detection lands after its frame, one before the first is dropped.
JAGE_TEST(capture, dropped_frames_are_counted_and_the_image_modes_store_what_they_say) {
    const ar::Recording r = fixture();
    const auto capture = [&](const ar::CaptureOptions& o, const std::string& name, bool detect) {
        ar::Session s;
        const jage::test::TempDir out_tmp_6(name, false);
        const std::string& out = out_tmp_6.path();
        JAGE_CHECK(s.open(fixture_config()) == ar::Status::Ok);
        JAGE_CHECK(s.start_capture(out, o) == ar::Status::Ok);
        JAGE_CHECK(s.resume() == ar::Status::Ok);
        ar::Detection d;
        if (detect) JAGE_CHECK(s.capture_detections({&d, 1}) == ar::Status::Ok);
        std::int64_t clock = 0;
        while (s.state() == ar::SessionState::Running) {
            (void)s.update(clock += kStep);
            if (detect && s.frame().new_image && s.frame().index == 5) {
                d.frame_timestamp_ns = s.frame().timestamp_ns;
                d.id = 11;
                JAGE_CHECK(s.capture_detections({&d, 1}) == ar::Status::Ok);
            }
        }
        ar::CaptureStats stats;
        JAGE_CHECK(s.stop_capture(&stats) == ar::Status::Ok);
        ar::Recording got;
        std::string error;
        JAGE_CHECK(ar::read_recording(out, got, error) == ar::Status::Ok);
        return std::make_pair(got, stats);
    };
    ar::CaptureOptions tiny;
    tiny.queue_bytes = 64;
    const auto [dropped, dropped_stats] = capture(tiny, "ar-capture-dropped.jagear", false);
    JAGE_CHECK(dropped.frames.empty() && dropped.footer.frames_dropped == r.frames.size() && dropped_stats.frames_dropped == r.frames.size() && dropped_stats.frames == 0);
    ar::CaptureOptions half;
    half.images = ar::CaptureImages::Half;
    half.every = 3;
    const auto [halves, half_stats] = capture(half, "ar-capture-half.jagear", true);
    JAGE_CHECK(halves.frames.size() == r.frames.size() && halves.images == ar::CaptureImages::Half && halves.every == 3 && half_stats.images == 8);
    for (std::size_t i = 0; i < halves.frames.size(); ++i) {
        const ar::RecordedFrame& f = halves.frames[i];
        JAGE_CHECK((i % 3 == 0) == !f.luminance.empty());
        if (f.luminance.empty()) continue;
        JAGE_CHECK(f.image_width == 8 && f.image_height == 6);
        const std::vector<std::uint8_t>& full = r.frames[i].luminance;
        const int mean = (full[2 * 16 + 2] + full[2 * 16 + 3] + full[3 * 16 + 2] + full[3 * 16 + 3] + 2) / 4;
        JAGE_CHECK(f.luminance[1 * 8 + 1] == mean);
    }
    JAGE_CHECK(halves.frames[4].detections.size() == 1 && halves.frames[4].detections[0].id == 11 && halves.footer.detections_dropped == 1);
    ar::CaptureOptions none;
    none.images = ar::CaptureImages::None;
    const auto [plain, plain_stats] = capture(none, "ar-capture-none.jagear", false);
    JAGE_CHECK(plain.images == ar::CaptureImages::None && plain_stats.images == 0 && plain.frames.size() == r.frames.size() && plain.frames[3].luminance.empty());
    JAGE_CHECK(plain_stats.frame_thread_max_ns > 0 && plain_stats.bytes > 0 && plain_stats.imu_period_us == 0);
}

// Acceptance: a frame whose exposure and skew the backend reads late carries them in the file as if read at once: the writer resolves each
// frame's token before it writes the frame, and a frame it drops has its token released unread.
JAGE_TEST(capture, sensor_values_read_on_the_writer_thread_land_in_their_frame) {
    struct Resolved {
        int read = 0, dropped = 0;
    } seen;
    const ar::Recording r = fixture();
    const auto run = [&](std::size_t queue, const std::string& name) {
        ar::RecordingWriter w;
        w.set_sensor_resolver([](void* user, void* token, ar::CameraSensor* out) {
            auto* s = static_cast<Resolved*>(user);
            if (out == nullptr) { ++s->dropped; return; }
            ++s->read;
            out->present = ar::kSensorExposure | ar::kSensorSkew;
            out->exposure_ns = 1000 + static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(token));
            out->rolling_shutter_skew_ns = 16000000;
        }, &seen);
        ar::RecordingHeader h;
        h.camera = r.camera;
        h.view_width = r.view_width;
        h.view_height = r.view_height;
        h.images = ar::CaptureImages::None;
        const jage::test::TempDir out_tmp_7(name, false);
        const std::string& out = out_tmp_7.path();
        JAGE_CHECK(w.open(out, h, queue) == ar::Status::Ok);
        std::vector<std::uint8_t> payload;
        for (std::size_t i = 0; i < 6; ++i) {
            ar::Frame f = r.frames[i].frame;
            f.index = i + 1;
            f.sensor = {};
            f.sensor.present = ar::kSensorPose;
            f.sensor.physical = f.camera;
            ar::encode_frame_payload({&f, nullptr, false, {}, {}, {}}, payload);
            std::vector<ar::ImuSample> none;
            payload = w.submit(std::move(payload), false, none, 0, reinterpret_cast<void*>(static_cast<std::uintptr_t>(i + 1)));
        }
        JAGE_CHECK(w.close() == ar::Status::Ok && w.sensor_tokens() == 0);
        ar::Recording got;
        std::string error;
        JAGE_CHECK(ar::read_recording(out, got, error) == ar::Status::Ok);
        return got;
    };
    const ar::Recording got = run(std::size_t{64} << 20, "ar-capture-late-sensor.jagear");
    JAGE_CHECK(got.frames.size() == 6 && seen.read == 6 && seen.dropped == 0);
    for (std::size_t i = 0; i < got.frames.size(); ++i) {
        const ar::CameraSensor& s = got.frames[i].frame.sensor;
        JAGE_CHECK(s.present == 7 && s.exposure_ns == 1001 + static_cast<std::int64_t>(i) && s.rolling_shutter_skew_ns == 16000000 && same_bits(s.physical, r.frames[i].frame.camera));
    }
    seen = {};
    const ar::Recording none = run(64, "ar-capture-late-sensor-dropped.jagear");
    JAGE_CHECK(none.frames.empty() && none.footer.frames_dropped == 6 && seen.read == 0 && seen.dropped == 6);
}

// Acceptance: the vibration bands give the RMS of a sine in its band, and the cross-correlation finds an injected offset of the motion
// samples' clock within 1 ms on a synthetic ride; a camera that does not turn has no offset to find.
JAGE_TEST(imu, the_bands_and_the_clock_offset_of_a_synthetic_ride) {
    std::vector<ar::ImuSample> sine;
    for (int i = 0; i < 4000; ++i) {
        const double t = static_cast<double>(i) / 200;
        sine.push_back({ar::ImuKind::Gyroscope, 5000000LL * i,
                        {static_cast<float>(0.3 * std::sin(2 * 3.14159265358979323846 * 7 * t)), 0, static_cast<float>(0.1 * std::sin(2 * 3.14159265358979323846 * 40 * t))}});
    }
    const ar::ImuTrack track = ar::imu_track(sine, ar::ImuKind::Gyroscope, ar::kImuBandEdges);
    JAGE_CHECK(track.samples == 4000 && std::fabs(track.hz - 200) < 0.01 && track.bands.size() == 5);
    JAGE_CHECK(std::fabs(track.bands[2].rms - 0.3 / std::sqrt(2.0)) < 0.006 && std::fabs(track.bands[4].rms - 0.1 / std::sqrt(2.0)) < 0.002);
    JAGE_CHECK(track.bands[0].rms < 0.003 && track.bands[1].rms < 0.01 && track.bands[3].rms < 0.01 && track.bands[4].covered);
    for (const double injected : {7.3, -12.6}) {
        ar::SynthesisOptions o;
        o.frames = 300;
        o.images = false;
        o.imu_offset_ns = static_cast<std::int64_t>(injected * 1e6);
        const ar::Recording ride = ar::synthesize_recording(o);
        std::vector<ar::PoseSample> poses;
        std::vector<ar::ImuSample> imu;
        for (const ar::RecordedFrame& f : ride.frames) {
            poses.push_back({f.frame.timestamp_ns, f.frame.sensor.physical.rotation, f.frame.tracking == ar::TrackingState::Tracking});
            imu.insert(imu.end(), f.imu.begin(), f.imu.end());
        }
        const ar::TimeOffset found = ar::imu_time_offset(poses, imu);
        JAGE_CHECK(found.found && std::fabs(found.offset_ms - injected) < 1.0 && found.correlation > 0.9);
    }
    std::vector<ar::PoseSample> still;
    for (int i = 0; i < 100; ++i) still.push_back({33333333LL * i, {0, 0, 0, 1}, true});
    const ar::TimeOffset none = ar::imu_time_offset(still, sine);
    JAGE_CHECK(!none.found && none.reason.find("too little") != std::string::npos);
}

// A track with a long gap between samples keeps only its valid grid (no allocation of the gap), and motion samples on a clock that started
// seconds apart from the frames' are found there.
JAGE_TEST(imu, a_gap_in_the_samples_costs_nothing_and_clocks_seconds_apart_are_found) {
    std::vector<ar::ImuSample> gap;
    for (const std::int64_t t : {std::int64_t{0}, std::int64_t{1}, std::int64_t{2}, std::int64_t{1000000000000}}) gap.push_back({ar::ImuKind::Gyroscope, t, {0, 0, 1}});
    const ar::ImuTrack sparse = ar::imu_track(gap, ar::ImuKind::Gyroscope, ar::kImuBandEdges);
    JAGE_CHECK(sparse.samples == 4 && sparse.bands.size() == 5 && sparse.bands[0].rms == 0);
    ar::SynthesisOptions o;
    o.frames = 300;
    o.images = false;
    o.imu_offset_ns = 4000000000;
    const ar::Recording ride = ar::synthesize_recording(o);
    std::vector<ar::PoseSample> poses;
    std::vector<ar::ImuSample> imu;
    for (const ar::RecordedFrame& f : ride.frames) {
        poses.push_back({f.frame.timestamp_ns, f.frame.sensor.physical.rotation, f.frame.tracking == ar::TrackingState::Tracking});
        imu.insert(imu.end(), f.imu.begin(), f.imu.end());
    }
    const ar::TimeOffset found = ar::imu_time_offset(poses, imu);
    JAGE_CHECK(found.found && std::fabs(found.offset_ms - 4000) < 1.0 && found.correlation > 0.9);
}

// Acceptance: the lens of ARCore's OpenGL projection gives the renderer's projection: the same x and y, depth 0 at near and 1 at far.
JAGE_TEST(projection, the_gl_projection_becomes_the_renderers_zero_to_one_depth) {
    const float l = -0.07f, rr = 0.05f, b = -0.11f, t = 0.1f, n = 0.1f, f = 50;
    const float gl[16] = {2 * n / (rr - l), 0, 0, 0, 0, 2 * n / (t - b), 0, 0, (rr + l) / (rr - l), (t + b) / (t - b), -(f + n) / (f - n), -1, 0, 0, -2 * f * n / (f - n), 0};
    const ar::Lens lens = ar::lens_from_gl(std::span<const float, 16>(gl));
    const jage::scene::Mat4 p = ar::projection(lens, n, f);
    for (const int i : {0, 1, 4, 5, 8, 9, 11}) JAGE_CHECK(p.m[i] == gl[i]);
    auto depth = [&](float z) { const jage::schema::Vec4 c = p.transform({0.01f, -0.02f, z, 1}); return c.z / c.w; };
    JAGE_CHECK(std::fabs(depth(-n)) < 1e-6f && std::fabs(depth(-f) - 1) < 1e-5f);
    const ar::Lens symmetric{1.5f / 0.5625f, 1.5f, 0, 0};
    const jage::scene::Mat4 a = ar::projection(symmetric, n, f);
    JAGE_CHECK(a.m[10] == f / (n - f) && a.m[14] == n * f / (n - f));
    JAGE_CHECK(std::fabs(ar::vertical_fov_degrees({1, 1, 0, 0}) - 90) < 1e-4f);
}

// Acceptance: the background's texture coordinates turn a back camera's landscape sensor image upright for each display rotation and
// crop it to cover the view: portrait shows 80 % of a 16:9 image's height across, landscape 80 % of its rows.
JAGE_TEST(projection, the_background_turns_the_sensor_image_upright_and_crops_it_to_the_view) {
    const auto corners = [](std::uint32_t rotation, std::uint32_t vw, std::uint32_t vh, ar::Facing facing, const float (&want)[8]) {
        ar::Vec2 uv[4];
        ar::background_uvs(rotation, vw, vh, 1920, 1080, facing, uv);
        bool ok = true;
        for (int i = 0; i < 4; ++i) ok = ok && std::fabs(uv[i].x - want[2 * i]) < 1e-6f && std::fabs(uv[i].y - want[2 * i + 1]) < 1e-6f;
        return ok;
    };
    JAGE_CHECK(corners(0, 1080, 2400, ar::Facing::Back, {0, 0.9f, 0, 0.1f, 1, 0.9f, 1, 0.1f}));
    JAGE_CHECK(corners(1, 2400, 1080, ar::Facing::Back, {0, 0.1f, 1, 0.1f, 0, 0.9f, 1, 0.9f}));
    JAGE_CHECK(corners(2, 1080, 2400, ar::Facing::Back, {1, 0.1f, 1, 0.9f, 0, 0.1f, 0, 0.9f}));
    JAGE_CHECK(corners(3, 2400, 1080, ar::Facing::Back, {1, 0.9f, 0, 0.9f, 1, 0.1f, 0, 0.1f}));
    JAGE_CHECK(corners(0, 1080, 2400, ar::Facing::Front, {1, 0.9f, 1, 0.1f, 0, 0.9f, 0, 0.1f}));
}

namespace {

// A device backend stand-in in ARCore's slot: the null backend, not ready (Status::Pending) for the first opens.
int g_pending = 0;
class PendingBackend final : public ar::Backend {
public:
    std::string_view name() const noexcept override { return "pending"; }
    ar::Status configure(const ar::SessionConfig& c) override {
        if (g_pending > 0) {
            --g_pending;
            return ar::Status::Pending;
        }
        return inner_->configure(c);
    }
    std::vector<ar::CameraConfig> camera_configs() const override { return inner_->camera_configs(); }
    ar::Status set_camera(const ar::CameraConfig& c) override { return inner_->set_camera(c); }
    ar::Status resume() override { return inner_->resume(); }
    ar::Status pause() override { return inner_->pause(); }
    void set_display(std::uint32_t r, std::uint32_t w, std::uint32_t h) override { inner_->set_display(r, w, h); }
    ar::Status update(std::int64_t clock, ar::Frame& f) override { return inner_->update(clock, f); }
    ar::Status camera_image(ar::ImageView& out) const override { return inner_->camera_image(out); }
    ar::Status camera_texture(ar::PlatformImage& out) const override { return inner_->camera_texture(out); }
    std::span<const ar::Plane> planes() const noexcept override { return inner_->planes(); }
    std::span<const ar::FeaturePoint> points() const noexcept override { return inner_->points(); }
    ar::Status hit_test(const ar::Frame& f, ar::Vec2 p, std::vector<ar::Hit>& out) const override { return inner_->hit_test(f, p, out); }
    ar::Status create_anchor(const ar::Pose& p, std::uint64_t t, std::uint64_t& id) override { return inner_->create_anchor(p, t, id); }
    ar::Status anchor(std::uint64_t id, ar::AnchorInfo& out) const override { return inner_->anchor(id, out); }
    ar::Status remove_anchor(std::uint64_t id) override { return inner_->remove_anchor(id); }
    std::vector<ar::AnchorInfo> anchors() const override { return inner_->anchors(); }
    ar::Status start_video(std::string_view p) override { return inner_->start_video(p); }
    ar::Status stop_video() override { return inner_->stop_video(); }
    bool finished() const noexcept override { return inner_->finished(); }

private:
    std::unique_ptr<ar::Backend> inner_ = ar::make_null_backend();
};
std::unique_ptr<ar::Backend> make_pending() { return std::make_unique<PendingBackend>(); }

void keep_ar_lines(const jage::core::Diagnostic& d, void* user) {
    if (d.subsystem == "ar") static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
}

}  // namespace

// Acceptance (the device proof's form): the report writes one line per camera frame with tracking, pose, light and thermal, sums the
// camera's path, fails short of its frames, and waits through a device that is not ready yet, as the ECS system does.
JAGE_TEST(report, the_report_logs_every_frame_and_waits_for_a_pending_device) {
    std::vector<std::string> lines;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink(&keep_ar_lines, &lines);
    const ar::Recording r = fixture();
    ar::ReportOptions o;
    o.config = fixture_config();
    o.frames = 24;
    o.hz = 60;
    ar::ReportResult result;
    JAGE_CHECK(ar::run_report(o, result) == ar::Status::Ok);
    JAGE_CHECK(result.frames == 24 && result.tracking == 21 && result.path_m > 0.5f && result.span_m > 0.5f && result.span_m <= result.path_m);
    std::vector<std::string> frames;
    for (const std::string& l : lines) if (l.starts_with("frame ")) frames.push_back(l);
    JAGE_CHECK(frames.size() == 24);
    ar::Frame shown = r.frames[10].frame;
    shown.index = 11;
    shown.new_image = true;
    const ar::RecordedFrame& rf = r.frames[10];
    shown.background = {true, rf.image_width, rf.image_height, 0, {}, 0, 0};
    ar::background_uvs(r.display_rotation, r.view_width, r.view_height, rf.image_width, rf.image_height, r.camera.facing, shown.background.uv);
    shown.texture_intrinsics = ar::scaled_intrinsics(rf.frame.intrinsics, rf.image_width, rf.image_height);
    const ar::ImageView image{rf.image_width, rf.image_height, rf.frame.timestamp_ns, rf.luminance, rf.frame.intrinsics, rf.image_width};
    JAGE_CHECK(frames.size() > 10 && frames[10] == ar::frame_line(shown, &image, ar::Status::Ok, rf.points) && frames[10].find(" image 16x12 t 1333333330 stride 16 y-mean ") != std::string::npos &&
               frames[10].find(" background 16x12 format 0x0 buffer 0 epoch 0 uv ") != std::string::npos && frames[10].find(" lens (") != std::string::npos);
    // the synthetic lens is its intrinsics through the view's crop: the scene meets the image at every tracked point
    JAGE_CHECK(frames[10].ends_with(" reprojection 0.00 px over 8 points") && frames[0].ends_with(" reprojection none"));
    JAGE_CHECK(result.same_frame == 24 && result.reprojection_frames == 21 && result.reprojection_max < 0.01f);
    const auto mean = [](const std::string& l) { return l.substr(l.find("y-mean"), 14); };
    JAGE_CHECK(mean(frames[0]) != mean(frames[1]));
    JAGE_CHECK(frames[0].find("tracking paused failure insufficient-features") != std::string::npos && frames[5].find("tracking tracking failure none") != std::string::npos);
    JAGE_CHECK(!lines.empty() && lines.back().find("24 of 24 frames") != std::string::npos && lines.back().ends_with("passed"));
    JAGE_CHECK(lines.back().find("buffers acquired 0 released 0 held 0") != std::string::npos && result.buffers.held == 0);
    o.frames = 30;
    JAGE_CHECK(ar::run_report(o, result) == ar::Status::NotRunning && result.frames == 24 && lines.back().ends_with("failed"));
    // the device slot answers Pending twice: the report opens at the third try, the ECS system shows Closed until then
    ar::register_backend(ar::BackendKind::ArCore, &make_pending);
    g_pending = 2;
    lines.clear();
    o.config.backend = ar::BackendKind::Auto;
    o.frames = 24;
    JAGE_CHECK(ar::run_report(o, result) == ar::Status::Ok && result.frames == 24 && g_pending == 0);
    JAGE_CHECK(std::count_if(lines.begin(), lines.end(), [](const std::string& l) { return l.find("not ready") != std::string::npos; }) == 1);
    JAGE_CHECK(std::any_of(lines.begin(), lines.end(), [](const std::string& l) { return l.find("backend arcore") != std::string::npos; }));
    jage::core::set_diagnostic_sink(before, before_user);
    ar::link_ar_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity session = w.create<ar::ArSession>();
    w.get<ar::ArSession>(session)->backend = ar::BackendKind::ArCore;
    w.get<ar::ArSession>(session)->recording = jage::schema::intern(kFixture);
    g_pending = 2;
    sim.run(1);
    JAGE_CHECK(w.get_read<ar::ArSession>(session)->state == ar::SessionState::Closed);
    sim.run(1);
    JAGE_CHECK(w.get_read<ar::ArSession>(session)->state == ar::SessionState::Closed);
    sim.run(1);
    JAGE_CHECK(w.get_read<ar::ArSession>(session)->state == ar::SessionState::Running && g_pending == 0);
    ar::release(w);
    ar::register_backend(ar::BackendKind::ArCore, nullptr);
}

// Acceptance: the ARCore backend's conversions, which the Android build checks against arcore_c_api.h and android/thermal.h.
JAGE_TEST(arcore, arcores_numbers_become_jages_values) {
    namespace ac = ar::arcore;
    const std::array<float, 7> raw = {0.1f, 0.2f, 0.3f, 0.9f, 1.0f, 2.0f, 3.0f};
    const ar::Pose p = ac::pose_from_raw(raw);
    JAGE_CHECK(p.position.x == 1.0f && p.position.z == 3.0f && p.rotation.x == 0.1f && p.rotation.w == 0.9f);
    std::array<float, 7> back{};
    ac::raw_from_pose(p, back);
    JAGE_CHECK(back == raw);
    JAGE_CHECK(ac::tracking_from(0) == ar::TrackingState::Tracking && ac::tracking_from(2) == ar::TrackingState::Stopped && ac::tracking_from(7) == ar::TrackingState::Stopped);
    JAGE_CHECK(ac::failure_from(5) == ar::TrackingFailure::CameraUnavailable && ac::failure_from(9) == ar::TrackingFailure::BadState);
    JAGE_CHECK(ac::plane_type_from(2) == ar::PlaneType::Vertical && ac::facing_from(1) == ar::Facing::Front && ac::facing_from(0) == ar::Facing::Back);
    JAGE_CHECK(ac::thermal_from(ac::kThermalError) == ar::ThermalStatus::Unknown && ac::thermal_from(3) == ar::ThermalStatus::Severe && ac::thermal_from(6) == ar::ThermalStatus::Shutdown);
    JAGE_CHECK(ac::thermal_from(7) == ar::ThermalStatus::Unknown && ac::target_fps_filter() == 3u);
    JAGE_CHECK(ac::availability_from(1) == ac::Availability::Checking && ac::availability_from(203) == ac::Availability::Installed);
    JAGE_CHECK(ac::availability_from(201) == ac::Availability::NeedsInstall && ac::availability_from(202) == ac::Availability::NeedsInstall);
    JAGE_CHECK(ac::availability_from(100) == ac::Availability::Unsupported && ac::availability_from(2) == ac::Availability::Unsupported && ac::availability_from(0) == ac::Availability::Unsupported);
    JAGE_CHECK(ac::status_from(-5) == ar::Status::NotTracking && ac::status_from(-11) == ar::Status::ResourceExhausted && ac::status_from(-3) == ar::Status::NotRunning);
    JAGE_CHECK(ac::status_from(-2) == ar::Status::Unsupported && ac::status_text(-105) == "AR_UNAVAILABLE_USER_DECLINED_INSTALLATION");
    JAGE_CHECK(ar::kArCoreNotice.find("Google Play Services for AR (ARCore)") != std::string_view::npos && ar::status_name(ar::Status::Pending) == "pending");
}

// Acceptance: the pick compares the request with the size it names, the texture's or the CPU image's, after facing and frame
// rate; the report names the focus asked for and lists every config with its sizes, fps range, stabilisation and the chosen one.
JAGE_TEST(report, the_pick_compares_the_named_size_and_the_report_lists_every_config) {
    const std::vector<ar::CameraConfig> configs = {
        {640, 480, 1920, 1080, 30, 30, ar::Facing::Back, false},
        {1920, 1080, 1920, 1080, 30, 30, ar::Facing::Back, true},
        {1280, 720, 1280, 720, 30, 30, ar::Facing::Back, false},
        {1920, 1080, 1920, 1080, 30, 30, ar::Facing::Front, false},
        {1920, 1080, 1920, 1080, 15, 30, ar::Facing::Back, false},
        {1920, 1080, 1920, 1080, 60, 60, ar::Facing::Back, true},
    };
    ar::CameraRequest r;
    JAGE_CHECK(ar::pick_camera_config(configs, r) == 0);
    r.match = ar::CameraMatch::Image;
    JAGE_CHECK(ar::pick_camera_config(configs, r) == 1);
    r.width = 1280;
    r.height = 720;
    JAGE_CHECK(ar::pick_camera_config(configs, r) == 2);
    r.width = 640;
    r.height = 480;
    JAGE_CHECK(ar::pick_camera_config(configs, r) == 0);
    r.match = ar::CameraMatch::Texture;
    JAGE_CHECK(ar::pick_camera_config(configs, r) == 2);
    r = {1920, 1080, 60, ar::Facing::Back, ar::CameraMatch::Image};
    JAGE_CHECK(ar::pick_camera_config(configs, r) == 5);
    r.facing = ar::Facing::Front;
    JAGE_CHECK(ar::pick_camera_config(configs, r) == 3);
    JAGE_CHECK(ar::pick_camera_config({}, r) == 0);
    ar::SessionConfig c;
    c.focus = ar::FocusMode::Fixed;
    c.camera = {1920, 1080, 30, ar::Facing::Back, ar::CameraMatch::Image};
    const std::vector<std::string> lines = ar::config_lines(configs, configs[1], c);
    JAGE_CHECK(lines.size() == 7 && lines[0] == "report: focus fixed, camera asked 1920x1080 at 30 fps matched by its cpu image size, 6 configs");
    JAGE_CHECK(lines[1] == "report: config 0: cpu 640x480, texture 1920x1080, 30-30 fps, back, stabilization no");
    JAGE_CHECK(lines[2] == "report: config 1: cpu 1920x1080, texture 1920x1080, 30-30 fps, back, stabilization yes, chosen");
    JAGE_CHECK(lines[4] == "report: config 3: cpu 1920x1080, texture 1920x1080, 30-30 fps, front, stabilization no");
    JAGE_CHECK(ar::focus_line({}) == "report: focus in use unknown (no image metadata)");
    JAGE_CHECK(ar::focus_line({true, 0, 0.25f}) == "report: focus in use: autofocus off, lens at 0.250 diopters");
    ar::CameraExposure unsup;
    unsup.requested_max_ns = 4000000;
    unsup.last_exposure_ns = 12000000;
    JAGE_CHECK(ar::exposure_line(unsup).find("exposure_cap: unsupported (no ultra-wide camera)") != std::string::npos);
    ar::CameraExposure sup;
    sup.cap_supported = true;
    sup.requested_max_ns = 4000000;
    sup.applied_max_ns = 4000000;
    sup.min_ns = 100000;
    sup.max_ns = 33000000;
    sup.last_exposure_ns = 3900000;
    sup.iso = 200.0f;
    sup.max_iso = 1600.0f;
    sup.exposure_offset = -0.25f;
    JAGE_CHECK(ar::exposure_line(sup).find("requested 4.000 ms, applied 4.000 ms") != std::string::npos);
}
