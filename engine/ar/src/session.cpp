// The session: lifecycle rules over any backend, the frame counter, the streaming capture into JAGE's recording format (manual 40, "Session").
#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>

#include "jage/ar/backend.hpp"
#include "jage/ar/recording.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::ar {

constexpr std::size_t kMaxImuPending = 65536;  // samples the sensor thread holds between two frames; past it they count as dropped
constexpr std::uint32_t kMaxSensorTokens = 1024;  // frames whose deferred sensor values wait for the writer; past it the frame thread reads them
constexpr std::size_t kHistogramBuckets = 4096;  // the frame thread's capture time in microseconds, the last bucket the rest

struct Recorder {
    std::string path;
    CaptureOptions options;
    RecordingWriter writer;
    std::uint64_t frames_seen = 0;
    std::vector<AnchorInfo> anchors;
    std::vector<ImuSample> imu_out;
    std::vector<std::uint8_t> payload;
    Backend* backend = nullptr;  // for the sensor thread's service_sensor
    std::uint64_t early_taps = 0, early_detections = 0;
    // the sensor thread's side
    mutable std::mutex imu_mutex;
    std::vector<ImuSample> imu_pending;
    std::uint64_t imu_dropped = 0, accelerometer = 0, gyroscope = 0;
    bool imu_running = false;
    std::uint32_t imu_period_us = 0;
    // the frame thread's capture time
    std::array<std::uint32_t, kHistogramBuckets> histogram{};
    std::uint64_t timed = 0, total_ns = 0, max_ns = 0;

    static void sink(std::span<const ImuSample> samples, void* user) {
        auto* r = static_cast<Recorder*>(user);
        {
            const std::lock_guard lock(r->imu_mutex);
            for (const ImuSample& s : samples) (s.kind == ImuKind::Gyroscope ? r->gyroscope : r->accelerometer) += 1;
            const std::size_t room = kMaxImuPending - std::min(kMaxImuPending, r->imu_pending.size());
            const std::size_t take = std::min(room, samples.size());
            r->imu_pending.insert(r->imu_pending.end(), samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(take));
            r->imu_dropped += samples.size() - take;
        }
        // the sensor thread wakes every few milliseconds anyway, so it reads what the frame thread deferred
        if (r->backend != nullptr) r->backend->service_sensor();
    }
    void time(std::int64_t ns) {
        const std::uint64_t v = static_cast<std::uint64_t>(std::max<std::int64_t>(ns, 0));
        ++histogram[static_cast<std::size_t>(std::min<std::uint64_t>(v / 1000, kHistogramBuckets - 1))];
        ++timed;
        total_ns += v;
        max_ns = std::max(max_ns, v);
    }
    std::uint32_t quantile(double q) const {
        if (timed == 0) return 0;
        const std::uint64_t rank = static_cast<std::uint64_t>(q * static_cast<double>(timed - 1));
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < histogram.size(); ++i) {
            seen += histogram[i];
            if (seen > rank) return static_cast<std::uint32_t>(i * 1000 + 500);
        }
        return static_cast<std::uint32_t>(kHistogramBuckets * 1000);
    }
};

namespace {

const ImuSource* g_imu_source = nullptr;
std::mutex g_imu_mutex;

}  // namespace

void set_imu_source(const ImuSource* source) noexcept {
    const std::lock_guard lock(g_imu_mutex);
    g_imu_source = source;
}
const ImuSource* imu_source() noexcept {
    const std::lock_guard lock(g_imu_mutex);
    return g_imu_source;
}

namespace {

struct Factories {
    std::mutex mutex;
    std::array<BackendFactory, 4> table{};
};
Factories& factories() {
    static Factories* f = new Factories;
    return *f;
}

BackendFactory factory(BackendKind kind) {
    const auto idx = static_cast<std::size_t>(kind);
    Factories& f = factories();
    const std::lock_guard<std::mutex> lock(f.mutex);
    return idx < f.table.size() ? f.table[idx] : nullptr;
}

template <typename T> void mix(std::uint64_t& h, const T& v) { h = core::xxh64(&v, sizeof v, h); }
void mix_pose(std::uint64_t& h, const Pose& p) {
    for (const float v : {p.position.x, p.position.y, p.position.z, p.rotation.x, p.rotation.y, p.rotation.z, p.rotation.w}) mix(h, v);
}

}  // namespace

