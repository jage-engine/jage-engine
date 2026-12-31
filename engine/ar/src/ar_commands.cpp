// The CLI twin (`jage ar`, MCP `cli.ar`): recordings, synthetic rides, added shake, marker tracking, the route; the test-scene probes (manual 40).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "jage/core/saturate.hpp"
#include "jage/ar/backend.hpp"
#include "jage/ar/inspect.hpp"
#include "jage/ar/recording.hpp"
#include "jage/ar/report.hpp"
#include "jage/ar/mapping.hpp"
#include "jage/ar/track.hpp"
#include "jage/ar/markers.hpp"
#include "jage/ar/ride.hpp"
#include "jage/ar/route.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::ar {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string hex(std::uint64_t h) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h)); return b; }
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }
Value num(float v) { return Value(static_cast<double>(v)); }
Value vec(Vec3 v) { return Value(Array{num(v.x), num(v.y), num(v.z)}); }
Value quat(Quat q) { return Value(Array{num(q.x), num(q.y), num(q.z), num(q.w)}); }
void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args) if (a == name) return true;
    return false;
}
// A number in JSON's grammar (no locale, no inf or nan, no hex) and finite.
bool number_of(std::string_view text, double& out) {
    core::json::Value v;
    core::json::ParseError pe;
    if (text.empty() || !core::json::parse(text, v, pe) || !v.is_number() || !std::isfinite(v.as_double())) return false;
    out = v.as_double();
    return true;
}
bool whole_of(std::string_view text, std::uint32_t& out) {
    double d = 0;
    if (!number_of(text, d) || d < 0 || d > 4294967295.0 || d != std::floor(d)) return false;
    out = static_cast<std::uint32_t>(d);
    return true;
}
// The first option value of a command that is not the number it takes; the command refuses it as usage before it acts.
constinit thread_local std::optional<std::string> refused_slot;
std::string& refused_value() noexcept { return refused_slot ? *refused_slot : refused_slot.emplace(); }
void refuse(std::string_view name, std::string_view value, std::string_view takes) {
    std::string& refused = refused_value();
    if (refused.empty()) refused = std::string(name) + " takes " + std::string(takes) + ", not " + std::string(value);
}
bool refused_number() {
    std::string& refused = refused_value();
    if (refused.empty()) return false;
    std::printf("%s\n", refused.c_str());
    refused.clear();
    return true;
}
std::uint32_t count(std::span<const std::string_view> args, std::string_view name, std::uint32_t fallback) {
    const std::string v = option(args, name, "");
    std::uint32_t n = fallback;
    if (!v.empty() && !whole_of(v, n)) refuse(name, v, "a whole number from 0"), n = fallback;
    return n;
}
float real(std::span<const std::string_view> args, std::string_view name, float fallback) {
    const std::string v = option(args, name, "");
    double d = 0;
    if (v.empty()) return fallback;
    if (!number_of(v, d) || std::fabs(d) > 3.4e38) {
        refuse(name, v, "a finite number");
        return fallback;
    }
    return static_cast<float>(d);
}
bool size_option(std::span<const std::string_view> args, std::string_view name, std::uint32_t& w, std::uint32_t& h) {
    const std::string v = option(args, name, "");
    if (v.empty()) return true;
    const std::size_t x = v.find('x');
    if (x == std::string::npos) return false;
    return whole_of(std::string_view(v).substr(0, x), w) && whole_of(std::string_view(v).substr(x + 1), h) && w > 0 && h > 0;
}

Value hits_value(const std::vector<Hit>& hits) {
    Array out;
    for (const Hit& h : hits)
        out.push_back(Value(Object{{"kind", Value(h.kind == HitKind::Plane ? "plane" : "point")}, {"trackable", whole(h.trackable)}, {"position", vec(h.pose.position)},
                                   {"rotation", quat(h.pose.rotation)}, {"distance", num(h.distance)}}));
    return Value(std::move(out));
}

struct ReplayTap { std::uint64_t frame = 0; Vec2 screen{}; bool done = false; };

struct ReplayResult {
    std::uint64_t chain = 0;
    std::uint64_t steps = 0;
    std::vector<std::uint64_t> hashes;
    Array taps;
};

// Steps a session over a recording at hz until it finishes or max_steps run, tapping where asked; the chain of state hashes.
Status replay(const SessionConfig& config, std::uint32_t hz, std::uint64_t max_steps, std::vector<ReplayTap>& taps, std::string_view capture, Session& session, ReplayResult& out) {
    Status s = session.open(config);
    if (s != Status::Ok) return s;
    if (!capture.empty() && (s = session.start_capture(capture)) != Status::Ok) return s;
    if ((s = session.resume()) != Status::Ok) return s;
    const std::uint64_t rate = hz == 0 ? 60 : hz;
    for (std::uint64_t k = 1; k <= max_steps && session.state() == SessionState::Running; ++k) {
        if ((s = session.update(static_cast<std::int64_t>((k / rate) * 1000000000u + (k % rate) * 1000000000u / rate))) != Status::Ok) return s;
        ++out.steps;
        for (ReplayTap& t : taps) {
            if (t.done || t.frame != session.frame().index || !session.frame().new_image) continue;
            std::vector<Hit> hits;
            (void)session.hit_test(t.screen, hits);
            t.done = true;
            out.taps.push_back(Value(Object{{"frame", whole(t.frame)}, {"screen", Value(Array{num(t.screen.x), num(t.screen.y)})}, {"hits", hits_value(hits)}}));
        }
        const std::uint64_t h = session.state_hash();
        out.hashes.push_back(h);
        out.chain = core::xxh64(&h, sizeof h, out.chain);
    }
    if (!capture.empty()) s = session.stop_capture();
    return s;
}

constexpr std::string_view kFailures[6] = {"none", "bad-state", "insufficient-light", "excessive-motion", "insufficient-features", "camera-unavailable"};

Value quantiles(std::vector<double>& v) {
    if (v.empty()) return Value();
    std::sort(v.begin(), v.end());
    const auto at = [&v](double q) { return Value(v[static_cast<std::size_t>(q * static_cast<double>(v.size() - 1))]); };
    return Value(Object{{"frames", whole(v.size())}, {"min", Value(v.front())}, {"median", at(0.5)}, {"p95", at(0.95)}, {"max", Value(v.back())}});
}

Value track_value(const ImuTrack& t) {
    Array bands;
    for (const ImuBand& b : t.bands) bands.push_back(Value(Object{{"hz", Value(Array{Value(b.low_hz), Value(b.high_hz)})}, {"rms", b.covered ? Value(b.rms) : Value()}}));
    return Value(Object{{"samples", whole(t.samples)}, {"hz", Value(t.hz)}, {"bands", Value(std::move(bands))}});
}

