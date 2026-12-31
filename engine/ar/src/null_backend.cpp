// The null backend: replays a recording against the caller's clock, anchors on its planes, hits from the recording or the cast (manual 40).
#include <algorithm>
#include <array>
#include <cmath>
#include <map>

#include "jage/ar/backend.hpp"
#include "jage/ar/recording.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::ar {
namespace {

constexpr std::size_t kMaxAnchors = 4096;
constexpr float kTapMatch = 0.5f;  // pixels: a tap this close to a recorded one gets the recorded answer
constexpr std::size_t kNone = static_cast<std::size_t>(-1);

struct Anchor {
    Pose local{};   // in the plane's centre space when riding on one, in the recorded anchor's it follows, else in the world
    Pose world{};
    std::uint64_t trackable = 0;
    std::uint64_t follows = 0;  // a free anchor's nearest recorded free anchor at its creation: it moves as the device moved that one
    TrackingState tracking = TrackingState::Tracking;  // a followed anchor's recorded state
};

class NullBackend final : public Backend {
public:
    std::string_view name() const noexcept override { return "null"; }

    Status configure(const SessionConfig& config) override {
        config_ = config;
        if (config.data != nullptr) {
            recording_ = config.data;
        } else {
            if (config.recording.empty()) {
                core::emit(core::Severity::Error, "ar", "the null backend needs a recording (ArSession.recording or SessionConfig::recording)");
                return Status::InvalidArgument;
            }
            auto r = std::make_shared<Recording>();
            std::string error;
            const Status s = read_recording(config.recording, *r, error);
            if (s != Status::Ok) {
                core::emit(core::Severity::Error, "ar", config.recording + ": " + error);
                return s;
            }
            recording_ = std::move(r);
        }
        if (recording_->frames.empty()) {
            core::emit(core::Severity::Error, "ar", "the recording holds no frame");
            return Status::Corrupt;
        }
        exposure_ = {};
        exposure_.cap_supported = true;
        exposure_.min_ns = 100000;
        exposure_.max_ns = 100000000;
        (void)set_max_exposure_ns(config.max_exposure_ns);
        return Status::Ok;
    }

    Status set_max_exposure_ns(std::int64_t ns) override {
        exposure_.requested_max_ns = ns > 0 ? ns : 0;
        exposure_.applied_max_ns = ns > 0 ? std::clamp(ns, exposure_.min_ns, exposure_.max_ns) : 0;
        return Status::Ok;
    }
    CameraExposure camera_exposure() const override { return exposure_; }

    std::vector<CameraConfig> camera_configs() const override { return {recording_->camera}; }
    Status set_camera(const CameraConfig& config) override { return config == recording_->camera ? Status::Ok : Status::NotFound; }
    Status resume() override { rebase_ = true; return Status::Ok; }
    Status pause() override {
        paused_at_ = last_clock_ - base_;
        return Status::Ok;
    }
    // A given display replaces the recording's view and rotation for the frame's view size and background.
    void set_display(std::uint32_t rotation, std::uint32_t width, std::uint32_t height) override {
        if (width == 0 || height == 0) return;
        display_ = {rotation & 3u, width, height};
        display_given_ = display_dirty_ = true;
    }
    std::uint32_t display_rotation() const noexcept override { return display_given_ ? display_[0] : recording_ != nullptr ? recording_->display_rotation : 0; }

    Status update(std::int64_t clock_ns, Frame& frame) override {
        if (rebase_) {
            base_ = clock_ns - paused_at_;
            rebase_ = false;
        }
        last_clock_ = clock_ns;
        const std::vector<RecordedFrame>& frames = recording_->frames;
        const std::int64_t first = frames.front().frame.timestamp_ns;
        const std::int64_t last = frames.back().frame.timestamp_ns;
        const std::int64_t span = last - first;
        const std::int64_t period = std::max<std::int64_t>(1, frames.size() > 1 ? span + span / static_cast<std::int64_t>(frames.size() - 1) : 1);
        std::int64_t t = clock_ns - base_;
        if (t < 0) t = 0;
        finished_ = !config_.loop && t >= period;
        if (config_.loop) {
            laps_ = static_cast<std::uint64_t>(t / period);
            t %= period;
        }
        std::size_t k = 0;
        while (k + 1 < frames.size() && frames[k + 1].frame.timestamp_ns - first <= t) ++k;
        frame.new_image = k != cursor_ || laps_ != shown_lap_;
        if (!frame.new_image) {
            if (display_dirty_ && cursor_ != kNone) place_background(frame);
            return Status::Ok;
        }
        cursor_ = k;
        shown_lap_ = laps_;
        const RecordedFrame& rf = frames[k];
        const std::uint64_t index = frame.index;
        frame = rf.frame;
        frame.index = index;
        frame.new_image = true;
        if (config_.light == LightMode::Disabled) frame.light = {};
        exposure_.last_exposure_ns = (rf.frame.sensor.present & kSensorExposure) != 0 ? rf.frame.sensor.exposure_ns : 0;
        place_background(frame);
        tracking_ = frame.tracking;
        for (auto& [id, a] : anchors_) resolve(a);
        return Status::Ok;
    }