void register_backend(BackendKind kind, BackendFactory f) {
    if (kind == BackendKind::Auto) return;
    const auto idx = static_cast<std::size_t>(kind);
    Factories& all = factories();
    const std::lock_guard<std::mutex> lock(all.mutex);
    if (idx < all.table.size()) all.table[idx] = f;
}

bool backend_available(BackendKind kind) noexcept {
    if (kind == BackendKind::Null || kind == BackendKind::Auto) return true;
    return factory(kind) != nullptr;
}

bool pack_luminance(const ImageView& image, std::span<std::uint8_t> out) noexcept {
    const std::size_t w = image.width, h = image.height, stride = image.row_stride;
    if (stride < w || out.size() < w * h || (h > 0 && image.luminance.size() < (h - 1) * stride + w)) return false;
    for (std::size_t y = 0; y < h; ++y) std::copy_n(image.luminance.begin() + static_cast<std::ptrdiff_t>(y * stride), w, out.begin() + static_cast<std::ptrdiff_t>(y * w));
    return true;
}

double luminance_mean(const ImageView& image) noexcept {
    const std::size_t w = image.width, h = image.height, stride = image.row_stride;
    if (w == 0 || h == 0 || stride < w || image.luminance.size() < (h - 1) * stride + w) return 0;
    std::uint64_t sum = 0;
    for (std::size_t y = 0; y < h; ++y)
        for (std::size_t x = 0; x < w; ++x) sum += image.luminance[y * stride + x];
    return static_cast<double>(sum) / static_cast<double>(w * h);
}

Session::Session() = default;
Session::~Session() { close(); }

Status Session::open(const SessionConfig& config) {
    close();
    BackendKind kind = config.backend;
    if (kind == BackendKind::Auto) {
        if (factory(BackendKind::ArCore) != nullptr) kind = BackendKind::ArCore;
        else if (factory(BackendKind::ArKit) != nullptr) kind = BackendKind::ArKit;
        else kind = BackendKind::Null;
    }
    std::unique_ptr<Backend> backend;
    if (kind == BackendKind::Null) {
        backend = make_null_backend();
    } else if (const BackendFactory f = factory(kind); f != nullptr) {
        backend = f();
    }
    if (backend == nullptr) {
        core::emit(core::Severity::Error, "ar", "no " + std::string(backend_name(kind)) + " backend in this build");
        return Status::Unsupported;
    }
    const Status s = backend->configure(config);
    if (s != Status::Ok) return s;
    const std::vector<CameraConfig> configs = backend->camera_configs();
    const std::size_t pick = pick_camera_config(configs, config.camera);
    if (pick == configs.size()) {
        core::emit(core::Severity::Error, "ar", "the backend offers no camera config");
        return Status::NotFound;
    }
    if (const Status c = backend->set_camera(configs[pick]); c != Status::Ok) return c;
    if (pose_users_ != 0) backend->set_sensor_reads(true);
    config_ = config;
    config_.max_exposure_ns = 0;
    if (config.max_exposure_ns > 0 && backend->set_max_exposure_ns(config.max_exposure_ns) == Status::Ok) {
        config_.max_exposure_ns = config.max_exposure_ns;
    }
    kind_ = kind;
    camera_ = configs[pick];
    {
        const std::lock_guard lock(backend_lock_);
        backend_ = std::move(backend);
    }
    frame_ = {};
    state_ = SessionState::Paused;
    return Status::Ok;
}

void Session::close() {
    if (recorder_ != nullptr) (void)stop_capture();
    const std::lock_guard lock(backend_lock_);
    if (backend_ != nullptr && state_ == SessionState::Running) (void)backend_->pause();
    if (backend_ != nullptr) closed_buffers_ = backend_->buffer_stats();
    backend_.reset();
    frame_ = {};
    state_ = SessionState::Closed;
}

