// Marker detection: the detector thread, the two-slot handover, regions, the budget's scan schedule and the oracle stand-in (manual 40).
#include "jage/ar/markers.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::ar {
namespace {

constexpr std::size_t kFine = 4096;      // microsecond buckets below 4.096 ms
constexpr std::size_t kBuckets = 8192;   // then 100 us buckets to 413 ms, the last bucket the rest
constexpr std::uint32_t kMaxFound = 64;  // markers one region may report

struct Histogram {
    std::array<std::uint32_t, kBuckets> counts{};
    std::uint64_t n = 0, sum = 0, max = 0;
    void add(std::int64_t ns) {
        const std::uint64_t v = static_cast<std::uint64_t>(std::max<std::int64_t>(ns, 0)), us = v / 1000;
        ++counts[us < kFine ? static_cast<std::size_t>(us) : static_cast<std::size_t>(std::min<std::uint64_t>(kFine + (us - kFine) / 100, kBuckets - 1))];
        ++n, sum += v, max = std::max(max, v);
    }
    std::uint32_t quantile(double q) const {
        if (n == 0) return 0;
        const std::uint64_t rank = static_cast<std::uint64_t>(q * static_cast<double>(n - 1));
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < kBuckets; ++i)
            if ((seen += counts[i]) > rank) return static_cast<std::uint32_t>(i < kFine ? i * 1000 + 500 : (kFine + (i - kFine) * 100) * 1000 + 50000);
        return static_cast<std::uint32_t>(max);
    }
};

double D(float v) { return static_cast<double>(v); }

// A quaternion turned onto a vector, in double.
void turn(Quat q, const double (&v)[3], double (&out)[3]) {
    const double x = D(q.x), y = D(q.y), z = D(q.z), w = D(q.w);
    const double tx = 2 * (y * v[2] - z * v[1]), ty = 2 * (z * v[0] - x * v[2]), tz = 2 * (x * v[1] - y * v[0]);
    out[0] = v[0] + w * tx + (y * tz - z * ty);
    out[1] = v[1] + w * ty + (z * tx - x * tz);
    out[2] = v[2] + w * tz + (x * ty - y * tx);
}

std::int64_t now(const std::atomic<std::int64_t>* clock) { return clock != nullptr ? clock->load(std::memory_order_acquire) : platform::monotonic_ns(); }

void* oracle_open(std::uint32_t abi, void* user) { return abi == JAGE_AR_DETECTOR_ABI ? user : nullptr; }
void oracle_close(void*) {}

std::uint32_t oracle_detect(void* state, const JageArDetectorImage* img, JageArDetectorMarker* out, std::uint32_t capacity) {
    OracleOptions& o = *static_cast<OracleOptions*>(state);
    // a pass over the region's pixels, as a detector's threshold step reads them
    std::uint32_t sum = 0;
    for (std::uint32_t y = 0; y < img->height; ++y) {
        const std::uint8_t* row = img->pixels + static_cast<std::size_t>(y) * img->stride;
        for (std::uint32_t x = 0; x < img->width; ++x) sum += row[x];
    }
    const std::int64_t cost = static_cast<std::int64_t>(o.ns_per_pixel * static_cast<double>(img->width) * static_cast<double>(img->height)) + (sum & 1);
    if (o.clock != nullptr) {
        o.clock->fetch_add(cost, std::memory_order_acq_rel);
    } else if (cost > 1) {
        const std::int64_t until = platform::monotonic_ns() + cost;
        while (platform::monotonic_ns() < until) {}
    }
    Frame f;
    f.sensor.present = kSensorPose;
    f.sensor.physical = {{img->pose[0], img->pose[1], img->pose[2]}, {img->pose[3], img->pose[4], img->pose[5], img->pose[6]}};
    if (img->pose[6] == 0 && img->pose[3] == 0 && img->pose[4] == 0 && img->pose[5] == 0) return 0;
    f.intrinsics = {img->fx, img->fy, img->cx, img->cy, img->image_width, img->image_height};
    std::uint32_t n = 0;
    for (const MarkerPlacement& m : o.markers) {
        Vec2 c[4];
        float edge = 0;
        if (n == capacity || !marker_in_frame(m, f, c, edge) || edge < o.min_edge) continue;
        bool inside = true;
        for (const Vec2 p : c)
            inside = inside && p.x >= static_cast<float>(img->x) + 1 && p.y >= static_cast<float>(img->y) + 1 && p.x <= static_cast<float>(img->x) + static_cast<float>(img->width) - 2 &&
                     p.y <= static_cast<float>(img->y) + static_cast<float>(img->height) - 2;
        if (!inside) continue;
        JageArDetectorMarker& r = out[n++];
        r.id = m.id;
        r.hamming = 0;
        r.margin = edge;
        for (int i = 0; i < 4; ++i) r.corners[2 * i] = c[i].x - static_cast<float>(img->x), r.corners[2 * i + 1] = c[i].y - static_cast<float>(img->y);
    }
    return n;
}