// One pass over the records: nothing of a long ride is held but the poses, the exposures and the motion samples.
int cmd_inspect(std::span<const std::string_view> rest) {
    if (rest.empty()) { std::printf("usage: jage ar inspect <recording>\n"); return 2; }
    RecordingReader reader;
    std::string error;
    if (reader.open(rest[0], error) != Status::Ok) { std::printf("%s\n", error.c_str()); return 1; }
    const RecordingHeader& h = reader.header();
    std::vector<PoseSample> poses;
    std::vector<ImuSample> imu;
    std::vector<double> exposure, skew;
    std::uint64_t frames = 0, states[3] = {}, failures[6] = {}, taps = 0, detections = 0, stored = 0, missing = 0, previous = 0;
    std::size_t planes = 0, points = 0, anchors = 0;
    std::int64_t first = 0, last = 0;
    std::uint32_t stored_w = 0, stored_h = 0;
    bool complete = true, footer = false;
    for (;;) {
        RecordKind kind = RecordKind::End;
        if (reader.next(kind, error) != Status::Ok) { complete = false; break; }
        if (kind == RecordKind::End) break;
        if (kind == RecordKind::Taps) taps += reader.taps().size();
        else if (kind == RecordKind::Detections) detections += reader.detections().size();
        else if (kind == RecordKind::Imu) imu.insert(imu.end(), reader.imu().begin(), reader.imu().end());
        else if (kind == RecordKind::Footer) footer = true;
        if (kind != RecordKind::Frame) continue;
        const RecordedFrame& rf = reader.frame();
        const Frame& f = rf.frame;
        if (frames == 0) first = f.timestamp_ns;
        else if (h.version >= 2 && f.index > previous + 1) missing += f.index - previous - 1;
        previous = f.index;
        last = f.timestamp_ns;
        ++frames;
        ++states[static_cast<std::size_t>(f.tracking)];
        ++failures[static_cast<std::size_t>(f.failure)];
        planes = std::max(planes, rf.planes.size());
        points = std::max(points, rf.points.size());
        anchors = std::max(anchors, rf.anchors.size());
        if (!rf.luminance.empty()) {
            ++stored;
            if (stored_w == 0) { stored_w = rf.image_width; stored_h = rf.image_height; }
        }
        if ((f.sensor.present & kSensorExposure) != 0) exposure.push_back(static_cast<double>(f.sensor.exposure_ns) / 1e6);
        if ((f.sensor.present & kSensorSkew) != 0) skew.push_back(static_cast<double>(f.sensor.rolling_shutter_skew_ns) / 1e6);
        const bool physical = (f.sensor.present & kSensorPose) != 0;
        poses.push_back({f.timestamp_ns, physical ? f.sensor.physical.rotation : f.camera.rotation, f.tracking == TrackingState::Tracking});
    }
    const std::span<const std::uint8_t> bytes = reader.bytes();
    const double n = frames > 0 ? static_cast<double>(frames) : 1.0;
    Object failure_counts;
    for (std::size_t i = 0; i < 6; ++i) failure_counts.emplace_back(std::string(kFailures[i]), whole(failures[i]));
    Object out{{"version", whole(h.version)}, {"complete", Value(complete)}, {"error", complete ? Value() : Value(error)},
               {"frames", whole(frames)}, {"seconds", Value(static_cast<double>(last - first) / 1e9)}, {"bytes", whole(bytes.size())},
               {"hash", Value(hex(core::xxh64(bytes.data(), bytes.size(), 0)))},
               {"camera", Value(Object{{"image", Value(Array{whole(h.camera.image_width), whole(h.camera.image_height)})},
                                       {"texture", Value(Array{whole(h.camera.texture_width), whole(h.camera.texture_height)})},
                                       {"fps", Value(Array{whole(h.camera.min_fps), whole(h.camera.max_fps)})},
                                       {"facing", Value(h.camera.facing == Facing::Back ? "back" : "front")}})},
               {"view", Value(Array{whole(h.view_width), whole(h.view_height)})}, {"rotation", whole(h.display_rotation)},
               {"stored_image", stored_w != 0 ? Value(Array{whole(stored_w), whole(stored_h)}) : Value()},
               {"images", Value(Object{{"mode", Value(h.images == CaptureImages::None ? "none" : h.images == CaptureImages::Half ? "half" : "full")},
                                       {"every", whole(h.every)}, {"stored", whole(stored)}})},
               {"tracking_frames", whole(states[0])},
               {"tracking", Value(Object{{"tracking", Value(static_cast<double>(states[0]) / n)}, {"paused", Value(static_cast<double>(states[1]) / n)},
                                         {"stopped", Value(static_cast<double>(states[2]) / n)}})},
               {"failures", Value(std::move(failure_counts))}, {"missing_indices", whole(missing)}};
    if (h.version >= 2) {
        const RecordingFooter& f = reader.footer();
        out.emplace_back("dropped", footer ? Value(Object{{"frames", whole(f.frames_dropped)}, {"imu", whole(f.imu_dropped)}, {"detections", whole(f.detections_dropped)},
                                                         {"taps", whole(f.taps_dropped)}})
                                           : Value());
    }
    out.emplace_back("exposure_ms", quantiles(exposure));
    out.emplace_back("skew_ms", quantiles(skew));
    const ImuTrack gyro = imu_track(imu, ImuKind::Gyroscope, kImuBandEdges), accel = imu_track(imu, ImuKind::Accelerometer, kImuBandEdges);
    const TimeOffset offset = imu_time_offset(poses, imu);
    out.emplace_back("imu", Value(Object{{"gyroscope", track_value(gyro)}, {"accelerometer", track_value(accel)},
                                         {"offset", Value(Object{{"found", Value(offset.found)}, {"ms", offset.found ? Value(offset.offset_ms) : Value()},
                                                                 {"correlation", Value(offset.correlation)}, {"intervals", whole(offset.intervals)},
                                                                 {"pose_rate_rms", Value(offset.pose_rate_rms)},
                                                                 {"reason", offset.reason.empty() ? Value() : Value(offset.reason)}})}}));
    out.emplace_back("max_anchors", whole(anchors));
    out.emplace_back("detections", whole(detections));
    out.emplace_back("max_planes", whole(planes));
    out.emplace_back("max_points", whole(points));
    out.emplace_back("taps", whole(taps));
    print(Value(std::move(out)));
    return complete ? 0 : 1;
}

int cmd_replay(std::span<const std::string_view> rest) {
    if (rest.empty()) { std::printf("usage: jage ar replay <recording> [--hz n] [--steps n] [--loop] [--tap frame:x,y]... [--capture out.jagear]\n"); return 2; }
    SessionConfig config;
    config.backend = BackendKind::Null;
    config.recording = std::string(rest[0]);
    config.loop = flag(rest, "--loop");
    std::vector<ReplayTap> taps;
    for (std::size_t i = 0; i + 1 < rest.size(); ++i) {
        if (rest[i] != "--tap") continue;
        const std::string t(rest[i + 1]);
        const std::size_t colon = t.find(':'), comma = t.find(',');
        if (colon == std::string::npos || comma == std::string::npos || comma < colon) { std::printf("--tap takes frame:x,y\n"); return 2; }
        std::uint32_t frame = 0;
        double x = 0, y = 0;
        if (!whole_of(std::string_view(t).substr(0, colon), frame) || !number_of(std::string_view(t).substr(colon + 1, comma - colon - 1), x) ||
            !number_of(std::string_view(t).substr(comma + 1), y) || std::fabs(x) > 1e6 || std::fabs(y) > 1e6) {
            std::printf("--tap takes frame:x,y\n");
            return 2;
        }
        taps.push_back({frame, {static_cast<float>(x), static_cast<float>(y)}});
    }
    const std::uint32_t hz = count(rest, "--hz", 60);
    const std::uint64_t steps = count(rest, "--steps", config.loop ? 600 : 1000000);
    if (refused_number()) return 2;
    Session session;
    ReplayResult result;
    const Status s = replay(config, hz, steps, taps, option(rest, "--capture", ""), session, result);
    if (s != Status::Ok) { std::printf("replay: %s\n", std::string(status_name(s)).c_str()); return 1; }
    const Frame& f = session.frame();
    print(Value(Object{{"frames", whole(f.index)}, {"steps", whole(result.steps)}, {"hash", Value(hex(result.chain))},
                       {"state", Value(session.state() == SessionState::Finished ? "finished" : "running")},
                       {"last", Value(Object{{"timestamp_ns", Value(f.timestamp_ns)}, {"position", vec(f.camera.position)}, {"rotation", quat(f.camera.rotation)},
                                             {"tracking", Value(f.tracking == TrackingState::Tracking ? "tracking" : f.tracking == TrackingState::Paused ? "paused" : "stopped")}})},
                       {"taps", Value(std::move(result.taps))}}));
    return 0;
}

int cmd_synthesize(std::span<const std::string_view> rest) {
    const std::string out = option(rest, "--out", "");
    SynthesisOptions o;
    o.frames = count(rest, "--frames", o.frames);
    o.fps = count(rest, "--fps", o.fps);
    o.version = count(rest, "--version", o.version);
    o.imu_hz = count(rest, "--imu-hz", o.imu_hz);
    o.images = !flag(rest, "--no-images");
    const float offset_ms = real(rest, "--imu-offset-ms", 0);
    if (std::fabs(offset_ms) > 1e6f) refuse("--imu-offset-ms", "a value beyond 1000 s", "milliseconds");
    o.imu_offset_ns = jage::core::saturate_cast<std::int64_t>(std::round(static_cast<double>(offset_ms) * 1e6));
    if (refused_number()) return 2;
    if (out.empty() || o.frames == 0 || o.frames > kMaxFrames || o.fps == 0 || (o.version != 1 && o.version != 2) || o.imu_hz > 100000 ||
        !size_option(rest, "--image", o.image_width, o.image_height) || !size_option(rest, "--view", o.view_width, o.view_height) || o.image_width > kMaxImageSide ||
        o.image_height > kMaxImageSide) {
        std::printf("usage: jage ar synthesize --out file.jagear [--frames n] [--fps n] [--image WxH] [--view WxH] [--version 1|2] [--imu-hz n] [--imu-offset-ms x] [--no-images]\n");
        return 2;
    }
    const std::vector<std::uint8_t> bytes = encode_recording(synthesize_recording(o));
    if (!platform::write_file(out, bytes)) { std::printf("cannot write %s\n", out.c_str()); return 1; }
    print(Value(Object{{"out", Value(out)}, {"frames", whole(o.frames)}, {"version", whole(o.version)}, {"bytes", whole(bytes.size())},
                       {"hash", Value(hex(core::xxh64(bytes.data(), bytes.size(), 0)))}}));
    return 0;
}


// A printed marker's picture from an image file: grey levels, alpha over white.
bool load_bitmap(const std::string& path, MarkerBitmap& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    assets::Image img;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + path; return false; }
    if (!assets::decode_image(bytes, img, error)) return false;
    if (img.format != assets::PixelFormat::RGBA8) { error = path + ": an 8-bit image is needed"; return false; }
    out.width = img.width;
    out.height = img.height;
    out.pixels.resize(static_cast<std::size_t>(img.width) * img.height);
    for (std::size_t i = 0; i < out.pixels.size(); ++i) {
        const std::uint8_t* p = &img.pixels[i * 4];
        const std::uint32_t grey = (p[0] * 299u + p[1] * 587u + p[2] * 114u + 500u) / 1000u;
        out.pixels[i] = static_cast<std::uint8_t>((grey * p[3] + 255u * (255u - p[3]) + 127u) / 255u);
    }
    return true;
}

// --shake tones (the default vehicle tones), none, or a recording whose gyroscope track is the shake; --shake-scale scales it.
bool shake_option(std::span<const std::string_view> rest, Shake& out, std::string& error) {
    const std::string v = option(rest, "--shake", "tones");
    if (v == "tones") out = default_shake();
    else if (v == "none") out = {};
    else {
        RecordingReader reader;
        if (reader.open(v, error) != Status::Ok) return false;
        std::vector<ImuSample> gyro;
        RecordKind kind = RecordKind::End;
        while (reader.next(kind, error) == Status::Ok && kind != RecordKind::End)
            if (kind == RecordKind::Imu) gyro.insert(gyro.end(), reader.imu().begin(), reader.imu().end());
        if (!error.empty()) return false;
        out = shake_from_gyro(gyro);
        if (out.track.size() < 2) { error = v + " has no gyroscope track"; return false; }
    }
    out.scale = real(rest, "--shake-scale", 1);
    return std::isfinite(out.scale);
}