Status Session::resume() {
    if (backend_ == nullptr) return Status::NotOpen;
    if (state_ == SessionState::Running) return Status::Ok;
    if (state_ == SessionState::Finished) return Status::NotRunning;
    const Status s = backend_->resume();
    if (s != Status::Ok) {
        state_ = SessionState::Failed;
        core::emit(core::Severity::Error, "ar", "resume: " + std::string(status_name(s)));
        return s;
    }
    state_ = SessionState::Running;
    return Status::Ok;
}

Status Session::pause() {
    if (backend_ == nullptr) return Status::NotOpen;
    if (state_ != SessionState::Running) return Status::Ok;
    const std::lock_guard lock(backend_lock_);
    const Status s = backend_->pause();
    state_ = SessionState::Paused;
    return s;
}

std::vector<CameraConfig> Session::camera_configs() const { return backend_ != nullptr ? backend_->camera_configs() : std::vector<CameraConfig>{}; }

Status Session::set_camera(const CameraRequest& request) {
    if (backend_ == nullptr) return Status::NotOpen;
    if (state_ == SessionState::Running) return Status::NotPaused;
    const std::vector<CameraConfig> configs = backend_->camera_configs();
    const std::size_t pick = pick_camera_config(configs, request);
    if (pick == configs.size()) return Status::NotFound;
    const std::lock_guard lock(backend_lock_);
    const Status s = backend_->set_camera(configs[pick]);
    if (s != Status::Ok) return s;
    camera_ = configs[pick];
    config_.camera = request;
    return Status::Ok;
}

Status Session::set_focus(FocusMode mode) {
    if (backend_ == nullptr) return Status::NotOpen;
    const std::lock_guard lock(backend_lock_);
    const Status s = backend_->set_focus(mode);
    if (s == Status::Ok) config_.focus = mode;
    return s;
}

CameraFocus Session::camera_focus() {
    if (backend_ == nullptr) return {};
    const std::lock_guard lock(backend_lock_);
    return backend_->camera_focus();
}

Status Session::set_max_exposure_ns(std::int64_t ns) {
    if (backend_ == nullptr) return Status::NotOpen;
    const std::int64_t clamped = ns > 0 ? ns : 0;
    const std::lock_guard lock(backend_lock_);
    const Status s = backend_->set_max_exposure_ns(clamped);
    if (s == Status::Ok) config_.max_exposure_ns = clamped;
    return s;
}

CameraExposure Session::camera_exposure() const {
    if (backend_ == nullptr) return {};
    const std::lock_guard lock(backend_lock_);
    return backend_->camera_exposure();
}

void Session::set_display(std::uint32_t rotation, std::uint32_t width, std::uint32_t height) {
    if (backend_ != nullptr) backend_->set_display(rotation, width, height);
}

Status Session::update(std::int64_t clock_ns) {
    if (backend_ == nullptr) return Status::NotOpen;
    if (state_ != SessionState::Running) return Status::NotRunning;
    const std::lock_guard lock(backend_lock_);
    const Status s = backend_->update(clock_ns, frame_);
    if (s != Status::Ok) return s;
    if (kind_ != BackendKind::Null) frame_.thermal = platform_thermal();
    if (frame_.new_image) ++frame_.index;
    if (recorder_ != nullptr) capture();
    else if (pose_users_ != 0 && frame_.new_image) backend_->read_sensor_pose(frame_);
    if (backend_->finished()) state_ = SessionState::Finished;
    return Status::Ok;
}