// A detector's marker the engine can use: finite, its corners within the image's size around the image.
bool plausible(const JageArDetectorMarker& m, const JageArDetectorImage& r) {
    if (!std::isfinite(m.margin)) return false;
    const double w = static_cast<double>(r.image_width), h = static_cast<double>(r.image_height);
    for (int c = 0; c < 4; ++c) {
        const double x = D(m.corners[2 * c]) + r.x, y = D(m.corners[2 * c + 1]) + r.y;
        if (!std::isfinite(x) || !std::isfinite(y) || x < -w || x > 2 * w || y < -h || y > 2 * h) return false;
    }
    return true;
}

}  // namespace

bool marker_in_frame(const MarkerPlacement& m, const Frame& f, Vec2 (&c)[4], float& shortest) noexcept {
    if ((f.sensor.present & kSensorPose) == 0 || f.intrinsics.fx <= 0) return false;
    // the camera in front of the print: its position in the marker's frame has z > 0
    const Quat q = m.pose.rotation;
    const double d[3] = {D(f.sensor.physical.position.x) - D(m.pose.position.x), D(f.sensor.physical.position.y) - D(m.pose.position.y),
                         D(f.sensor.physical.position.z) - D(m.pose.position.z)};
    double local[3];
    turn({-q.x, -q.y, -q.z, q.w}, d, local);
    if (local[2] <= 0 || !marker_corners(m, f.sensor.physical, f.intrinsics, c)) return false;
    double e = 1e30;
    for (int i = 0; i < 4; ++i) e = std::min(e, core::detmath::hypot(D(c[(i + 1) % 4].x) - D(c[i].x), D(c[(i + 1) % 4].y) - D(c[i].y)));
    shortest = static_cast<float>(e);
    return true;
}

DetectorFunctions oracle_detector(OracleOptions& options) { return {&oracle_open, &oracle_detect, &oracle_close, &options, "oracle"}; }

Status load_detector(std::string_view library, DetectorFunctions& out, std::string& error) {
    const std::uint64_t lib = scripting::open_native_library(library, error);
    if (lib == 0) return Status::NotFound;
    out = {};
    out.open = reinterpret_cast<JageArDetectorOpen>(scripting::native_library_symbol(lib, JAGE_AR_DETECTOR_OPEN));
    out.detect = reinterpret_cast<JageArDetectorDetect>(scripting::native_library_symbol(lib, JAGE_AR_DETECTOR_DETECT));
    out.close = reinterpret_cast<JageArDetectorClose>(scripting::native_library_symbol(lib, JAGE_AR_DETECTOR_CLOSE));
    out.name = std::string(library);
    if (out.open == nullptr || out.detect == nullptr || out.close == nullptr) {
        error = std::string(library) + " lacks " JAGE_AR_DETECTOR_OPEN ", " JAGE_AR_DETECTOR_DETECT " or " JAGE_AR_DETECTOR_CLOSE;
        out = {};
        return Status::NotFound;
    }
    return Status::Ok;
}

struct MarkerTracker::Impl {
    enum class SlotState : std::uint8_t { Free, Filling, Ready, Busy };
    struct Region {
        JageArDetectorImage image{};
        std::size_t offset = 0;
        bool predicted = false;  // cut around a marker the map predicted
    };
    struct Slot {
        SlotState state = SlotState::Free;
        float to_frame_x = 1, to_frame_y = 1;  // image pixels into the pixels of the frame's intrinsics
        std::uint64_t seq = 0, frame = 0;
        std::int64_t handed_ns = 0;
        std::vector<std::uint8_t> pixels;
        std::vector<Region> regions;
    };
    struct Tracked {
        std::uint32_t id = 0;
        Vec2 corners[4]{};
        std::uint64_t frame = 0;
        Quat sensor{};
        bool has_sensor = false;
        std::uint32_t misses = 0;
    };