constexpr const char* kRideUsage =
    "usage: jage ar ride --out file.jagear [--frames n] [--fps n] [--image WxH] [--view WxH] [--focal f] [--speed m/s] [--height m] [--yaw deg] [--pitch deg] "
    "[--travel s:m,s:m,...] [--exposure-ms x] [--rolling-shutter-ms x] [--time-samples n] [--supersample n] [--noise n] [--markers list.json | --route-markers count[,spacing[,first]]] [--marker id=picture.png]... "
    "[--shake tones|none|<recording>] [--shake-scale x] [--markers-out list.json] [--truth-detections min-edge-px] [--no-images] "
    "[--drift x,y,z[,yaw-deg]] [--jump s:x,y,z[,yaw-deg][:unseen]]... [--lost from-s:to-s]... [--pose-noise m,deg] [--detection-noise px] [--truth-out truth.json]\n";

// Comma-separated numbers; false when there are fewer than least or more than most, or one is not finite.
bool numbers(std::string_view text, std::size_t least, std::size_t most, std::vector<double>& out) {
    out.clear();
    std::string t(text);
    std::size_t at = 0;
    while (at <= t.size()) {
        const std::size_t comma = std::min(t.find(',', at), t.size());
        double v = 0;
        if (!number_of(std::string_view(t).substr(at, comma - at), v) || std::fabs(v) > 3.4e38) return false;
        out.push_back(v);
        at = comma + 1;
    }
    return out.size() >= least && out.size() <= most;
}

// The ride's AR world: drift, jumps, losses and noise (manual 40, "Marker map and localisation").
bool world_options(std::span<const std::string_view> rest, RideWorld& w, std::string& error) {
    std::vector<double> v;
    if (const std::string d = option(rest, "--drift", ""); !d.empty()) {
        if (!numbers(d, 3, 4, v)) { error = "--drift takes x,y,z[,yaw-deg] per second"; return false; }
        w.drift = {static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])};
        w.drift_yaw = v.size() > 3 ? static_cast<float>(v[3]) : 0;
    }
    if (const std::string d = option(rest, "--pose-noise", ""); !d.empty()) {
        if (!numbers(d, 2, 2, v) || v[0] < 0 || v[1] < 0) { error = "--pose-noise takes m,deg"; return false; }
        w.pose_noise_m = static_cast<float>(v[0]), w.pose_noise_deg = static_cast<float>(v[1]);
    }
    w.detection_noise_px = real(rest, "--detection-noise", 0);
    if (!(w.detection_noise_px >= 0)) { error = "--detection-noise takes pixels"; return false; }
    for (std::size_t i = 0; i + 1 < rest.size(); ++i) {
        const std::string_view a = rest[i], val = rest[i + 1];
        if (a == "--jump") {
            const std::size_t c1 = val.find(':');
            if (c1 == std::string_view::npos) { error = "--jump takes s:x,y,z[,yaw-deg][:unseen]"; return false; }
            const std::size_t c2 = val.find(':', c1 + 1);
            const std::string_view tail = c2 == std::string_view::npos ? std::string_view() : val.substr(c2 + 1);
            std::vector<double> at;
            if (!numbers(val.substr(0, c1), 1, 1, at) || !numbers(val.substr(c1 + 1, c2 == std::string_view::npos ? std::string_view::npos : c2 - c1 - 1), 3, 4, v) ||
                (!tail.empty() && tail != "unseen")) {
                error = "--jump takes s:x,y,z[,yaw-deg][:unseen]";
                return false;
            }
            w.jumps.push_back({static_cast<float>(at[0]), {static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])}, v.size() > 3 ? static_cast<float>(v[3]) : 0,
                               tail.empty()});
        } else if (a == "--lost") {
            const std::size_t c = val.find(':');
            std::vector<double> from, to;
            if (c == std::string_view::npos || !numbers(val.substr(0, c), 1, 1, from) || !numbers(val.substr(c + 1), 1, 1, to) || !(to[0] > from[0])) {
                error = "--lost takes from-s:to-s";
                return false;
            }
            w.lost.push_back({static_cast<float>(from[0]), static_cast<float>(to[0])});
        }
    }
    return true;
}

int cmd_ride(std::span<const std::string_view> rest) {
    const std::string out = option(rest, "--out", "");
    RideOptions o;
    o.frames = count(rest, "--frames", o.frames);
    o.fps = count(rest, "--fps", o.fps);
    o.focal = real(rest, "--focal", o.focal);
    o.speed = real(rest, "--speed", o.speed);
    o.height = real(rest, "--height", o.height);
    o.yaw = real(rest, "--yaw", o.yaw);
    o.pitch = real(rest, "--pitch", o.pitch);
    o.exposure_ns = jage::core::saturate_cast<std::int64_t>(std::round(static_cast<double>(real(rest, "--exposure-ms", 8)) * 1e6));
    o.rolling_shutter_ns = jage::core::saturate_cast<std::int64_t>(std::round(static_cast<double>(real(rest, "--rolling-shutter-ms", 0)) * 1e6));
    o.time_samples = count(rest, "--time-samples", 0);
    o.supersample = count(rest, "--supersample", o.supersample);
    o.noise = static_cast<std::uint8_t>(std::min(64u, count(rest, "--noise", 0)));
    o.images = !flag(rest, "--no-images");
    o.truth_detections = real(rest, "--truth-detections", 0);
    if (out.empty() || o.frames == 0 || o.frames > kMaxFrames || o.fps == 0 || o.time_samples > 64 || o.supersample == 0 || o.supersample > 16 || !(o.focal > 0) || o.exposure_ns < 0 ||
        !size_option(rest, "--image", o.image_width, o.image_height) || !size_option(rest, "--view", o.view_width, o.view_height) || o.image_width > kMaxImageSide ||
        o.image_height > kMaxImageSide || !std::isfinite(o.speed) || !std::isfinite(o.yaw) || !std::isfinite(o.pitch) || !std::isfinite(o.height)) {
        std::printf("%s", kRideUsage);
        return 2;
    }
    std::string error;
    if (!shake_option(rest, o.shake, error)) { std::printf("--shake: %s\n", error.c_str()); return 2; }
    if (!world_options(rest, o.world, error)) { std::printf("%s\n", error.c_str()); return 2; }
    if (const std::string travel = option(rest, "--travel", ""); !travel.empty()) {
        // knots s:m in rising time
        std::string t = travel;
        for (char& ch : t) ch = ch == ':' ? ',' : ch;
        std::vector<double> v;
        bool fine = numbers(t, 2, 2 * 4096, v) && v.size() % 2 == 0;
        for (std::size_t i = 2; fine && i < v.size(); i += 2) fine = v[i] > v[i - 2];
        if (!fine) { std::printf("--travel takes s:m,s:m,... knots in rising time\n"); return 2; }
        for (const double x : v) o.travel.push_back(static_cast<float>(x));
    }
    if (const std::string list = option(rest, "--markers", ""); !list.empty()) {
        std::string text;
        if (!platform::read_text(list, text)) { std::printf("cannot read %s\n", list.c_str()); return 1; }
        if (parse_marker_list(text, o.markers, error) != Status::Ok) { std::printf("%s\n", error.c_str()); return 2; }
    } else if (const std::string route = option(rest, "--route-markers", ""); !route.empty()) {
        std::vector<double> v;
        if (!numbers(route, 1, 3, v) || !(v[0] >= 1 && v[0] <= 4096) || (v.size() > 1 && !(v[1] > 0)) || v[0] != std::floor(v[0])) {
            std::printf("--route-markers takes count[,spacing-m[,first-m]]\n");
            return 2;
        }
        o.markers = route_markers(static_cast<std::uint32_t>(v[0]), v.size() > 1 ? static_cast<float>(v[1]) : 20, v.size() > 2 ? static_cast<float>(v[2]) : 15);
    } else {
        o.markers = default_ride_markers();
    }
    o.bitmaps.resize(o.markers.size());
    for (std::size_t i = 0; i + 1 < rest.size(); ++i) {
        if (rest[i] != "--marker") continue;
        const std::string_view v = rest[i + 1];
        const std::size_t eq = v.find('=');
        if (eq == std::string_view::npos) { std::printf("--marker takes id=picture.png\n"); return 2; }
        std::uint32_t id = 0;
        if (!whole_of(v.substr(0, eq), id)) { std::printf("--marker takes id=picture.png\n"); return 2; }
        MarkerBitmap b;
        if (!load_bitmap(std::string(v.substr(eq + 1)), b, error)) { std::printf("--marker: %s\n", error.c_str()); return 1; }
        std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        if (!black_square(b, x0, y0, x1, y1)) { std::printf("--marker: %.*s has no black square\n", static_cast<int>(v.size()), v.data()); return 2; }
        bool used = false;
        for (std::size_t m = 0; m < o.markers.size(); ++m)
            if (o.markers[m].id == id) o.bitmaps[m] = b, used = true;
        if (!used) { std::printf("--marker: no marker with id %u\n", id); return 2; }
    }
    if (refused_number()) return 2;
    const Recording r = synthesize_ride(o);
    const std::vector<std::uint8_t> bytes = encode_recording(r);
    if (!platform::write_file(out, bytes)) { std::printf("cannot write %s\n", out.c_str()); return 1; }
    const std::string markers_out = option(rest, "--markers-out", "");
    if (!markers_out.empty() && !platform::write_text(markers_out, marker_list_json(o.markers))) { std::printf("cannot write %s\n", markers_out.c_str()); return 1; }
    const std::string truth_out = option(rest, "--truth-out", "");
    if (!truth_out.empty() && !platform::write_text(truth_out, ride_truth_json(o, r))) { std::printf("cannot write %s\n", truth_out.c_str()); return 1; }
    // per marker: the first frame whose black square fills the image with an edge of 16 pixels or more, and the largest edge
    Array seen;
    for (const MarkerPlacement& m : o.markers) {
        std::int64_t first = -1;
        double largest = 0;
        for (const RecordedFrame& rf : r.frames) {
            Vec2 c[4];
            const double t = static_cast<double>(rf.frame.timestamp_ns - r.frames.front().frame.timestamp_ns) / 1e9;
            if (!marker_corners(m, compose(inverse(ride_alignment(o.world, t)), rf.frame.sensor.physical), rf.frame.intrinsics, c)) continue;
            bool inside = true;
            double edge = 1e30;
            for (int i = 0; i < 4; ++i) {
                inside = inside && c[i].x >= 0 && c[i].y >= 0 && c[i].x <= static_cast<float>(o.image_width - 1) && c[i].y <= static_cast<float>(o.image_height - 1);
                edge = std::min(edge, core::detmath::hypot(static_cast<double>(c[(i + 1) % 4].x - c[i].x), static_cast<double>(c[(i + 1) % 4].y - c[i].y)));
            }
            if (!inside) continue;
            largest = std::max(largest, edge);
            if (first < 0 && edge >= 16) first = static_cast<std::int64_t>(rf.frame.index);
        }
        seen.push_back(Value(Object{{"id", whole(m.id)}, {"first_frame_16px", Value(first)}, {"largest_edge_px", Value(largest)}}));
    }
    print(Value(Object{{"out", Value(out)}, {"frames", whole(o.frames)}, {"bytes", whole(bytes.size())}, {"hash", Value(hex(core::xxh64(bytes.data(), bytes.size(), 0)))},
                       {"markers", Value(std::move(seen))}}));
    return 0;
}