// The frame thread's part of a capture: the motion samples since the last frame, then the frame encoded into the writer's queue; no IO here.
void Session::capture() {
    Recorder& r = *recorder_;
    const bool replay_done = kind_ == BackendKind::Null && backend_->finished();
    if (!frame_.new_image && !replay_done) return;
    const std::int64_t start = platform::monotonic_ns();
    if (frame_.new_image && !r.writer.is_open()) {
        RecordingHeader h;
        h.camera = camera_;
        h.view_width = frame_.view_width;
        h.view_height = frame_.view_height;
        h.display_rotation = backend_->display_rotation();
        h.images = r.options.images;
        h.every = std::max(1u, r.options.every);
        Status s = Status::Ok;
        {
            const std::lock_guard lock(capture_lock_);
            r.writer.set_sensor_resolver([](void* user, void* token, CameraSensor* out) { static_cast<Backend*>(user)->resolve_sensor(token, out); }, backend_.get());
            s = r.writer.open(r.path, h, r.options.queue_bytes);
            if (s == Status::Ok) r.writer.note_dropped(r.early_taps, r.early_detections);
        }
        if (s != Status::Ok) {
            core::emit(core::Severity::Error, "ar", "the capture cannot write " + r.path + ": " + std::string(status_name(s)));
            pose_users_ -= pose_users_ != 0 ? 1 : 0;
            backend_->set_sensor_reads(pose_users_ != 0);
            if (kind_ != BackendKind::Null && pose_users_ == 0) frame_.sensor = {};
            const std::lock_guard lock(capture_lock_);
            stop_imu(r);
            recorder_.reset();
            return;
        }
    }
    if (!r.writer.is_open()) return;
    std::uint64_t dropped = 0;
    backend_->recorded_imu(r.imu_out, false);
    if (r.options.mapping) r.imu_out.clear();
    {
        const std::lock_guard lock(r.imu_mutex);
        if (r.imu_out.empty()) r.imu_out.swap(r.imu_pending);
        else r.imu_out.insert(r.imu_out.end(), r.imu_pending.begin(), r.imu_pending.end());
        r.imu_pending.clear();
        dropped = r.imu_dropped;
        r.imu_dropped = 0;
    }
    if (frame_.new_image) {
        void* token = nullptr;
        if (r.writer.sensor_tokens() < kMaxSensorTokens) backend_->read_sensor_deferred(frame_, token);
        else backend_->read_sensor(frame_);
        if (!r.options.mapping) r.anchors = backend_->anchors();
        ImageView image;
        const bool take = r.options.images != CaptureImages::None && r.frames_seen % std::max(1u, r.options.every) == 0 && backend_->camera_image(image) == Status::Ok;
        ++r.frames_seen;
        if (r.options.mapping) encode_frame_payload({&frame_, nullptr, false, {}, {}, {}}, r.payload);
        else encode_frame_payload({&frame_, take ? &image : nullptr, r.options.images == CaptureImages::Half, backend_->planes(), backend_->points(), r.anchors}, r.payload);
        r.payload = r.writer.submit(std::move(r.payload), take, r.imu_out, dropped, token);
    } else {
        r.writer.submit_imu(r.imu_out, dropped);
    }
    if (replay_done && !r.options.mapping) {
        backend_->recorded_imu(r.imu_out, true);
        r.writer.submit_imu(r.imu_out, 0);
    }
    r.time(platform::monotonic_ns() - start);
}

void Session::stop_imu(Recorder& r) {
    if (!r.imu_running) return;
    if (const ImuSource* source = imu_source(); source != nullptr && source->stop != nullptr) source->stop();
    r.imu_running = false;
}

Status Session::camera_image(ImageView& out) const {
    if (backend_ == nullptr) return Status::NotOpen;
    return backend_->camera_image(out);
}

Status Session::copy_camera_image(std::span<std::uint8_t> out, ImageView& info) const {
    const std::lock_guard lock(backend_lock_);
    if (backend_ == nullptr) return Status::NotOpen;
    return backend_->copy_camera_image(out, info);
}

Status Backend::copy_camera_image(std::span<std::uint8_t> out, ImageView& info) const {
    ImageView view;
    if (const Status s = camera_image(view); s != Status::Ok) return s;
    info = view;
    info.luminance = {};
    if (out.empty()) return Status::Ok;
    return pack_luminance(view, out) ? Status::Ok : Status::InvalidArgument;
}

Status Session::camera_texture(PlatformImage& out) const {
    const std::lock_guard lock(backend_lock_);
    if (backend_ == nullptr) return Status::NotOpen;
    return backend_->camera_texture(out);
}