    Session* session = nullptr;
    DetectorFunctions detector;
    TrackerOptions options;
    bool started = false, recorded = false;
    platform::ThreadHandle thread{};

    // shared with the detector thread, under mutex
    std::mutex mutex;
    std::condition_variable wake, done_cv;
    Slot slots[2];
    bool stopping = false, waiting = false, failed = false;
    std::uint64_t seq = 0, completed = 0;
    std::vector<Observation> done;
    std::vector<RegionResult> done_regions;
    std::atomic<std::uint32_t> pending{0};
    std::atomic<std::int64_t> busy_ns{0}, cpu_ns{0}, scan_cost_ns{0};
    std::atomic<bool> warned{false};
    std::uint64_t scans = 0, regions = 0, region_hits = 0, predicted_hits = 0, below_margin = 0;  // under mutex
    Histogram scan_hist, region_hist;                       // under mutex

    // the frame thread's
    std::vector<Observation> delivered;
    std::vector<RegionResult> delivered_regions;
    std::vector<Tracked> tracked;
    std::vector<PredictedMarker> predictions;
    std::uint64_t predicted_regions = 0;
    std::vector<Detection> recorded_buffer;
    Histogram frame_hist;
    std::uint64_t frames = 0, requests = 0, superseded = 0, observations = 0;
    std::int64_t start_ns = 0, last_ns = 0, last_scan_ns = INT64_MIN / 2, spent_seen = 0;
    double bucket = 0;  // ns of detector time scans may still spend; a scan may overdraw it, the next waits until it is repaid

    std::int64_t clock() const { return now(options.clock); }

    static void run(void* self) { static_cast<Impl*>(self)->loop(); }

    void loop() {
        platform::set_current_thread_name("jage-ar-markers");
        void* state = detector.open(JAGE_AR_DETECTOR_ABI, detector.user);
        if (state == nullptr) {
            core::emit(core::Severity::Error, "ar", "the marker detector " + detector.name + " refused to open");
            const std::lock_guard lock(mutex);
            failed = true;
            done_cv.notify_all();
            return;
        }
        std::vector<JageArDetectorMarker> found(kMaxFound);
        std::vector<Observation> out;
        std::vector<RegionResult> out_regions;
        std::vector<Detection> record;
        for (;;) {
            Slot* slot = nullptr;
            {
                std::unique_lock lock(mutex);
                for (;;) {
                    if (stopping) break;
                    for (Slot& s : slots)
                        if (s.state == SlotState::Ready && (slot == nullptr || s.seq > slot->seq)) slot = &s;
                    if (slot != nullptr) break;
                    waiting = true;
                    wake.wait(lock);
                    waiting = false;
                }
                if (slot == nullptr) break;
                slot->state = SlotState::Busy;
            }
            const std::int64_t cpu0 = platform::thread_cpu_ns();
            out.clear(), out_regions.clear(), record.clear();
            std::int64_t scan_ns = -1;
            std::vector<std::int64_t> region_ns;
            std::uint32_t hits = 0, predicted_found = 0, dropped = 0;
            for (Region& r : slot->regions) {
                r.image.pixels = slot->pixels.data() + r.offset;
                const std::int64_t t0 = clock();
                const std::uint32_t n = std::min(detector.detect(state, &r.image, found.data(), kMaxFound), kMaxFound);
                const std::int64_t t1 = clock();
                if (r.image.scan != 0) scan_cost_ns.store(t1 - t0, std::memory_order_relaxed);
                busy_ns.fetch_add(t1 - t0, std::memory_order_release);
                if (r.image.scan != 0) scan_ns = t1 - t0;
                else region_ns.push_back(t1 - t0);
                bool hit = false;
                for (std::uint32_t i = 0; i < n; ++i) {
                    if (!plausible(found[i], r.image)) {
                        if (!warned.exchange(true)) core::emit(core::Severity::Warning, "ar", "the marker detector " + detector.name + " returned a marker with values outside the image; such markers are dropped");
                        continue;
                    }
                    // a lower margin is enough in a region cut for this very marker: its place was expected
                    const bool expected = r.image.scan == 0 && found[i].id == r.image.expected_id;
                    if (found[i].margin < (expected ? options.region_min_margin : options.min_margin)) {
                        ++dropped;
                        continue;
                    }
                    Observation o;
                    o.detection.frame_timestamp_ns = r.image.timestamp_ns;
                    o.detection.id = found[i].id;
                    o.detection.hamming = static_cast<std::uint8_t>(std::min<std::uint32_t>(found[i].hamming, 255));
                    o.detection.margin = found[i].margin;
                    for (int c = 0; c < 4; ++c)
                        o.detection.corners[c] = {(found[i].corners[2 * c] + static_cast<float>(r.image.x)) * slot->to_frame_x, (found[i].corners[2 * c + 1] + static_cast<float>(r.image.y)) * slot->to_frame_y};
                    o.frame = slot->frame;
                    o.region = r.image.scan == 0;
                    o.handed_ns = slot->handed_ns;
                    o.found_ns = t1;
                    hit = hit || (o.region && o.detection.id == r.image.expected_id);
                    // a region's marker that the scan or another region of the same frame found is delivered once
                    if (o.region && std::any_of(out.begin(), out.end(), [&](const Observation& p) { return p.detection.id == o.detection.id; })) continue;
                    out.push_back(o);
                    record.push_back(o.detection);
                }
                if (r.image.scan == 0) {
                    out_regions.push_back({slot->frame, r.image.expected_id, hit});
                    hits += hit ? 1 : 0;
                    predicted_found += hit && r.predicted ? 1 : 0;
                }
            }
            if (options.record && !record.empty()) (void)session->capture_detections(record);
            cpu_ns.fetch_add(platform::thread_cpu_ns() - cpu0, std::memory_order_relaxed);
            {
                const std::lock_guard lock(mutex);
                if (scan_ns >= 0) ++scans, scan_hist.add(scan_ns);
                for (const std::int64_t ns : region_ns) ++regions, region_hist.add(ns);
                region_hits += hits;
                predicted_hits += predicted_found;
                below_margin += dropped;
                done.insert(done.end(), out.begin(), out.end());
                done_regions.insert(done_regions.end(), out_regions.begin(), out_regions.end());
                pending.store(1, std::memory_order_release);
                completed = slot->seq;
                slot->state = SlotState::Free;
                if (options.lockstep) done_cv.notify_all();
            }
        }
        detector.close(state);
    }