    Status camera_image(ImageView& out) const override {
        if (!config_.cpu_image) return Status::Unsupported;
        if (cursor_ == kNone) return Status::NotFound;
        const RecordedFrame& rf = recording_->frames[cursor_];
        if (rf.luminance.empty()) return Status::NotFound;
        out = {rf.image_width, rf.image_height, rf.frame.timestamp_ns, rf.luminance, scaled_intrinsics(rf.frame.intrinsics, rf.image_width, rf.image_height), rf.image_width};
        return Status::Ok;
    }

    Status camera_texture(PlatformImage& out) const override {
        if (cursor_ == kNone) return Status::NotFound;
        const RecordedFrame& rf = recording_->frames[cursor_];
        if (rf.luminance.empty()) return Status::NotFound;
        out = {};
        out.width = rf.image_width;
        out.height = rf.image_height;
        out.luminance = rf.luminance;
        return Status::Ok;
    }

    std::span<const Plane> planes() const noexcept JAGE_LIFETIMEBOUND override {
        if (!config_.plane_detection || cursor_ == kNone) return {};
        return recording_->frames[cursor_].planes;
    }
    std::span<const FeaturePoint> points() const noexcept JAGE_LIFETIMEBOUND override {
        if (cursor_ == kNone) return {};
        return recording_->frames[cursor_].points;
    }

    Status hit_test(const Frame& frame, Vec2 screen, std::vector<Hit>& out) const override {
        out.clear();
        if (frame.tracking != TrackingState::Tracking || cursor_ == kNone) return Status::Ok;
        for (const Tap& t : recording_->frames[cursor_].taps)
            if (std::fabs(t.screen.x - screen.x) <= kTapMatch && std::fabs(t.screen.y - screen.y) <= kTapMatch) {
                out = t.hits;
                return Status::Ok;
            }
        cast_hits(frame, planes(), points(), screen, out);
        return Status::Ok;
    }

    Status create_anchor(const Pose& pose, std::uint64_t trackable, std::uint64_t& id) override {
        if (tracking_ != TrackingState::Tracking) return Status::NotTracking;
        if (anchors_.size() >= kMaxAnchors) return Status::ResourceExhausted;
        Anchor a;
        a.world = pose;
        a.local = pose;
        if (trackable != 0) {
            const Plane* p = plane(trackable);
            if (p == nullptr) return Status::NotFound;
            a.local = compose(inverse(p->center), pose);
            a.trackable = trackable;
        } else if (const AnchorInfo* r = nearest_recorded(pose.position); r != nullptr) {
            a.local = compose(inverse(r->pose), pose);
            a.follows = r->id;
        }
        id = next_id_++;
        anchors_.emplace(id, a);
        return Status::Ok;
    }

    Status anchor(std::uint64_t id, AnchorInfo& out) const override {
        const auto it = anchors_.find(id);
        if (it == anchors_.end()) return Status::NotFound;
        const bool tracks = tracking_ == TrackingState::Tracking && it->second.tracking == TrackingState::Tracking;
        out = {id, it->second.world, tracks ? TrackingState::Tracking : TrackingState::Paused, it->second.trackable};
        return Status::Ok;
    }

    Status remove_anchor(std::uint64_t id) override { return anchors_.erase(id) != 0 ? Status::Ok : Status::NotFound; }

    std::vector<AnchorInfo> anchors() const override {
        std::vector<AnchorInfo> out;
        for (const auto& [id, a] : anchors_) {
            AnchorInfo info;
            (void)anchor(id, info);
            out.push_back(info);
        }
        return out;
    }

    Status start_video(std::string_view) override { return Status::Unsupported; }
    Status stop_video() override { return Status::Unsupported; }
    bool finished() const noexcept override { return finished_; }

    // The samples recorded after each frame before the one shown, and after the last once the replay finished: a capture writes them where they were.
    void recorded_imu(std::vector<ImuSample>& out, bool through_shown) override {
        if (cursor_ == kNone || laps_ != 0) return;
        const std::vector<RecordedFrame>& frames = recording_->frames;
        const std::size_t upto = through_shown && finished_ ? frames.size() : cursor_;
        for (; imu_fed_ < upto; ++imu_fed_) out.insert(out.end(), frames[imu_fed_].imu.begin(), frames[imu_fed_].imu.end());
    }