int cmd_shake(std::span<const std::string_view> rest) {
    const std::string in = rest.empty() ? std::string() : std::string(rest[0]);
    const std::string out = option(rest, "--out", "");
    AddShakeOptions o;
    o.blur = !flag(rest, "--no-blur");
    o.time_samples = count(rest, "--time-samples", 0);
    std::string error;
    if (in.empty() || in.starts_with("--") || out.empty() || o.time_samples > 64) {
        std::printf("usage: jage ar shake <recording> --out file.jagear [--shake tones|<recording>] [--shake-scale x] [--no-blur] [--time-samples n]\n");
        return 2;
    }
    if (!shake_option(rest, o.shake, error)) { std::printf("--shake: %s\n", error.c_str()); return 2; }
    Recording r;
    if (refused_number()) return 2;
    if (read_recording(in, r, error) != Status::Ok) { std::printf("%s: %s\n", in.c_str(), error.c_str()); return 1; }
    if (add_shake(r, o, error) != Status::Ok) { std::printf("%s\n", error.c_str()); return 1; }
    const std::vector<std::uint8_t> bytes = encode_recording(r);
    if (!platform::write_file(out, bytes)) { std::printf("cannot write %s\n", out.c_str()); return 1; }
    print(Value(Object{{"out", Value(out)}, {"frames", whole(r.frames.size())}, {"bytes", whole(bytes.size())}, {"hash", Value(hex(core::xxh64(bytes.data(), bytes.size(), 0)))}}));
    return 0;
}

constexpr const char* kTrackUsage =
    "usage: jage ar track <recording> [--detector oracle|recorded|<library>] [--markers list.json] [--budget share] [--cost ns-per-px] [--legacy ms] [--realtime] "
    "[--capture out.jagear]\n";

// The marker tracker over a replay (manual 40, "Marker detection"): stepped on a clock of its own and deterministic, or in real time.
int cmd_track(std::span<const std::string_view> rest) {
    const std::string in = rest.empty() || rest[0].starts_with("--") ? std::string() : std::string(rest[0]);
    const std::string detector = option(rest, "--detector", "oracle"), list = option(rest, "--markers", ""), capture = option(rest, "--capture", "");
    const bool realtime = flag(rest, "--realtime");
    TrackerOptions o;
    o.budget = real(rest, "--budget", o.budget);
    o.legacy_period_ms = count(rest, "--legacy", 0);
    const float cost = real(rest, "--cost", 14);
    if (refused_number()) return 2;
    if (in.empty() || !(o.budget > 0) || o.budget > 1 || !(cost >= 0)) {
        std::printf("%s", kTrackUsage);
        return 2;
    }
    std::string error;
    auto oracle = std::make_unique<OracleOptions>();
    std::vector<MarkerPlacement> markers;
    if (!list.empty()) {
        std::string text;
        if (!platform::read_text(list, text)) { std::printf("cannot read %s\n", list.c_str()); return 1; }
        if (parse_marker_list(text, markers, error) != Status::Ok) { std::printf("%s\n", error.c_str()); return 2; }
    }
    std::atomic<std::int64_t> clock{1000000000};
    DetectorFunctions functions;
    if (detector == "oracle") {
        if (list.empty()) { std::printf("--detector oracle needs --markers\n"); return 2; }
        oracle->markers = markers;
        oracle->ns_per_pixel = static_cast<double>(cost);
        if (!realtime) oracle->clock = &clock;
        functions = oracle_detector(*oracle);
    } else if (detector != "recorded" && load_detector(detector, functions, error) != Status::Ok) {
        std::printf("%s\n", error.c_str());
        return 1;
    }
    if (!realtime) o.lockstep = true, o.clock = &clock;
    Session session;
    SessionConfig config;
    config.backend = BackendKind::Null;
    config.recording = in;
    Status s = session.open(config);
    if (s == Status::Ok && !capture.empty()) s = session.start_capture(capture);
    if (s == Status::Ok) s = session.resume();
    MarkerTracker tracker;
    if (s == Status::Ok) s = tracker.start(session, functions, o);
    if (s != Status::Ok) { std::printf("%s: %s\n", in.c_str(), std::string(status_name(s)).c_str()); return 1; }
    MarkerLatency latency(markers);
    constexpr std::int64_t kStep = 1000000000 / 60;
    const std::int64_t start = platform::monotonic_ns();
    std::uint64_t shown = 0;
    for (std::int64_t n = 1; session.state() == SessionState::Running; ++n) {
        if (realtime) platform::sleep_ns(std::max<std::int64_t>(0, start + n * kStep - platform::monotonic_ns()));
        else clock.store(std::max(clock.load(), 1000000000 + n * kStep));  // never back: the oracle's cost of the last step may reach past this one
        if (session.update(realtime ? platform::monotonic_ns() - start : n * kStep) != Status::Ok) break;
        // the frame's entry is stamped at its handover, before the detector's time for it
        if (session.frame().index != shown) latency.frame(session.frame(), realtime ? platform::monotonic_ns() : clock.load());
        shown = session.frame().index;
        tracker.update();
        latency.observations(tracker.observations());
    }
    const TrackerStats t = tracker.stats();
    tracker.stop();
    if (!capture.empty()) (void)session.stop_capture();
    Array per;
    std::vector<double> all;
    for (const MarkerLatency::Marker& m : latency.markers()) {
        all.insert(all.end(), m.latency_ms.begin(), m.latency_ms.end());
        Array frames;
        for (const std::uint64_t k : m.latency_frames) frames.push_back(whole(k));
        per.push_back(Value(Object{{"id", whole(m.id)}, {"entries", whole(m.entries)}, {"observed", whole(m.latency_ms.size())},
                                   {"median_ms", Value(MarkerLatency::quantile(m.latency_ms, 0.5))}, {"max_ms", Value(MarkerLatency::quantile(m.latency_ms, 1))}, {"frames", Value(std::move(frames))}}));
    }
    const double wall = static_cast<double>(std::max<std::int64_t>(1, t.wall_ns));
    print(Value(Object{{"recording", Value(in)}, {"detector", Value(detector)}, {"mode", Value(realtime ? "realtime" : "lockstep")}, {"frames", whole(t.frames)},
                       {"requests", whole(t.requests)}, {"superseded", whole(t.superseded)}, {"scans", whole(t.scans)}, {"regions", whole(t.regions)}, {"region_hits", whole(t.region_hits)},
                       {"observations", whole(t.observations)}, {"busy_share", Value(static_cast<double>(t.busy_ns) / wall)},
                       {"scan_median_ms", Value(static_cast<double>(t.scan_median_ns) / 1e6)}, {"region_median_ms", Value(static_cast<double>(t.region_median_ns) / 1e6)},
                       {"frame_thread_median_us", Value(static_cast<double>(t.frame_thread_median_ns) / 1e3)}, {"frame_thread_p99_us", Value(static_cast<double>(t.frame_thread_p99_ns) / 1e3)},
                       {"latency_median_ms", Value(MarkerLatency::quantile(all, 0.5))}, {"latency_max_ms", Value(MarkerLatency::quantile(all, 1))}, {"markers", Value(std::move(per))}}));
    return t.failed ? 1 : 0;
}