    // Delivers what the detector finished: the observations and the regions' results; tracked markers follow them.
    void collect(std::int64_t t) {
        if (pending.load(std::memory_order_acquire) == 0) return;
        std::size_t first = delivered.size(), first_region = delivered_regions.size();
        {
            const std::lock_guard lock(mutex);
            delivered.insert(delivered.end(), done.begin(), done.end());
            delivered_regions.insert(delivered_regions.end(), done_regions.begin(), done_regions.end());
            done.clear(), done_regions.clear();
            pending.store(0, std::memory_order_relaxed);
        }
        for (std::size_t i = first_region; i < delivered_regions.size(); ++i)
            for (Tracked& k : tracked)
                if (k.id == delivered_regions[i].id && !delivered_regions[i].hit) ++k.misses;
        tracked.erase(std::remove_if(tracked.begin(), tracked.end(), [&](const Tracked& k) { return k.misses >= options.lost_after; }), tracked.end());
        for (std::size_t i = first; i < delivered.size(); ++i) {
            Observation& o = delivered[i];
            o.delivered_ns = t;
            ++observations;
            if (options.legacy_period_ms > 0) continue;
            auto it = std::find_if(tracked.begin(), tracked.end(), [&](const Tracked& k) { return k.id == o.detection.id; });
            if (it == tracked.end()) {
                tracked.push_back({});
                it = tracked.end() - 1;
                it->id = o.detection.id;
            } else if (it->frame > o.frame) {
                continue;
            }
            std::copy(std::begin(o.detection.corners), std::end(o.detection.corners), it->corners);
            it->frame = o.frame;
            it->misses = 0;
            it->has_sensor = false;
            for (const auto& [frame, rotation] : recent)
                if (frame == o.frame) it->sensor = rotation, it->has_sensor = true;
        }
    }

    // The sensor rotations of the frames handed over lately, so an observation's frame has its own.
    std::vector<std::pair<std::uint64_t, Quat>> recent;