BufferStats Session::buffer_stats() const {
    const std::lock_guard lock(backend_lock_);
    return backend_ != nullptr ? backend_->buffer_stats() : closed_buffers_;
}

std::span<const Plane> Session::planes() const noexcept JAGE_LIFETIMEBOUND { return backend_ != nullptr ? backend_->planes() : std::span<const Plane>{}; }
std::span<const FeaturePoint> Session::points() const noexcept JAGE_LIFETIMEBOUND { return backend_ != nullptr ? backend_->points() : std::span<const FeaturePoint>{}; }

Status Session::hit_test(Vec2 screen, std::vector<Hit>& out) {
    out.clear();
    if (backend_ == nullptr) return Status::NotOpen;
    if (state_ != SessionState::Running) return Status::NotRunning;
    const Status s = backend_->hit_test(frame_, screen, out);
    if (s == Status::Ok && recorder_ != nullptr && !recorder_->options.mapping) {
        const Tap tap{screen, std::vector<Hit>(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(out.size(), kMaxHits)))};
        if (recorder_->writer.is_open()) recorder_->writer.submit_taps({&tap, 1});
        else ++recorder_->early_taps;
    }
    return s;
}

Status Session::create_anchor(const Pose& pose, std::uint64_t trackable, std::uint64_t& id) {
    if (backend_ == nullptr) return Status::NotOpen;
    if (state_ != SessionState::Running) return Status::NotRunning;
    return backend_->create_anchor(pose, trackable, id);
}

Status Session::anchor(std::uint64_t id, AnchorInfo& out) const {
    if (backend_ == nullptr) return Status::NotOpen;
    const Status s = backend_->anchor(id, out);
    if (s == Status::Ok && state_ != SessionState::Running && out.tracking == TrackingState::Tracking) out.tracking = TrackingState::Paused;
    return s;
}

Status Session::remove_anchor(std::uint64_t id) {
    if (backend_ == nullptr) return Status::NotOpen;
    return backend_->remove_anchor(id);
}

std::vector<AnchorInfo> Session::anchors() const { return backend_ != nullptr ? backend_->anchors() : std::vector<AnchorInfo>{}; }

Status Session::start_capture(std::string_view path, const CaptureOptions& options) {
    if (backend_ == nullptr) return Status::NotOpen;
    if (recorder_ != nullptr || path.empty() || options.every == 0) return Status::InvalidArgument;
    // the file is made now, so a path that cannot be written fails here; the writer starts at the first frame, which names the view
    if (!platform::write_file(path, {})) {
        core::emit(core::Severity::Error, "ar", "the capture cannot write " + std::string(path));
        return Status::Io;
    }
    auto r = std::make_unique<Recorder>();
    r->path = std::string(path);
    r->options = options;
    if (options.mapping) r->options.images = CaptureImages::None, r->options.imu = false;
    r->backend = backend_.get();
    if (r->options.imu && kind_ != BackendKind::Null) {
        if (const ImuSource* source = imu_source(); source != nullptr && source->start != nullptr) {
            r->imu_running = source->start(&Recorder::sink, r.get(), r->imu_period_us);
            if (!r->imu_running) core::emit(core::Severity::Warning, "ar", "the capture runs without motion samples: the sensors did not start");
        }
    }
    {
        const std::lock_guard lock(backend_lock_);
        ++pose_users_;
        backend_->set_sensor_reads(true);
    }
    const std::lock_guard lock(capture_lock_);
    recorder_ = std::move(r);
    return Status::Ok;
}