int cmd_session(std::span<const std::string_view> rest) {
    ReportOptions o;
    const std::string backend = option(rest, "--backend", "auto");
    if (backend == "auto") o.config.backend = BackendKind::Auto;
    else if (backend == "null") o.config.backend = BackendKind::Null;
    else if (backend == "arcore") o.config.backend = BackendKind::ArCore;
    else if (backend == "arkit") o.config.backend = BackendKind::ArKit;
    else { std::printf("--backend is auto, null, arcore or arkit\n"); return 2; }
    o.config.recording = option(rest, "--recording", "");
    o.config.loop = flag(rest, "--loop");
    const std::string focus = option(rest, "--focus", "auto");
    if (focus == "fixed") o.config.focus = FocusMode::Fixed;
    else if (focus != "auto") { std::printf("--focus is auto or fixed\n"); return 2; }
    const double max_exposure_ms = static_cast<double>(real(rest, "--max-exposure-ms", 0));
    if (max_exposure_ms < 0 || max_exposure_ms > 1000) { std::printf("--max-exposure-ms takes 0 to 1000 ms\n"); return 2; }
    o.config.max_exposure_ns = max_exposure_ms > 0 ? core::saturate_cast<std::int64_t>(std::round(max_exposure_ms * 1e6)) : 0;
    std::uint32_t iw = 0, ih = 0;
    if (!size_option(rest, "--camera-image", iw, ih)) { std::printf("--camera-image takes WxH\n"); return 2; }
    if (iw != 0 && ih != 0) o.config.camera = {iw, ih, 30, Facing::Back, CameraMatch::Image};
    o.frames = count(rest, "--frames", 300);
    o.hz = count(rest, "--hz", 0);
    o.timeout_ns = static_cast<std::int64_t>(count(rest, "--timeout", 120)) * 1000000000;
    if (refused_number()) return 2;
    if (o.frames == 0) { std::printf("--frames is 1 or more\n"); return 2; }
    ReportResult r;
    const Status s = run_report(o, r);
    print(Value(Object{{"status", Value(std::string(status_name(s)))}, {"frames", whole(r.frames)}, {"tracking", whole(r.tracking)}, {"updates", whole(r.updates)},
                       {"seconds", Value(static_cast<double>(r.elapsed_ns) / 1e9)}, {"path_m", num(r.path_m)}, {"span_m", num(r.span_m)},
                       {"headroom", std::isnan(r.headroom_min) ? Value() : Value(Array{num(r.headroom_min), num(r.headroom_max)})}}));
    return s == Status::Ok ? 0 : 1;
}

constexpr const char* kRouteUsage =
    "usage: jage ar route <recording> --map map.json [--truth truth.json] [--station x,y,z]... [--range m] [--oracle list.json] [--cost ns-per-px] "
    "[--ratio r] [--commit-yaw deg] [--prior-yaw deg] [--accept px] [--window frames] [--search-after n] [--keep-visible] [--no-anchors] [--no-filter] [--min-cutoff hz] "
    "[--beta b] [--yaw-cutoff hz] [--yaw-beta b] [--snap-px px] [--measurements] [--track x,y,z/x,y,z/... [--closed] [--reverse m] "
    "[--track-station start[,length[,late-m[,rearm-m]]]]...]\n";
constexpr const char* kMetricsUsage =
    "usage: jage ar metrics <recording> --map map.json [--truth truth.json] [--station x,y,z]... [--range m] [--oracle list.json] [--cost ns-per-px] "
    "[--ratio r] [--commit-yaw deg] [--prior-yaw deg] [--accept px] [--window frames] [--search-after n] [--keep-visible] [--no-anchors] [--min-cutoff hz] [--beta b] "
    "[--yaw-cutoff hz] [--yaw-beta b] [--snap-px px]\n";

double quantile(std::vector<double> v, double q) { return v.empty() ? 0 : MarkerLatency::quantile(std::move(v), q); }

// The options jage ar route and jage ar metrics share: 0, 2 for a bad value (the caller prints its usage), 1 for a file that does not read.
int route_replay_options(std::span<const std::string_view> rest, RouteReplayOptions& o, std::vector<Vec3>& stations, float& range, std::string& in, std::string& truth_path) {
    in = rest.empty() || rest[0].starts_with("--") ? std::string() : std::string(rest[0]);
    const std::string map_path = option(rest, "--map", ""), oracle = option(rest, "--oracle", "");
    truth_path = option(rest, "--truth", "");
    o.recording = in;
    RouteOptions& r = o.route;
    r.ambiguity_ratio = real(rest, "--ratio", r.ambiguity_ratio);
    r.commit_yaw_deg = real(rest, "--commit-yaw", r.commit_yaw_deg);
    r.prior_yaw_deg = real(rest, "--prior-yaw", r.prior_yaw_deg);
    r.accept_px = real(rest, "--accept", r.accept_px);
    r.window = count(rest, "--window", r.window);
    r.search_after = count(rest, "--search-after", r.search_after);
    r.hide_while_not_tracking = !flag(rest, "--keep-visible");
    r.anchors = !flag(rest, "--no-anchors");
    r.filter = !flag(rest, "--no-filter");
    r.min_cutoff_hz = real(rest, "--min-cutoff", r.min_cutoff_hz);
    r.beta = real(rest, "--beta", r.beta);
    r.yaw_min_cutoff_hz = real(rest, "--yaw-cutoff", r.yaw_min_cutoff_hz);
    r.yaw_beta = real(rest, "--yaw-beta", r.yaw_beta);
    r.snap_px = real(rest, "--snap-px", r.snap_px);
    o.oracle_ns_per_pixel = real(rest, "--cost", 0);
    range = real(rest, "--range", 10);
    if (refused_number()) return 2;
    if (in.empty() || map_path.empty() || !(r.ambiguity_ratio >= 1) || !(r.commit_yaw_deg >= 0.01f) || !(r.prior_yaw_deg >= 0) || !(r.accept_px >= 0.1f) || r.window == 0 || r.search_after == 0 ||
        !(range > 0) || !(o.oracle_ns_per_pixel >= 0) || !(r.min_cutoff_hz >= 0.01f) || !(r.beta >= 0) || !(r.yaw_min_cutoff_hz >= 0.01f) || !(r.yaw_beta >= 0) || !(r.snap_px >= 0.5f))
        return 2;
    for (std::size_t i = 0; i + 1 < rest.size(); ++i) {
        if (rest[i] != "--station") continue;
        std::vector<double> v;
        if (!numbers(rest[i + 1], 3, 3, v)) { std::printf("--station takes x,y,z in the route frame\n"); return 2; }
        stations.push_back({static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])});
    }
    std::string error;
    if (read_marker_map(map_path, o.map, error) != Status::Ok) { std::printf("%s\n", error.c_str()); return 1; }
    if (!oracle.empty()) {
        std::string text;
        if (!platform::read_text(oracle, text) || parse_marker_list(text, o.oracle, error) != Status::Ok) { std::printf("--oracle: %s\n", error.empty() ? oracle.c_str() : error.c_str()); return 1; }
    }
    return 0;
}