    // Regions around the tracked markers, their corners turned by the camera's rotation since they were seen (K R K^-1), then around the
    // markers the map predicts that are not tracked, their corners projected with this frame's sensor pose.
    void cut_regions(const Frame& f, const ImageView& view, std::vector<Region>& out) {
        const Intrinsics k = view.intrinsics;
        // tracked corners are in the pixels of the frame's intrinsics; the regions in the image's
        const double sx = f.intrinsics.width > 0 ? static_cast<double>(view.width) / static_cast<double>(f.intrinsics.width) : 1;
        const double sy = f.intrinsics.height > 0 ? static_cast<double>(view.height) / static_cast<double>(f.intrinsics.height) : 1;
        for (const Tracked& t : tracked) {
            if (out.size() >= options.max_regions) break;
            double xs[4], ys[4];
            for (int i = 0; i < 4; ++i) {
                xs[i] = D(t.corners[i].x) * sx, ys[i] = D(t.corners[i].y) * sy;
                if (t.has_sensor && (f.sensor.present & kSensorPose) != 0 && k.fx > 0 && k.fy > 0) {
                    // the direction in the old camera, into the world, back into the new camera
                    const double ray[3] = {(xs[i] - D(k.cx)) / D(k.fx), -(ys[i] - D(k.cy)) / D(k.fy), -1};
                    double world[3], cam[3];
                    turn(t.sensor, ray, world);
                    const Quat q = f.sensor.physical.rotation;
                    turn({-q.x, -q.y, -q.z, q.w}, world, cam);
                    if (cam[2] < -1e-9) xs[i] = D(k.cx) + D(k.fx) * cam[0] / -cam[2], ys[i] = D(k.cy) - D(k.fy) * cam[1] / -cam[2];
                }
            }
            add_region(view, xs, ys, t.id, false, out);
        }
        if ((f.sensor.present & kSensorPose) == 0 || !(k.fx > 0) || !(k.fy > 0)) return;
        const Pose& sp = f.sensor.physical;
        const Quat back{-sp.rotation.x, -sp.rotation.y, -sp.rotation.z, sp.rotation.w};
        for (const PredictedMarker& p : predictions) {
            if (out.size() >= options.max_regions) break;
            if (std::any_of(tracked.begin(), tracked.end(), [&](const Tracked& t) { return t.id == p.id; })) continue;
            double xs[4], ys[4];
            bool in_front = true;
            for (int i = 0; i < 4 && in_front; ++i) {
                const double d[3] = {D(p.corners[i].x) - D(sp.position.x), D(p.corners[i].y) - D(sp.position.y), D(p.corners[i].z) - D(sp.position.z)};
                double cam[3];
                turn(back, d, cam);
                in_front = cam[2] < -1e-3;
                if (in_front) xs[i] = D(k.cx) + D(k.fx) * cam[0] / -cam[2], ys[i] = D(k.cy) - D(k.fy) * cam[1] / -cam[2];
            }
            // in front of the camera, at least partly inside the image and large enough to be found
            if (!in_front || *std::max_element(xs, xs + 4) < 0 || *std::max_element(ys, ys + 4) < 0 || *std::min_element(xs, xs + 4) > static_cast<double>(view.width) ||
                *std::min_element(ys, ys + 4) > static_cast<double>(view.height) || std::max(*std::max_element(xs, xs + 4) - *std::min_element(xs, xs + 4), *std::max_element(ys, ys + 4) - *std::min_element(ys, ys + 4)) < 8)
                continue;
            if (add_region(view, xs, ys, p.id, true, out)) ++predicted_regions;
        }
    }