    void recorded_detections(std::vector<Detection>& out) override {
        if (cursor_ == kNone) return;
        const std::vector<RecordedFrame>& frames = recording_->frames;
        // a step past the end of a lap hands the rest of that lap first
        if (detections_lap_ != shown_lap_) {
            for (; detections_fed_ < frames.size(); ++detections_fed_) out.insert(out.end(), frames[detections_fed_].detections.begin(), frames[detections_fed_].detections.end());
            detections_lap_ = shown_lap_, detections_fed_ = 0;
        }
        for (; detections_fed_ <= cursor_ && detections_fed_ < frames.size(); ++detections_fed_)
            out.insert(out.end(), frames[detections_fed_].detections.begin(), frames[detections_fed_].detections.end());
    }

private:
    // The recorded image behind the view, turned and cropped as a phone of the recording's facing shows it.
    void place_background(Frame& frame) {
        const RecordedFrame& rf = recording_->frames[cursor_];
        frame.view_width = display_given_ ? display_[1] : recording_->view_width;
        frame.view_height = display_given_ ? display_[2] : recording_->view_height;
        display_dirty_ = false;
        Background& b = frame.background;
        b = {};
        b.valid = !rf.luminance.empty();
        b.width = rf.image_width;
        b.height = rf.image_height;
        background_uvs(display_rotation(), frame.view_width, frame.view_height, rf.image_width, rf.image_height, recording_->camera.facing, b.uv);
        const std::uint32_t iw = rf.image_width != 0 ? rf.image_width : frame.intrinsics.width, ih = rf.image_height != 0 ? rf.image_height : frame.intrinsics.height;
        frame.texture_intrinsics = scaled_intrinsics(frame.intrinsics, iw, ih);
        frame.lens = rf.frame.lens;
        // another view than the recording's: the lens of the frame's intrinsics through this view's crop, as a device gives for its display
        if (display_rotation() == recording_->display_rotation && frame.view_width == recording_->view_width && frame.view_height == recording_->view_height) return;
        Vec2 uv[4];
        background_uvs(display_rotation(), frame.view_width, frame.view_height, iw, ih, recording_->camera.facing, uv);
        Lens lens;
        if (lens_from_corners(frame.texture_intrinsics, uv, lens)) frame.lens = lens;
    }

    const Plane* plane(std::uint64_t id) const noexcept {
        for (const Plane& p : planes())
            if (p.id == id) return &p;
        return nullptr;
    }
    void resolve(Anchor& a) const noexcept {
        if (a.follows != 0) {
            for (const AnchorInfo& r : recording_->frames[cursor_].anchors)
                if (r.id == a.follows) {
                    a.tracking = r.tracking;
                    if (r.tracking == TrackingState::Tracking) a.world = compose(r.pose, a.local);
                }
            return;
        }
        if (a.trackable == 0) return;
        const Plane* p = plane(a.trackable);
        if (p != nullptr) a.world = compose(p->center, a.local);
    }
    // The tracking recorded anchor of the shown frame nearest to a point, the lower id on a tie; null when the frame has none.
    const AnchorInfo* nearest_recorded(Vec3 at) const noexcept {
        if (cursor_ == kNone) return nullptr;
        const AnchorInfo* best = nullptr;
        double best_d = 0;
        for (const AnchorInfo& r : recording_->frames[cursor_].anchors) {
            if (r.tracking != TrackingState::Tracking || r.trackable != 0) continue;
            const double dx = static_cast<double>(r.pose.position.x) - static_cast<double>(at.x), dy = static_cast<double>(r.pose.position.y) - static_cast<double>(at.y),
                         dz = static_cast<double>(r.pose.position.z) - static_cast<double>(at.z);
            const double d = dx * dx + dy * dy + dz * dz;
            if (best == nullptr || d < best_d || (d == best_d && r.id < best->id)) best = &r, best_d = d;
        }
        return best;
    }

    SessionConfig config_{};
    std::shared_ptr<const Recording> recording_;
    std::size_t cursor_ = kNone;
    std::uint64_t laps_ = 0, shown_lap_ = 0;
    std::size_t imu_fed_ = 0, detections_fed_ = 0;
    std::uint64_t detections_lap_ = 0;
    std::int64_t base_ = 0, paused_at_ = 0, last_clock_ = 0;
    bool rebase_ = true;
    bool finished_ = false;
    TrackingState tracking_ = TrackingState::Stopped;
    std::map<std::uint64_t, Anchor> anchors_;
    std::uint64_t next_id_ = 1;
    std::array<std::uint32_t, 3> display_{};
    bool display_given_ = false, display_dirty_ = false;
    CameraExposure exposure_{};
};

}  // namespace

std::unique_ptr<Backend> make_null_backend() { return std::make_unique<NullBackend>(); }

}  // namespace jage::ar