// The localiser over a replay (manual 40, "Marker map and localisation"): when content appears, what was measured and, with a ride's truth,
// how far the placed stations are from where they belong.
int cmd_route(std::span<const std::string_view> rest) {
    RouteReplayOptions o;
    std::vector<Vec3> extra;
    float range = 10;
    std::string in, truth_path, error;
    if (const int bad = route_replay_options(rest, o, extra, range, in, truth_path); bad != 0) {
        if (bad == 2) std::printf("%s", kRouteUsage);
        return bad;
    }
    std::vector<Vec3> stations;
    for (const MapMarker& m : o.map.markers) stations.push_back(m.pose.position);
    stations.insert(stations.end(), extra.begin(), extra.end());
    RouteReplay r;
    if (replay_route(o, r, error) != Status::Ok) { std::printf("%s: %s\n", in.c_str(), error.c_str()); return 1; }
    const std::int64_t start = r.frames.empty() ? 0 : r.frames.front().timestamp_ns;
    double first_seen = -1, first_shown = -1;
    std::uint64_t hidden = 0, shown_untracked = 0, tracking = 0;
    for (const RouteFrame& f : r.frames) {
        const double ms = static_cast<double>(f.timestamp_ns - start) / 1e6;
        if (first_seen < 0 && f.observed > 0) first_seen = ms;
        if (first_shown < 0 && f.visible) first_shown = ms;
        tracking += f.tracking ? 1u : 0u;
        hidden += f.visible ? 0u : 1u;
        shown_untracked += f.visible && !f.tracking ? 1u : 0u;
    }
    Object result{{"recording", Value(in)}, {"frames", whole(r.frames.size())}, {"tracking_frames", whole(tracking)}, {"first_observation_ms", Value(first_seen)},
                  {"content_ms", Value(first_shown)}, {"time_to_content_ms", Value(first_seen >= 0 && first_shown >= 0 ? first_shown - first_seen : -1)},
                  {"measurements", whole(r.stats.measurements)}, {"rejected", whole(r.stats.rejected)}, {"acquisitions", whole(r.stats.acquisitions)},
                  {"ambiguous_frames", whole(r.stats.ambiguous)}, {"searches", whole(r.stats.searches)}, {"unmatched", whole(r.stats.unmatched)}, {"anchors", whole(r.stats.anchors)}, {"hidden_frames", whole(hidden)},
                  {"visible_while_not_tracking", whole(shown_untracked)},
                  {"solve_mean_us", Value(r.stats.solves > 0 ? static_cast<double>(r.stats.solve_ns) / static_cast<double>(r.stats.solves) / 1e3 : 0)},
                  {"solve_max_us", Value(static_cast<double>(r.stats.solve_max_ns) / 1e3)},
                  {"filter_mean_us", Value(r.stats.filters > 0 ? static_cast<double>(r.stats.filter_ns) / static_cast<double>(r.stats.filters) / 1e3 : 0)},
                  {"filter_max_us", Value(static_cast<double>(r.stats.filter_max_ns) / 1e3)}, {"snaps", whole(r.stats.snaps)}, {"hash", Value(hex(r.hash))}};
    if (!truth_path.empty()) {
        std::string text;
        RideTruth truth;
        if (!platform::read_text(truth_path, text) || parse_ride_truth(text, truth, error) != Status::Ok) { std::printf("--truth: %s\n", error.empty() ? truth_path.c_str() : error.c_str()); return 1; }
        std::vector<double> all, measured;
        std::map<std::uint64_t, std::uint32_t> at;
        for (const RouteFrame& f : r.frames) at[f.index] = f.measured;
        for (const PlacementError& e : placement_errors(r, truth, stations, range)) {
            all.push_back(e.metres * 100);
            if (at[e.frame] > 0) measured.push_back(e.metres * 100);
        }
        result.emplace_back("station_error_cm", Value(Object{{"frames", whole(all.size())}, {"p50", Value(quantile(all, 0.5))}, {"p95", Value(quantile(all, 0.95))}, {"max", Value(quantile(all, 1))}}));
        result.emplace_back("station_error_at_measurements_cm",
                            Value(Object{{"frames", whole(measured.size())}, {"p50", Value(quantile(measured, 0.5))}, {"p95", Value(quantile(measured, 0.95))}, {"max", Value(quantile(measured, 1))}}));
    }
    if (const std::string text = option(rest, "--track", ""); !text.empty()) {
        // the track's progress and its stations over the replay's shown frames (manual 40, "Track and stations")
        std::vector<spline::Vec3d> points;
        std::vector<double> v;
        for (std::size_t at = 0; at <= text.size();) {
            const std::size_t slash = std::min(text.find('/', at), text.size());
            if (!numbers(std::string_view(text).substr(at, slash - at), 3, 3, v)) { std::printf("--track takes x,y,z/x,y,z/... in the route frame\n"); return 2; }
            points.push_back({v[0], v[1], v[2]});
            at = slash + 1;
        }
        std::vector<StationSpec> specs;
        for (std::size_t i = 0; i + 1 < rest.size(); ++i) {
            if (rest[i] != "--track-station") continue;
            if (!numbers(rest[i + 1], 1, 4, v) || v[0] < 0 || (v.size() > 1 && v[1] < 0) || (v.size() > 2 && v[2] < 0)) {
                std::printf("--track-station takes start[,length[,late-m[,rearm-m]]] in metres\n");
                return 2;
            }
            StationSpec sp;
            sp.key = specs.size() + 1, sp.start = static_cast<float>(v[0]);
            if (v.size() > 1) sp.length = static_cast<float>(v[1]);
            if (v.size() > 2) sp.late_m = static_cast<float>(v[2]);
            if (v.size() > 3) sp.rearm_m = static_cast<float>(v[3]);
            specs.push_back(sp);
        }
        const spline::Curve curve = spline::Curve::build(points, flag(rest, "--closed"));
        if (points.size() < 2 || curve.empty()) { std::printf("--track needs two or more distinct points\n"); return 2; }
        ProgressOptions po;
        po.reverse_m = real(rest, "--reverse", po.reverse_m);
        if (refused_number() || !(po.reverse_m >= 0)) { std::printf("--reverse takes metres\n"); return 2; }
        RouteProgress progress;
        progress.configure(curve, po);
        progress.set_stations(specs);
        Array events;
        std::uint64_t on_track = 0, back = 0;
        double last = 0;
        for (const RouteFrame& f : r.frames) {
            const bool shown = f.localised && f.visible && f.tracking;
            progress.update(shown, shown ? route_point(f.alignment, f.sensor.position) : Vec3{}, f.timestamp_ns);
            if (progress.on_track()) back += on_track > 0 && progress.progress() < last ? 1u : 0u, ++on_track, last = progress.progress();
            for (const StationEvent& e : progress.events()) {
                const char* kind = e.kind == StationEventKind::Entered ? "entered" : e.kind == StationEventKind::Left ? "left" : "skipped";
                events.push_back(Value(Object{{"station", whole(e.key - 1)}, {"kind", Value(std::string(kind))}, {"late", Value(e.late)}, {"lap", whole(e.lap)},
                                              {"progress_m", Value(e.progress)}, {"ms", Value(static_cast<double>(e.timestamp_ns - start) / 1e6)}}));
            }
        }
        result.emplace_back("track", Value(Object{{"length_m", Value(progress.length())}, {"progress_m", Value(progress.progress())}, {"on_track_frames", whole(on_track)},
                                                   {"progress_went_back", whole(back)},
                                                   {"update_mean_us", Value(progress.updates() > 0 ? static_cast<double>(progress.update_ns()) / static_cast<double>(progress.updates()) / 1e3 : 0)},
                                                   {"events", Value(std::move(events))}}));
    }
    if (flag(rest, "--measurements")) {
        Array list;
        for (const RouteMeasurement& m : r.measurements)
            list.push_back(Value(Object{{"ms", Value(static_cast<double>(m.timestamp_ns - start) / 1e6)}, {"accepted", Value(m.accepted)}, {"acquired", Value(m.acquired)},
                                        {"markers", whole(m.markers)}, {"rms_px", Value(m.rms_px)}, {"yaw_sigma_deg", Value(m.yaw_sigma * 180 / 3.14159265358979323846)},
                                        {"residual_px", Value(m.residual_px)}, {"held_back", Value(m.held_back)}, {"snapped", Value(m.snapped)},
                                        {"alignment", Value(Array{Value(m.alignment.yaw * 180 / 3.14159265358979323846), Value(m.alignment.x), Value(m.alignment.y), Value(m.alignment.z)})}}));
        result.emplace_back("measurement_list", Value(std::move(list)));
    }
    print(Value(std::move(result)));
    return 0;
}

Value quantiles_value(const Quantiles& q) {
    return Value(Object{{"n", whole(q.n)}, {"p50", Value(q.p50)}, {"p95", Value(q.p95)}, {"rms", Value(q.rms)}, {"max", Value(q.max)}});
}

Value metrics_value(const RouteReplay& r, const RouteMetrics& m, bool truth) {
    Array bands, replacement;
    for (const ResidualBand& b : m.bands) bands.push_back(Value(Object{{"hz", Value(Array{Value(b.low_hz), Value(b.high_hz)})}, {"rms_px", Value(b.rms)}, {"chunks", whole(b.chunks)}}));
    for (std::size_t i = 0; i < m.replacement_ms.size(); ++i)
        replacement.push_back(Value(Object{{"ms", Value(m.replacement_ms[i])}, {"detections", whole(m.replacement_detections[i])}}));
    Object o{{"frames", whole(m.frames)}, {"visible", whole(m.visible)}, {"visible_while_not_tracking", whole(m.visible_untracked)},
             {"first_observation_ms", Value(m.first_observation_ms)}, {"content_ms", Value(m.content_ms)}, {"time_to_content_ms", Value(m.time_to_content_ms)},
             {"jitter_px", quantiles_value(m.jitter_px)}, {"corner_residual_px", quantiles_value(m.corner_residual_px)}, {"bands", Value(std::move(bands))},
             {"drift_cm_per_m", quantiles_value(m.drift_cm_per_m)}, {"snaps", whole(m.snaps)}, {"held_back", whole(m.held_back)}, {"replacements", Value(std::move(replacement))},
             {"lag_ms", Value(r.stats.blends > 0 ? r.stats.lag_sum_ms / static_cast<double>(r.stats.blends) : 0)}, {"lag_max_ms", Value(r.stats.lag_max_ms)},
             {"yaw_lag_ms", Value(r.stats.blends > 0 ? r.stats.yaw_lag_sum_ms / static_cast<double>(r.stats.blends) : 0)},
             {"solve_mean_us", Value(r.stats.solves > 0 ? static_cast<double>(r.stats.solve_ns) / static_cast<double>(r.stats.solves) / 1e3 : 0)},
             {"filter_mean_us", Value(r.stats.filters > 0 ? static_cast<double>(r.stats.filter_ns) / static_cast<double>(r.stats.filters) / 1e3 : 0)},
             {"filter_max_us", Value(static_cast<double>(r.stats.filter_max_ns) / 1e3)}, {"hash", Value(hex(r.hash))}};
    if (truth) {
        o.emplace_back("oracle_entry_ms", Value(m.oracle_entry_ms));
        o.emplace_back("time_to_first_detection_ms", Value(m.time_to_first_detection_ms));
        o.emplace_back("content_residual_px", quantiles_value(m.content_residual_px));
        o.emplace_back("station_error_cm", quantiles_value(m.station_error_cm));
    }
    return Value(std::move(o));
}