    bool add_region(const ImageView& view, const double (&xs)[4], const double (&ys)[4], std::uint32_t id, bool predicted, std::vector<Region>& out) const {
        const double x0 = *std::min_element(xs, xs + 4), x1 = *std::max_element(xs, xs + 4), y0 = *std::min_element(ys, ys + 4), y1 = *std::max_element(ys, ys + 4);
        const double extent = std::max(x1 - x0, y1 - y0);
        const double side = std::max(extent * D(options.region_scale), extent + 2.0 * options.region_margin);
        const double cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(side)) return false;
        const auto pixel = [](double v, std::uint32_t limit) { return static_cast<std::int64_t>(std::clamp(v, 0.0, static_cast<double>(limit))); };
        const std::int64_t rx0 = pixel(std::floor(cx - side / 2), view.width), ry0 = pixel(std::floor(cy - side / 2), view.height);
        const std::int64_t rx1 = pixel(std::ceil(cx + side / 2), view.width), ry1 = pixel(std::ceil(cy + side / 2), view.height);
        if (rx1 - rx0 < 8 || ry1 - ry0 < 8) return false;
        Region r;
        r.image.x = static_cast<std::int32_t>(rx0), r.image.y = static_cast<std::int32_t>(ry0);
        r.image.width = static_cast<std::uint32_t>(rx1 - rx0), r.image.height = static_cast<std::uint32_t>(ry1 - ry0);
        r.image.expected_id = id;
        r.predicted = predicted;
        out.push_back(r);
        return true;
    }

    void update() {
        const std::int64_t t0 = clock();
        delivered.clear();
        delivered_regions.clear();
        if (recorded) {
            replay_recorded(t0);
            return;
        }
        collect(t0);
        const Frame& f = session->frame();
        if (!f.new_image || f.index == 0) return;  // the frame thread's numbers are per camera frame
        ++frames;
        // the budget: what the scans may spend accrues with time, what the detector spent leaves it
        const std::int64_t spent = busy_ns.load(std::memory_order_acquire);
        bucket += D(options.budget) * static_cast<double>(t0 - last_ns) - static_cast<double>(spent - spent_seen);
        spent_seen = spent;
        last_ns = t0;
        // the debt is at most the two scans the slots can hold: what regions spent beyond it is not repaid by waiting scans
        bucket = std::clamp(bucket, -2.0 * static_cast<double>(scan_cost_ns.load(std::memory_order_relaxed)), 2e8 * D(options.budget));
        ImageView view;
        if (session->camera_image(view) != Status::Ok || view.width == 0 || view.height == 0 || view.row_stride < view.width ||
            view.luminance.size() < static_cast<std::size_t>(view.height - 1) * view.row_stride + view.width) {
            frame_hist.add(clock() - t0);
            return;
        }
        std::vector<Region> wanted;
        bool scan = false;
        if (options.legacy_period_ms > 0) {
            const std::lock_guard lock(mutex);
            const bool in_flight = slots[0].state != SlotState::Free || slots[1].state != SlotState::Free;
            scan = !in_flight && t0 - last_scan_ns >= static_cast<std::int64_t>(options.legacy_period_ms) * 1000000;
        } else {
            cut_regions(f, view, wanted);
            const double hz = D(tracked.empty() ? options.max_scan_hz : options.tracked_scan_hz);
            // the rate's period less 10 %, so a camera's frame jitter does not halve a cap equal to its frame rate
            scan = hz > 0 && static_cast<double>(t0 - last_scan_ns) * hz >= 0.9e9 && bucket >= 0;
        }
        if (!scan && wanted.empty()) {
            frame_hist.add(clock() - t0);
            return;
        }
        if (scan) {
            Region r;
            r.image.width = view.width, r.image.height = view.height;
            r.image.scan = 1;
            r.image.expected_id = 0xFFFFFFFFu;
            wanted.insert(wanted.begin(), r);
            last_scan_ns = t0;
        }
        Slot* slot = nullptr;
        bool carried = false;
        {
            const std::lock_guard lock(mutex);
            for (Slot& s : slots)
                if (s.state == SlotState::Free) { slot = &s; break; }
            if (slot == nullptr)
                for (Slot& s : slots)
                    if (s.state == SlotState::Ready && (slot == nullptr || s.seq < slot->seq)) slot = &s;
            if (slot != nullptr && slot->state == SlotState::Ready) ++superseded, carried = !slot->regions.empty() && slot->regions.front().image.scan != 0;
            if (slot != nullptr) slot->state = SlotState::Filling;
        }
        if (slot == nullptr) {
            frame_hist.add(clock() - t0);
            return;
        }
        // a scan the detector never took moves to the newer frame that supersedes it
        if (carried && !scan) {
            Region r;
            r.image.width = view.width, r.image.height = view.height;
            r.image.scan = 1;
            r.image.expected_id = 0xFFFFFFFFu;
            wanted.insert(wanted.begin(), r);
        }
        std::size_t bytes = 0;
        for (Region& r : wanted) r.offset = bytes, bytes += static_cast<std::size_t>(r.image.width) * r.image.height;
        if (slot->pixels.size() < bytes) slot->pixels.resize(bytes);
        float pose[7] = {};
        if ((f.sensor.present & kSensorPose) != 0) {
            const Pose& p = f.sensor.physical;
            const float v[7] = {p.position.x, p.position.y, p.position.z, p.rotation.x, p.rotation.y, p.rotation.z, p.rotation.w};
            std::copy(v, v + 7, pose);
        }
        for (Region& r : wanted) {
            JageArDetectorImage& img = r.image;
            for (std::uint32_t y = 0; y < img.height; ++y)
                std::memcpy(slot->pixels.data() + r.offset + static_cast<std::size_t>(y) * img.width,
                            view.luminance.data() + static_cast<std::size_t>(img.y + static_cast<std::int32_t>(y)) * view.row_stride + static_cast<std::size_t>(img.x), img.width);
            img.stride = img.width;
            img.image_width = view.width, img.image_height = view.height;
            img.fx = view.intrinsics.fx, img.fy = view.intrinsics.fy, img.cx = view.intrinsics.cx, img.cy = view.intrinsics.cy;
            std::copy(pose, pose + 7, img.pose);
            img.timestamp_ns = f.timestamp_ns;
            img.exposure_ns = (f.sensor.present & kSensorExposure) != 0 ? f.sensor.exposure_ns : 0;
        }
        slot->regions = std::move(wanted);
        slot->frame = f.index;
        slot->to_frame_x = f.intrinsics.width > 0 ? static_cast<float>(f.intrinsics.width) / static_cast<float>(view.width) : 1;
        slot->to_frame_y = f.intrinsics.height > 0 ? static_cast<float>(f.intrinsics.height) / static_cast<float>(view.height) : 1;
        if ((f.sensor.present & kSensorPose) != 0) {
            recent.push_back({f.index, f.sensor.physical.rotation});
            if (recent.size() > 64) recent.erase(recent.begin());
        }
        std::uint64_t mine = 0;
        bool notify = false;
        {
            const std::lock_guard lock(mutex);
            slot->state = SlotState::Ready;
            slot->seq = mine = ++seq;
            slot->handed_ns = clock();
            notify = waiting;
        }
        if (notify) wake.notify_one();
        ++requests;
        if (options.lockstep) {
            std::unique_lock lock(mutex);
            done_cv.wait(lock, [&] { return completed >= mine || failed || stopping; });
        }
        if (options.lockstep) collect(clock());
        frame_hist.add(clock() - t0);
    }

    // The indices of the frames shown lately by their timestamps, so a recorded detection names the frame it was found in.
    std::vector<std::pair<std::int64_t, std::uint64_t>> shown;

    void replay_recorded(std::int64_t t) {
        recorded_buffer.clear();
        session->recorded_detections(recorded_buffer);
        const Frame& f = session->frame();
        if (f.new_image) {
            ++frames;
            shown.push_back({f.timestamp_ns, f.index});
            if (shown.size() > 64) shown.erase(shown.begin());
        }
        for (const Detection& d : recorded_buffer) {
            Observation o;
            o.detection = d;
            o.frame = f.index;
            for (auto it = shown.rbegin(); it != shown.rend(); ++it)
                if (it->first == d.frame_timestamp_ns) { o.frame = it->second; break; }
            o.handed_ns = o.found_ns = o.delivered_ns = t;
            delivered.push_back(o);
            ++observations;
        }
        if (options.record && !recorded_buffer.empty()) (void)session->capture_detections(recorded_buffer);
        if (f.new_image) frame_hist.add(clock() - t);
    }
};

