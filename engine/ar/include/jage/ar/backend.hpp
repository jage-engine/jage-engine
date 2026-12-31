#pragma once
#include <memory>

#include "jage/ar/ar.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The device side of a session (manual 40, "Backends"): the null backend in this tree, a platform's backend registered by its layer.
namespace jage::ar {

class Backend {
public:
    virtual ~Backend() = default;
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    virtual Status configure(const SessionConfig& config) = 0;
    [[nodiscard]] virtual std::vector<CameraConfig> camera_configs() const = 0;
    virtual Status set_camera(const CameraConfig& config) = 0;
    virtual Status set_focus(FocusMode mode) { (void)mode; return Status::Ok; }
    [[nodiscard]] virtual CameraFocus camera_focus() { return {}; }
    virtual Status set_max_exposure_ns(std::int64_t ns) { return ns <= 0 ? Status::Ok : Status::Unsupported; }
    [[nodiscard]] virtual CameraExposure camera_exposure() const { return {}; }
    virtual Status resume() = 0;
    virtual Status pause() = 0;
    virtual void set_display(std::uint32_t rotation, std::uint32_t width, std::uint32_t height) = 0;
    // The display rotation the backend follows without set_display (the device's); 0 for a backend that follows none.
    [[nodiscard]] virtual std::uint32_t display_rotation() const noexcept { return 0; }
    // Fills the frame of this update; a backend without a new image leaves new_image false and the rest as it was.
    virtual Status update(std::int64_t clock_ns, Frame& frame) = 0;
    virtual Status camera_image(ImageView& out) const = 0;
    // camera_image packed into out under the backend's own lock (out empty: info only); a backend whose image another thread can release overrides it.
    virtual Status copy_camera_image(std::span<std::uint8_t> out, ImageView& info) const;
    virtual Status camera_texture(PlatformImage& out) const = 0;
    [[nodiscard]] virtual BufferStats buffer_stats() const { return {}; }
    [[nodiscard]] virtual std::span<const Plane> planes() const noexcept JAGE_LIFETIMEBOUND = 0;
    [[nodiscard]] virtual std::span<const FeaturePoint> points() const noexcept JAGE_LIFETIMEBOUND = 0;
    // Hits nearest first; an empty list while the camera does not track.
    virtual Status hit_test(const Frame& frame, Vec2 screen, std::vector<Hit>& out) const = 0;
    virtual Status create_anchor(const Pose& pose, std::uint64_t trackable, std::uint64_t& id) = 0;
    virtual Status anchor(std::uint64_t id, AnchorInfo& out) const = 0;
    virtual Status remove_anchor(std::uint64_t id) = 0;
    [[nodiscard]] virtual std::vector<AnchorInfo> anchors() const = 0;
    virtual Status start_video(std::string_view path) = 0;
    virtual Status stop_video() = 0;
    // True when the recording ran out (the null backend without loop).
    [[nodiscard]] virtual bool finished() const noexcept { return false; }
    // The frame's physical pose, exposure and rolling shutter skew; asked after an update with a new image while a capture runs.
    virtual void read_sensor(Frame& frame) { (void)frame; }
    // On while a capture runs: the backend reads the physical pose with the camera it reads anyway at the update.
    virtual void set_sensor_reads(bool on) { (void)on; }
    // read_sensor for a capture's frame thread: what is cheap now, the rest behind a token whose values resolve_sensor gives the writer
    // (out null: dropped); a backend whose reads are all cheap reads everything and leaves the token null.
    virtual void read_sensor_deferred(Frame& frame, void*& token) { read_sensor(frame); token = nullptr; }
    virtual void resolve_sensor(void* token, CameraSensor* out) { (void)token; (void)out; }
    // Any thread may call it while a capture runs (the motion sensor thread does) to read deferred values before the backend must itself.
    virtual void service_sensor() {}
    // A replay's recorded motion samples not handed out yet that came before the frame it shows (through_shown and finished: all).
    virtual void recorded_imu(std::vector<ImuSample>& out, bool through_shown) { (void)out; (void)through_shown; }
    // The physical pose the backend read at its update (set_sensor_reads on) into frame.sensor, for a marker tracker without a capture.
    virtual void read_sensor_pose(Frame& frame) { (void)frame; }
    // A replay's recorded detections stored after the frames shown since the last call, the one shown included.
    virtual void recorded_detections(std::vector<Detection>& out) { (void)out; }
};

using BackendFactory = std::unique_ptr<Backend> (*)();
// A platform layer registers its device backend at static initialisation; Auto picks it over the null backend.
void register_backend(BackendKind kind, BackendFactory factory);
[[nodiscard]] bool backend_available(BackendKind kind) noexcept;

[[nodiscard]] std::unique_ptr<Backend> make_null_backend();

// The plane and feature point cast both backends agree on (manual 40, "Hit test"); the null backend answers with it.
void cast_hits(const Frame& frame, std::span<const Plane> planes, std::span<const FeaturePoint> points, Vec2 screen, std::vector<Hit>& out);
[[nodiscard]] bool screen_ray(const Frame& frame, Vec2 screen, Vec3& origin, Vec3& direction) noexcept;
[[nodiscard]] bool inside_polygon(std::span<const Vec2> polygon, float x, float z) noexcept;
// Rotation whose columns are the axes x, y and z; hit basis (+y normal, +x across ray, +z toward camera).
[[nodiscard]] Quat from_axes(Vec3 x, Vec3 y, Vec3 z) noexcept;
[[nodiscard]] Quat hit_rotation(Vec3 normal, Vec3 direction, Quat camera) noexcept;

}  // namespace jage::ar

JAGE_FP_STRICT_END