Status Session::stop_capture(CaptureStats* stats) {
    if (recorder_ == nullptr) return Status::InvalidArgument;
    Recorder& r = *recorder_;
    stop_imu(r);
    Status opened = Status::Ok;
    if (!r.writer.is_open()) {
        RecordingHeader h;
        h.camera = camera_;
        h.images = r.options.images;
        h.every = std::max(1u, r.options.every);
        const std::lock_guard lock(capture_lock_);
        opened = r.writer.open(r.path, h, r.options.queue_bytes);
        if (opened == Status::Ok) r.writer.note_dropped(r.early_taps, r.early_detections);
    }
    {
        const std::lock_guard lock(r.imu_mutex);
        r.imu_out.insert(r.imu_out.end(), r.imu_pending.begin(), r.imu_pending.end());
        r.imu_pending.clear();
    }
    r.writer.submit_imu(r.imu_out, r.imu_dropped);
    r.imu_dropped = 0;
    Status s = Status::Ok;
    {
        const std::lock_guard lock(capture_lock_);
        s = r.writer.close();
    }
    if (opened != Status::Ok) s = opened;
    if (stats != nullptr) *stats = capture_stats();
    if (s != Status::Ok) core::emit(core::Severity::Error, "ar", "cannot write the recording " + r.path);
    if (backend_ != nullptr) {
        const std::lock_guard lock(backend_lock_);
        pose_users_ -= pose_users_ != 0 ? 1 : 0;
        backend_->set_sensor_reads(pose_users_ != 0);
        if (kind_ != BackendKind::Null && pose_users_ == 0) frame_.sensor = {};
    }
    const std::lock_guard lock(capture_lock_);
    recorder_.reset();
    return s;
}

CaptureStats Session::capture_stats() const {
    if (recorder_ == nullptr) return {};
    const Recorder& r = *recorder_;
    CaptureStats out = r.writer.stats();
    {
        const std::lock_guard lock(r.imu_mutex);
        out.accelerometer = r.accelerometer;
        out.gyroscope = r.gyroscope;
    }
    out.imu_period_us = r.imu_period_us;
    out.frame_thread_ns = r.total_ns;
    out.frame_thread_max_ns = r.max_ns;
    out.frame_thread_median_ns = r.quantile(0.5);
    out.frame_thread_p99_ns = r.quantile(0.99);
    return out;
}

Status Session::capture_detections(std::span<const Detection> detections) {
    const std::lock_guard lock(capture_lock_);
    if (recorder_ == nullptr) return Status::NotRunning;
    if (recorder_->writer.is_open()) recorder_->writer.submit_detections(detections);
    else recorder_->early_detections += detections.size();
    return Status::Ok;
}

void Session::request_sensor_pose(bool on) {
    const std::lock_guard lock(backend_lock_);
    if (on) ++pose_users_;
    else if (pose_users_ != 0) --pose_users_;
    if (backend_ != nullptr) backend_->set_sensor_reads(pose_users_ != 0);
    // the frame of this step was read before the first request: its sensor pose too, so its image's detections are not lost
    if (on && backend_ != nullptr && state_ == SessionState::Running && frame_.new_image && (frame_.sensor.present & kSensorPose) == 0) backend_->read_sensor_pose(frame_);
}

void Session::recorded_detections(std::vector<Detection>& out) {
    if (backend_ != nullptr) backend_->recorded_detections(out);
}

Status Session::start_video(std::string_view path) {
    if (backend_ == nullptr) return Status::NotOpen;
    return backend_->start_video(path);
}

Status Session::stop_video() {
    if (backend_ == nullptr) return Status::NotOpen;
    return backend_->stop_video();
}

std::uint64_t Session::state_hash() const {
    std::uint64_t h = frame_hash(frame_);
    mix(h, static_cast<std::uint8_t>(state()));
    for (const Plane& p : planes()) {
        mix(h, p.id);
        mix(h, p.subsumed_by);
        mix(h, static_cast<std::uint8_t>(p.type));
        mix(h, static_cast<std::uint8_t>(p.tracking));
        mix_pose(h, p.center);
        mix(h, p.extent_x);
        mix(h, p.extent_z);
        for (const Vec2 v : p.polygon) { mix(h, v.x); mix(h, v.y); }
    }
    for (const FeaturePoint& p : points()) {
        mix(h, p.id);
        for (const float v : {p.position.x, p.position.y, p.position.z, p.confidence}) mix(h, v);
    }
    for (const AnchorInfo& a : anchors()) {
        mix(h, a.id);
        mix(h, a.trackable);
        mix(h, static_cast<std::uint8_t>(a.tracking));
        mix_pose(h, a.pose);
    }
    return h;
}

}  // namespace jage::ar