MarkerLatency::MarkerLatency(std::vector<MarkerPlacement> markers, float min_edge) : list_(std::move(markers)), min_edge_(min_edge), state_(list_.size()), out_(list_.size()) {
    for (std::size_t i = 0; i < list_.size(); ++i) out_[i].id = list_[i].id;
}

void MarkerLatency::frame(const Frame& f, std::int64_t now_ns) {
    for (std::size_t i = 0; i < list_.size(); ++i) {
        State& s = state_[i];
        Vec2 c[4];
        float edge = 0;
        bool inside = marker_in_frame(list_[i], f, c, edge) && edge >= min_edge_;
        for (const Vec2 p : c) inside = inside && p.x >= 1 && p.y >= 1 && p.x <= static_cast<float>(f.intrinsics.width) - 2 && p.y <= static_cast<float>(f.intrinsics.height) - 2;
        if (inside && !s.visible && s.hidden >= 15) s.waiting = true, s.frame = f.index, s.at_ns = now_ns, ++out_[i].entries;
        s.hidden = inside ? 0 : s.hidden + 1;
        s.visible = inside || (s.visible && s.hidden < 15);
    }
}

void MarkerLatency::observations(std::span<const Observation> delivered) {
    for (const Observation& o : delivered)
        for (std::size_t i = 0; i < list_.size(); ++i) {
            State& s = state_[i];
            if (list_[i].id != o.detection.id || !s.waiting || o.frame < s.frame) continue;
            s.waiting = false;
            out_[i].latency_ms.push_back(static_cast<double>(o.delivered_ns - s.at_ns) / 1e6);
            out_[i].latency_frames.push_back(o.frame - s.frame);
        }
}