// Steadiness over any recording (manual 40, "Steadiness"): the route replayed with the filter and without, and what its content did.
int cmd_metrics(std::span<const std::string_view> rest) {
    RouteReplayOptions o;
    RouteMetricsOptions mo;
    std::string in, truth_path, error;
    const int bad = flag(rest, "--no-filter") ? 2 : route_replay_options(rest, o, mo.stations, mo.range, in, truth_path);
    if (bad != 0) {
        if (bad == 2) std::printf("%s", kMetricsUsage);
        return bad;
    }
    RideTruth truth;
    if (!truth_path.empty()) {
        std::string text;
        if (!platform::read_text(truth_path, text) || parse_ride_truth(text, truth, error) != Status::Ok) { std::printf("--truth: %s\n", error.empty() ? truth_path.c_str() : error.c_str()); return 1; }
    }
    Object result{{"recording", Value(in)}};
    for (const bool filtered : {true, false}) {
        o.route.filter = filtered;
        RouteReplay r;
        if (replay_route(o, r, error) != Status::Ok) { std::printf("%s: %s\n", in.c_str(), error.c_str()); return 1; }
        result.emplace_back(filtered ? "filtered" : "unfiltered", metrics_value(r, route_metrics(r, o.map, truth_path.empty() ? nullptr : &truth, mo), !truth_path.empty()));
    }
    print(Value(std::move(result)));
    return 0;
}

constexpr const char* kMapUsage =
    "usage: jage ar map build <recording>... --out map.json [--size m] [--sizes list.json] [--frame map.json] [--drift m-per-m] [--yaw-rate deg-per-s] [--min-edge px] "
    "[--min-frames n] [--tolerance m] [--no-refine] [--truth list.json]\n"
    "       jage ar map check <recording>... --map map.json [--drift m-per-m] [--yaw-rate deg-per-s] [--min-edge px] [--min-frames n] [--tolerance m] [--tolerance-deg deg] [--no-route]"
    " (exit 3: not consistent)\n";

Value issue_value(const MapIssue& i) {
    Object o{{"kind", Value(std::string(issue_name(i.kind)))}, {"id", whole(i.id)}};
    if (i.kind == MapIssue::Kind::Inconsistent) o.emplace_back("other", whole(i.other));
    if (i.kind == MapIssue::Kind::Duplicate || i.kind == MapIssue::Kind::Moved || i.kind == MapIssue::Kind::Inconsistent) {
        o.emplace_back("metres", Value(i.metres));
        if (i.kind == MapIssue::Kind::Moved) o.emplace_back("degrees", Value(i.degrees));
        o.emplace_back("at", vec(i.at));
    }
    if (i.kind == MapIssue::Kind::Duplicate) o.emplace_back("second", vec(i.second));
    if (!i.pass.empty()) o.emplace_back("pass", Value(i.pass));
    return Value(std::move(o));
}

// Mapping (manual 40, "Mapping"): a marker map from mapping passes, or a map against a pass.
int cmd_map(std::span<const std::string_view> rest) {
    const std::string_view sub = rest.empty() ? std::string_view() : rest[0];
    const std::span<const std::string_view> args = rest.empty() ? rest : rest.subspan(1);
    std::vector<std::string> files;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--no-refine" || args[i] == "--no-route") continue;
        if (args[i].starts_with("--")) { ++i; continue; }
        files.emplace_back(args[i]);
    }
    MappingOptions o;
    o.size = real(args, "--size", o.size);
    o.drift = real(args, "--drift", o.drift);
    o.yaw_rate_deg = real(args, "--yaw-rate", o.yaw_rate_deg);
    o.min_edge_px = real(args, "--min-edge", o.min_edge_px);
    o.min_frames = count(args, "--min-frames", o.min_frames);
    o.refine = !flag(args, "--no-refine");
    o.outlier_m = real(args, "--tolerance", o.outlier_m);
    o.outlier_deg = real(args, "--tolerance-deg", o.outlier_deg);
    if (refused_number() || !(o.outlier_m > 0)) { std::printf("%s", kMapUsage); return 2; }
    const std::string out = option(args, "--out", ""), map_path = option(args, "--map", "");
    if ((sub != "build" && sub != "check") || files.empty() || !(o.size > 0) || !(o.drift >= 0) || !(o.yaw_rate_deg > 0) || !(o.min_edge_px >= 1) || o.min_frames < 2 ||
        (sub == "build" && out.empty()) || (sub == "check" && map_path.empty())) {
        std::printf("%s", kMapUsage);
        return 2;
    }
    std::string error;
    if (const std::string sizes = option(args, "--sizes", ""); !sizes.empty()) {
        std::string text;
        if (!platform::read_text(sizes, text) || parse_marker_list(text, o.sizes, error) != Status::Ok) { std::printf("--sizes: %s\n", error.empty() ? sizes.c_str() : error.c_str()); return 1; }
    }
    MarkerMap frame;
    if (const std::string f = option(args, "--frame", ""); !f.empty()) {
        if (read_marker_map(f, frame, error) != Status::Ok) { std::printf("--frame: %s\n", error.c_str()); return 1; }
        o.frame = &frame;
    }
    const std::int64_t t0 = platform::monotonic_ns();
    std::vector<MappingPass> passes(files.size());
    for (std::size_t i = 0; i < files.size(); ++i)
        if (read_mapping_pass(files[i], passes[i], error) != Status::Ok) { std::printf("%s: %s\n", files[i].c_str(), error.c_str()); return 1; }
    const double read_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    if (sub == "build") {
        MapBuildResult r;
        if (build_marker_map(passes, o, r, error) != Status::Ok) { std::printf("%s\n", error.c_str()); return 1; }
        if (!platform::write_text(out, marker_map_json(r.map))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
        Array issues;
        for (const MapIssue& i : r.issues) issues.push_back(issue_value(i));
        Object result{{"out", Value(out)}, {"markers", whole(r.map.markers.size())}, {"passes", whole(r.passes)}, {"segments", whole(r.segments)}, {"visits", whole(r.visits)},
                      {"sightings", whole(r.sightings)}, {"edges", whole(r.edges)}, {"edges_removed", whole(r.edges_removed)}, {"edge_rms_sigma", Value(r.edge_rms)},
                      {"corner_rms_px", Value(r.corner_rms_px)}, {"read_ms", Value(read_ms)}, {"visits_ms", Value(static_cast<double>(r.visits_ns) / 1e6)},
                      {"graph_ms", Value(static_cast<double>(r.graph_ns) / 1e6)}, {"refine_ms", Value(static_cast<double>(r.refine_ns) / 1e6)},
                      {"matrix_bytes", whole(r.matrix_bytes)}, {"issues", Value(std::move(issues))}};
        if (const std::string truth_path = option(args, "--truth", ""); !truth_path.empty()) {
            MarkerMap truth;
            if (read_marker_map(truth_path, truth, error) != Status::Ok) { std::printf("--truth: %s\n", error.c_str()); return 1; }
            const MapAccuracy a = compare_maps(r.map, truth);
            result.emplace_back("accuracy", Value(Object{{"markers", whole(a.markers)}, {"position_cm", quantiles_value(a.position_cm)}, {"yaw_deg", quantiles_value(a.yaw_deg)},
                                                         {"station_pair_cm", quantiles_value(a.pair_cm)}, {"station_pair_deg", quantiles_value(a.pair_deg)},
                                                         {"far_cm_per_m", quantiles_value(a.far_cm_per_m)}}));
        }
        print(Value(std::move(result)));
        return 0;
    }
    MarkerMap map;
    if (read_marker_map(map_path, map, error) != Status::Ok) { std::printf("%s\n", error.c_str()); return 1; }
    MapCheckResult r;
    if (check_marker_map(map, passes, o, r, error) != Status::Ok) { std::printf("%s\n", error.c_str()); return 1; }
    Array issues;
    bool consistent = true;
    for (const MapIssue& i : r.issues) {
        issues.push_back(issue_value(i));
        consistent = consistent && (i.kind == MapIssue::Kind::Unseen);
    }
    Object result{{"map", Value(map_path)}, {"visits", whole(r.visits)}, {"markers_seen", whole(r.markers_seen)}, {"consistent", Value(consistent)},
                  {"agreement_m", quantiles_value(r.agreement_m)}, {"issues", Value(std::move(issues))}};
    if (!flag(args, "--no-route")) {
        // the localiser over each pass with this map: what a ride would have rejected and how often it searched again
        Array routes;
        for (const std::string& f : files) {
            RouteReplayOptions ro;
            ro.recording = f;
            ro.map = map;
            RouteReplay rr;
            if (replay_route(ro, rr, error) != Status::Ok) { std::printf("%s: %s\n", f.c_str(), error.c_str()); return 1; }
            routes.push_back(Value(Object{{"recording", Value(f)}, {"measurements", whole(rr.stats.measurements)}, {"rejected", whole(rr.stats.rejected)},
                                          {"searches", whole(rr.stats.searches)}, {"snaps", whole(rr.stats.snaps)}}));
        }
        result.emplace_back("route", Value(std::move(routes)));
    }
    print(Value(std::move(result)));
    return consistent ? 0 : 3;
}

int cmd_ar(std::span<const std::string_view> args) {
    refused_value().clear();
    const std::string_view sub = args.empty() ? std::string_view("info") : args[0];
    const std::span<const std::string_view> rest = args.empty() ? args : args.subspan(1);
    if (sub == "info") {
        const BackendKind auto_kind = backend_available(BackendKind::ArCore) ? BackendKind::ArCore
                                    : backend_available(BackendKind::ArKit)  ? BackendKind::ArKit
                                                                             : BackendKind::Null;
        print(Value(Object{{"backends", Value(Object{{"null", Value(true)}, {"arcore", Value(backend_available(BackendKind::ArCore))}, {"arkit", Value(backend_available(BackendKind::ArKit))}})},
                           {"auto", Value(std::string(backend_name(auto_kind)))},
                           {"recording_version", whole(kRecordingVersion)}}));
        return 0;
    }
    if (sub == "inspect") return cmd_inspect(rest);
    if (sub == "replay") return cmd_replay(rest);
    if (sub == "synthesize") return cmd_synthesize(rest);
    if (sub == "ride") return cmd_ride(rest);
    if (sub == "shake") return cmd_shake(rest);
    if (sub == "track") return cmd_track(rest);
    if (sub == "route") return cmd_route(rest);
    if (sub == "metrics") return cmd_metrics(rest);
    if (sub == "map") return cmd_map(rest);
    if (sub == "session") return cmd_session(rest);
    std::printf("unknown ar command %.*s\n", static_cast<int>(sub.size()), sub.data());
    return 2;
}