double MarkerLatency::quantile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(q * static_cast<double>(v.size() - 1))];
}

MarkerTracker::MarkerTracker() = default;
MarkerTracker::~MarkerTracker() { stop(); }

Status MarkerTracker::start(Session& session, const DetectorFunctions& detector, const TrackerOptions& options) {
    stop();
    if (session.state() == SessionState::Closed) return Status::NotOpen;
    if (detector.detect != nullptr && (detector.open == nullptr || detector.close == nullptr)) return Status::InvalidArgument;
    if (!(options.budget > 0) || options.budget > 1 || options.max_regions > 64 || !(options.region_scale >= 1) || !std::isfinite(options.region_scale)) return Status::InvalidArgument;
    auto impl = std::make_unique<Impl>();
    impl->session = &session;
    impl->detector = detector;
    impl->options = options;
    impl->recorded = detector.detect == nullptr;
    impl->start_ns = impl->last_ns = impl->clock();
    if (!impl->recorded) {
        session.request_sensor_pose(true);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{1} << 20, &Impl::run, impl.get(), impl->thread)) {
            session.request_sensor_pose(false);
            core::emit(core::Severity::Error, "ar", "the marker detector thread did not start");
            return Status::ResourceExhausted;
        }
    }
    impl->started = true;
    impl_ = std::move(impl);
    return Status::Ok;
}

void MarkerTracker::stop() {
    if (impl_ == nullptr) return;
    if (!impl_->recorded) {
        {
            const std::lock_guard lock(impl_->mutex);
            impl_->stopping = true;
        }
        impl_->wake.notify_all();
        impl_->done_cv.notify_all();
        platform::join_thread(impl_->thread);
        impl_->session->request_sensor_pose(false);
    }
    impl_.reset();
}

bool MarkerTracker::running() const noexcept { return impl_ != nullptr && impl_->started; }

void MarkerTracker::update() {
    if (impl_ != nullptr) impl_->update();
}

void MarkerTracker::predict(std::span<const PredictedMarker> markers) {
    if (impl_ != nullptr) impl_->predictions.assign(markers.begin(), markers.end());
}

std::span<const Observation> MarkerTracker::observations() const noexcept JAGE_LIFETIMEBOUND { return impl_ != nullptr ? std::span<const Observation>(impl_->delivered) : std::span<const Observation>{}; }
std::span<const RegionResult> MarkerTracker::region_results() const noexcept JAGE_LIFETIMEBOUND {
    return impl_ != nullptr ? std::span<const RegionResult>(impl_->delivered_regions) : std::span<const RegionResult>{};
}

TrackerStats MarkerTracker::stats() const {
    TrackerStats s;
    if (impl_ == nullptr) return s;
    const Impl& m = *impl_;
    s.frames = m.frames, s.requests = m.requests, s.superseded = m.superseded, s.observations = m.observations;
    s.tracked = m.tracked.size();
    s.predicted = m.predicted_regions;
    s.busy_ns = m.busy_ns.load(), s.cpu_ns = m.cpu_ns.load();
    s.wall_ns = m.clock() - m.start_ns;
    s.frame_thread_median_ns = m.frame_hist.quantile(0.5), s.frame_thread_p99_ns = m.frame_hist.quantile(0.99);
    s.frame_thread_max_ns = m.frame_hist.max, s.frame_thread_ns = m.frame_hist.sum;
    {
        const std::lock_guard lock(const_cast<Impl&>(m).mutex);
        s.scans = m.scans, s.regions = m.regions, s.region_hits = m.region_hits;
        s.predicted_hits = m.predicted_hits, s.below_margin = m.below_margin;
        s.scan_median_ns = m.scan_hist.quantile(0.5), s.region_median_ns = m.region_hist.quantile(0.5);
        s.failed = m.failed;
    }
    return s;
}

}  // namespace jage::ar