std::shared_ptr<const Recording> synthetic() {
    auto r = std::make_shared<Recording>();
    std::string error;
    if (decode_recording(encode_recording(synthesize_recording({})), *r, error) != Status::Ok) core::emit(core::Severity::Error, "ar", "the synthetic recording does not decode: " + error);
    return r;
}

// ar/replay: two replays of the synthetic orbit give the same state hash after every step, and every new frame is the recorded one
bool probe_replay() {
    const std::shared_ptr<const Recording> r = synthetic();
    SessionConfig config;
    config.backend = BackendKind::Null;
    config.data = r;
    std::vector<ReplayTap> none;
    Session a, b;
    ReplayResult ra, rb;
    if (replay(config, 60, 100000, none, {}, a, ra) != Status::Ok || replay(config, 60, 100000, none, {}, b, rb) != Status::Ok) {
        core::emit(core::Severity::Error, "ar", "the synthetic recording does not replay");
        return false;
    }
    if (ra.hashes != rb.hashes || ra.hashes.empty()) { core::emit(core::Severity::Error, "ar", "two replays of one recording differ"); return false; }
    if (a.frame().index != r->frames.size() || !(a.frame().camera == r->frames.back().frame.camera)) {
        core::emit(core::Severity::Error, "ar", "the replay did not show every recorded frame");
        return false;
    }
    return true;
}

// ar/hit: a tap where the recording tapped returns the recorded pose, and an entity anchored there keeps it while the camera moves
bool probe_hit() {
    const std::shared_ptr<const Recording> r = synthetic();
    SessionConfig config;
    config.backend = BackendKind::Null;
    config.data = r;
    Session s;
    if (s.open(config) != Status::Ok || s.resume() != Status::Ok) return false;
    const std::int64_t step = 1000000000 / 60;
    std::int64_t clock = 0;
    while (s.frame().index < 11 && s.state() == SessionState::Running) (void)s.update(clock += step);
    const Tap& tap = r->frames[10].taps.front();
    std::vector<Hit> hits;
    if (s.hit_test(tap.screen, hits) != Status::Ok || hits.empty() || tap.hits.empty() || !(hits.front().pose == tap.hits.front().pose)) {
        core::emit(core::Severity::Error, "ar", "a recorded tap does not return the recorded pose");
        return false;
    }
    std::uint64_t id = 0;
    if (s.create_anchor(hits.front().pose, 0, id) != Status::Ok) return false;
    const Pose camera = s.frame().camera;
    while (s.state() == SessionState::Running) {
        (void)s.update(clock += step);
        AnchorInfo info;
        if (s.anchor(id, info) != Status::Ok || !(info.pose == hits.front().pose)) { core::emit(core::Severity::Error, "ar", "a free anchor moved with the camera"); return false; }
    }
    if (s.frame().camera == camera) { core::emit(core::Severity::Error, "ar", "the recorded camera did not move"); return false; }
    return true;
}

// ar/route: a ride with drift and a known jump localises from its marker map and places the stations within 3 cm while it shows them
bool probe_route() {
    RideOptions o;
    o.frames = 150;
    o.images = false;
    o.truth_detections = 16;
    o.markers = default_ride_markers();
    o.world.drift = {0.01f, 0, 0.005f};
    o.world.jumps = {{1.5f, {0.1f, 0, 0}, 0.5f, true}};
    const auto ride = std::make_shared<const Recording>(synthesize_ride(o));
    RouteReplayOptions ro;
    ro.data = ride;
    std::string error;
    if (parse_marker_map(marker_list_json(o.markers), ro.map, error) != Status::Ok) return false;
    RideTruth truth;
    RouteReplay r;
    if (parse_ride_truth(ride_truth_json(o, *ride), truth, error) != Status::Ok || replay_route(ro, r, error) != Status::Ok) {
        core::emit(core::Severity::Error, "ar", "the route replay does not run: " + error);
        return false;
    }
    std::vector<Vec3> stations;
    for (const MarkerPlacement& m : o.markers) stations.push_back(m.pose.position);
    const std::vector<PlacementError> e = placement_errors(r, truth, stations, 10);
    double worst = 0;
    for (const PlacementError& p : e) worst = std::max(worst, p.metres);
    if (e.size() < 30 || worst > 0.03) {
        core::emit(core::Severity::Error, "ar", "the route placed " + std::to_string(e.size()) + " frames, the worst station " + std::to_string(worst * 100) + " cm off");
        return false;
    }
    return true;
}

}  // namespace
}  // namespace jage::ar

JAGE_COMMAND("ar", "ar", "phone AR: inspect, replay and synthesize recordings of the null backend, paint synthetic rides, add shake, track markers, localise a marker map over a replay and measure its steadiness, build a marker map from mapping passes and check one against a pass; report a session frame by frame",
             "info | inspect <recording> | replay <recording> [--hz n] [--steps n] [--loop] [--tap frame:x,y]... [--capture out.jagear] | "
             "synthesize --out file.jagear [--frames n] [--fps n] [--image WxH] [--view WxH] [--version 1|2] [--imu-hz n] [--imu-offset-ms x] [--no-images] | "
             "ride --out file.jagear [--frames n] [--fps n] [--image WxH] [--view WxH] [--focal f] [--speed m/s] [--travel s:m,s:m,...] [--height m] [--yaw deg] [--pitch deg] [--exposure-ms x] "
             "[--rolling-shutter-ms x] [--time-samples n] [--supersample n] [--noise n] [--markers list.json | --route-markers count[,spacing[,first]]] [--marker id=picture.png]... [--shake tones|none|<recording>] "
             "[--shake-scale x] [--markers-out list.json] [--truth-detections min-edge-px] [--no-images] [--drift x,y,z[,yaw-deg]] [--jump s:x,y,z[,yaw-deg][:unseen]]... "
             "[--lost from-s:to-s]... [--pose-noise m,deg] [--detection-noise px] [--truth-out truth.json] | shake <recording> --out file.jagear [--shake tones|<recording>] [--shake-scale x] [--no-blur] [--time-samples n] | "
             "track <recording> [--detector oracle|recorded|<library>] [--markers list.json] [--budget share] [--cost ns-per-px] [--legacy ms] [--realtime] [--capture out.jagear] | "
             "route <recording> --map map.json [--truth truth.json] [--station x,y,z]... [--range m] [--oracle list.json] [--cost ns-per-px] [--ratio r] [--commit-yaw deg] [--prior-yaw deg] [--accept px] [--window frames] [--search-after n] "
             "[--keep-visible] [--no-anchors] [--no-filter] [--min-cutoff hz] [--beta b] [--yaw-cutoff hz] [--yaw-beta b] [--snap-px px] [--measurements] "
             "[--track x,y,z/x,y,z/... [--closed] [--reverse m] [--track-station start[,length[,late-m[,rearm-m]]]]...] | "
             "metrics <recording> --map map.json [the options of route but --no-filter and --measurements] | "
             "map build <recording>... --out map.json [--size m] [--sizes list.json] [--frame map.json] [--drift m-per-m] [--yaw-rate deg-per-s] [--min-edge px] [--min-frames n] [--no-refine] [--truth list.json] | "
             "map check <recording>... --map map.json [--drift m-per-m] [--yaw-rate deg-per-s] [--min-edge px] [--min-frames n] [--tolerance m] [--tolerance-deg deg] [--no-route] | "
             "session [--backend auto|null|arcore|arkit] [--recording file] [--loop] [--frames n] [--hz n] [--timeout s] [--focus auto|fixed] [--camera-image WxH] [--max-exposure-ms ms]",
             &jage::ar::cmd_ar, None,
             {.values = "hz steps tap frames fps image view version imu-hz imu-offset-ms focal speed travel height yaw pitch exposure-ms rolling-shutter-ms time-samples "
                          "supersample noise route-markers shake-scale truth-detections drift jump lost pose-noise detection-noise budget cost legacy station range ratio "
                          "commit-yaw prior-yaw accept window search-after min-cutoff beta yaw-cutoff yaw-beta snap-px track reverse track-station size yaw-rate min-edge "
                          "min-frames tolerance tolerance-deg backend timeout focus camera-image max-exposure-ms",
              .paths = "capture out markers marker shake markers-out truth-out detector map truth oracle sizes frame recording",
              .flags = "loop no-images no-blur realtime keep-visible no-anchors measurements closed no-refine no-route no-filter",
              .start = [](auto a) -> std::size_t { return a[0] == "map" ? 2 : 1; }});
JAGE_TEST_SCENE_PROBE("replay", "ar", &jage::ar::probe_replay);
JAGE_TEST_SCENE_PROBE("hit", "ar", &jage::ar::probe_hit);
JAGE_TEST_SCENE_PROBE("route", "ar", &jage::ar::probe_route);
