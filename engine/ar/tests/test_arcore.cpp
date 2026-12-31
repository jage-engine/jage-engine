// The ARCore backend's session over a stand-in function table and shell: lifecycle, install, releases, display (manual 40, "The ARCore backend").
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "arcore_session.hpp"
#include "arcore_translate.hpp"
#include "jage/ar/backend.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/backend.hpp"
#include "jage/test/test.hpp"

namespace ar = jage::ar;
namespace ac = jage::ar::arcore;
namespace backend = jage::platform::backend;

namespace {

// What the stand-in ARCore answers and what it saw: lifecycle calls in order, references acquired minus released per kind.
struct Device {
    std::vector<std::string> calls;
    std::map<std::string, int> live;
    ArAvailability availability = AR_AVAILABILITY_SUPPORTED_INSTALLED;
    std::vector<ArInstallStatus> installs;
    ArStatus install_status = AR_SUCCESS;
    ArStatus configure_status = AR_SUCCESS;
    ArStatus update_status = AR_SUCCESS;
    std::int64_t timestamp = 0;
    int planes = 0;
    std::vector<bool> hits_on_plane;  // per hit: the plane (true) or a feature point (false)
    std::int32_t inside = 1;
    ArStatus image_status = AR_SUCCESS;
    std::int32_t image_w = 640, image_h = 480, row = 704, pixel = 1;
    std::vector<std::uint8_t> y;
    std::array<std::int32_t, 2> stream{640, 480};  // the intrinsics' image size
    bool texture_intrinsics = false;               // the intrinsics object was last filled with the texture's
    std::vector<std::uintptr_t> buffers{0x30};     // the hardware buffers ARCore cycles through, one per update
    std::size_t next_buffer = 0;
    std::int32_t geometry_changed = 1;
    int transforms = 0;
    std::array<float, 7> raw{};                    // what ArPose_getPoseRaw reads: the last pose a stand-in wrote
    ArStatus metadata_status = AR_SUCCESS;
    std::int64_t exposure = 8333333, skew = 21000000;
    std::int32_t configs_per_facing = 1;
    std::int32_t stabilizing_configs = 0;          // the number of the listed configs, from the first, with stabilisation
    std::int32_t current_config = 0;               // the config last set, 1-based; 0 none
    ArFocusMode focus = AR_FOCUS_MODE_FIXED;       // the focus of the last configure
    int pose_reads = 0;                            // ArCamera_getPose calls
};
Device* g_device = nullptr;

std::uintptr_t g_next_handle = 0x1000;
template <typename T> T* acquire(const char* kind) {
    ++g_device->live[kind];
    g_next_handle += 0x10;
    return reinterpret_cast<T*>(g_next_handle);
}
void release(const char* kind) { --g_device->live[kind]; }
ArTrackable* const kPlane = reinterpret_cast<ArTrackable*>(std::uintptr_t{0x10});
ArTrackable* const kPoint = reinterpret_cast<ArTrackable*>(std::uintptr_t{0x20});
std::int32_t g_hit = 0;

template <typename F> struct Stub;
template <typename R, typename... A> struct Stub<R (*)(A...)> {
    static R call(A...) { return R(); }
};

ac::Api stand_in() {
    ac::Api a;
#define JAGE_ARCORE_STUB(name) a.name = &Stub<decltype(a.name)>::call;
    JAGE_ARCORE_FUNCTIONS(JAGE_ARCORE_STUB)
#undef JAGE_ARCORE_STUB
    a.ArCoreApk_checkAvailability = [](void*, void*, ArAvailability* out) { *out = g_device->availability; };
    a.ArCoreApk_requestInstall = [](void*, void*, std::int32_t user, ArInstallStatus* out) -> ArStatus {
        g_device->calls.push_back("install " + std::to_string(user));
        if (g_device->install_status != AR_SUCCESS) return g_device->install_status;
        *out = g_device->installs.empty() ? AR_INSTALL_STATUS_INSTALLED : g_device->installs.front();
        if (!g_device->installs.empty()) g_device->installs.erase(g_device->installs.begin());
        return AR_SUCCESS;
    };
    a.ArSession_create = [](void*, void*, ::ArSession** out) -> ArStatus {
        *out = acquire<::ArSession>("session");
        return AR_SUCCESS;
    };
    a.ArSession_destroy = [](::ArSession*) { release("session"); };
    a.ArSession_configure = [](::ArSession*, const ArConfig*) { return g_device->configure_status; };
    a.ArConfig_setFocusMode = [](const ::ArSession*, ArConfig*, ArFocusMode mode) { g_device->focus = mode; };
    a.ArCameraConfigList_getItem = [](const ::ArSession*, const ArCameraConfigList*, std::int32_t i, ArCameraConfig* c) { (void)c; g_device->current_config = -(i + 1); };
    a.ArSession_setCameraConfig = [](const ::ArSession*, const ArCameraConfig*) -> ArStatus {
        if (g_device->current_config < 0) g_device->current_config = -g_device->current_config;
        return AR_SUCCESS;
    };
    a.ArSession_isImageStabilizationModeSupported = [](const ::ArSession*, ArImageStabilizationMode mode, std::int32_t* out) {
        *out = mode == AR_IMAGE_STABILIZATION_MODE_EIS && g_device->current_config > 0 && g_device->current_config <= g_device->stabilizing_configs ? 1 : 0;
    };
    a.ArSession_resume = [](::ArSession*) -> ArStatus {
        g_device->calls.emplace_back("resume");
        return AR_SUCCESS;
    };
    a.ArSession_pause = [](::ArSession*) -> ArStatus {
        g_device->calls.emplace_back("pause");
        return AR_SUCCESS;
    };
    a.ArSession_update = [](::ArSession*, ArFrame*) -> ArStatus {
        g_device->calls.emplace_back("update");
        g_device->timestamp += 33333333;
        return g_device->update_status;
    };
    a.ArSession_setDisplayGeometry = [](::ArSession*, std::int32_t r, std::int32_t w, std::int32_t h) {
        g_device->calls.push_back("display " + std::to_string(r) + " " + std::to_string(w) + "x" + std::to_string(h));
    };
    a.ArConfig_create = [](const ::ArSession*, ArConfig** out) { *out = acquire<ArConfig>("config"); };
    a.ArConfig_destroy = [](ArConfig*) { release("config"); };
    a.ArFrame_create = [](const ::ArSession*, ArFrame** out) { *out = acquire<ArFrame>("frame"); };
    a.ArFrame_destroy = [](ArFrame*) { release("frame"); };
    a.ArPose_create = [](const ::ArSession*, const float*, ArPose** out) { *out = acquire<ArPose>("pose"); };
    a.ArPose_destroy = [](ArPose*) { release("pose"); };
    a.ArLightEstimate_create = [](const ::ArSession*, ArLightEstimate** out) { *out = acquire<ArLightEstimate>("light"); };
    a.ArLightEstimate_destroy = [](ArLightEstimate*) { release("light"); };
    a.ArCameraConfigFilter_create = [](const ::ArSession*, ArCameraConfigFilter** out) { *out = acquire<ArCameraConfigFilter>("filter"); };
    a.ArCameraConfigFilter_destroy = [](ArCameraConfigFilter*) { release("filter"); };
    a.ArCameraConfigList_create = [](const ::ArSession*, ArCameraConfigList** out) { *out = acquire<ArCameraConfigList>("config list"); };
    a.ArCameraConfigList_destroy = [](ArCameraConfigList*) { release("config list"); };
    a.ArCameraConfigList_getSize = [](const ::ArSession*, const ArCameraConfigList*, std::int32_t* out) { *out = g_device->configs_per_facing; };
    a.ArCameraConfig_create = [](const ::ArSession*, ArCameraConfig** out) { *out = acquire<ArCameraConfig>("camera config"); };
    a.ArCameraConfig_destroy = [](ArCameraConfig*) { release("camera config"); };
    a.ArCameraConfig_getImageDimensions = [](const ::ArSession*, const ArCameraConfig*, std::int32_t* w, std::int32_t* h) { *w = 640, *h = 480; };
    a.ArCameraConfig_getTextureDimensions = [](const ::ArSession*, const ArCameraConfig*, std::int32_t* w, std::int32_t* h) { *w = 1920, *h = 1080; };
    a.ArCameraConfig_getFpsRange = [](const ::ArSession*, const ArCameraConfig*, std::int32_t* lo, std::int32_t* hi) { *lo = 30, *hi = 30; };
    a.ArFrame_getTimestamp = [](const ::ArSession*, const ArFrame*, std::int64_t* out) { *out = g_device->timestamp; };
    a.ArFrame_getHardwareBuffer = [](const ::ArSession*, const ArFrame*, void** out) -> ArStatus {
        *out = reinterpret_cast<void*>(g_device->buffers[g_device->next_buffer++ % g_device->buffers.size()]);
        return AR_SUCCESS;
    };
    a.ArFrame_getDisplayGeometryChanged = [](const ::ArSession*, const ArFrame*, std::int32_t* out) { *out = g_device->geometry_changed; };
    a.ArFrame_transformCoordinates2d = [](const ::ArSession*, const ArFrame*, ArCoordinates2dType, std::int32_t n, const float* in, ArCoordinates2dType, float* out) {
        ++g_device->transforms;
        for (std::int32_t i = 0; i < n; ++i) out[2 * i] = 1.0f - in[2 * i + 1], out[2 * i + 1] = in[2 * i];  // a quarter turn
    };
    a.buffer_acquire = [](void*) { ++g_device->live["buffer"]; };
    a.buffer_release = [](void*) { release("buffer"); };
    a.buffer_describe = [](const void*, std::uint32_t* w, std::uint32_t* h, std::uint32_t* f) { *w = 1920, *h = 1080, *f = 0x23; };
    a.ArFrame_acquireCamera = [](const ::ArSession*, const ArFrame*, ::ArCamera** out) { *out = acquire<::ArCamera>("camera"); };
    a.ArCamera_getTrackingState = [](const ::ArSession*, const ::ArCamera*, ArTrackingState* out) { *out = AR_TRACKING_STATE_TRACKING; };
    a.ArCamera_release = [](::ArCamera*) { release("camera"); };
    a.ArCameraIntrinsics_create = [](const ::ArSession*, ArCameraIntrinsics** out) { *out = acquire<ArCameraIntrinsics>("intrinsics"); };
    a.ArCameraIntrinsics_destroy = [](ArCameraIntrinsics*) { release("intrinsics"); };
    a.ArFrame_acquirePointCloud = [](const ::ArSession*, const ArFrame*, ArPointCloud** out) -> ArStatus {
        *out = acquire<ArPointCloud>("point cloud");
        return AR_SUCCESS;
    };
    a.ArPointCloud_release = [](ArPointCloud*) { release("point cloud"); };
    a.ArTrackableList_create = [](const ::ArSession*, ArTrackableList** out) { *out = acquire<ArTrackableList>("trackable list"); };
    a.ArTrackableList_destroy = [](ArTrackableList*) { release("trackable list"); };
    a.ArTrackableList_getSize = [](const ::ArSession*, const ArTrackableList*, std::int32_t* out) { *out = g_device->planes; };
    a.ArTrackableList_acquireItem = [](const ::ArSession*, const ArTrackableList*, std::int32_t, ArTrackable** out) {
        ++g_device->live["trackable"];
        *out = kPlane;
    };
    a.ArTrackable_getTrackingState = [](const ::ArSession*, const ArTrackable*, ArTrackingState* out) { *out = AR_TRACKING_STATE_TRACKING; };
    a.ArTrackable_release = [](ArTrackable*) { release("trackable"); };
    a.ArTrackable_getType = [](const ::ArSession*, const ArTrackable* t, ArTrackableType* out) { *out = t == kPlane ? AR_TRACKABLE_PLANE : AR_TRACKABLE_POINT; };
    a.ArHitResultList_create = [](const ::ArSession*, ArHitResultList** out) { *out = acquire<ArHitResultList>("hit list"); };
    a.ArHitResultList_destroy = [](ArHitResultList*) { release("hit list"); };
    a.ArHitResultList_getSize = [](const ::ArSession*, const ArHitResultList*, std::int32_t* out) { *out = static_cast<std::int32_t>(g_device->hits_on_plane.size()); };
    a.ArHitResultList_getItem = [](const ::ArSession*, const ArHitResultList*, std::int32_t i, ArHitResult*) { g_hit = i; };
    a.ArHitResult_create = [](const ::ArSession*, ArHitResult** out) { *out = acquire<ArHitResult>("hit"); };
    a.ArHitResult_destroy = [](ArHitResult*) { release("hit"); };
    a.ArHitResult_acquireTrackable = [](const ::ArSession*, const ArHitResult*, ArTrackable** out) {
        ++g_device->live["trackable"];
        *out = g_device->hits_on_plane[static_cast<std::size_t>(g_hit)] ? kPlane : kPoint;
    };
    a.ArPlane_isPoseInPolygon = [](const ::ArSession*, const ArPlane*, const ArPose*, std::int32_t* out) { *out = g_device->inside; };
    a.ArSession_acquireNewAnchor = [](::ArSession*, const ArPose*, ::ArAnchor** out) -> ArStatus {
        *out = acquire<::ArAnchor>("anchor");
        return AR_SUCCESS;
    };
    a.ArTrackable_acquireNewAnchor = [](::ArSession*, ArTrackable*, ArPose*, ::ArAnchor** out) -> ArStatus {
        *out = acquire<::ArAnchor>("anchor");
        return AR_SUCCESS;
    };
    a.ArAnchor_release = [](::ArAnchor*) { release("anchor"); };
    a.ArCamera_getImageIntrinsics = [](const ::ArSession*, const ::ArCamera*, ArCameraIntrinsics*) { g_device->texture_intrinsics = false; };
    a.ArCamera_getTextureIntrinsics = [](const ::ArSession*, const ::ArCamera*, ArCameraIntrinsics*) { g_device->texture_intrinsics = true; };
    a.ArCameraIntrinsics_getFocalLength = [](const ::ArSession*, const ArCameraIntrinsics*, float* fx, float* fy) {
        if (g_device->texture_intrinsics) *fx = 1500, *fy = 1503;
        else *fx = 500, *fy = 501;
    };
    a.ArCameraIntrinsics_getPrincipalPoint = [](const ::ArSession*, const ArCameraIntrinsics*, float* cx, float* cy) {
        if (g_device->texture_intrinsics) *cx = 961, *cy = 538;
        else *cx = 320, *cy = 240;
    };
    a.ArCameraIntrinsics_getImageDimensions = [](const ::ArSession*, const ArCameraIntrinsics*, std::int32_t* w, std::int32_t* h) {
        if (g_device->texture_intrinsics) *w = 1920, *h = 1080;
        else *w = g_device->stream[0], *h = g_device->stream[1];
    };
    a.ArFrame_acquireCameraImage = [](::ArSession*, ArFrame*, ArImage** out) -> ArStatus {
        g_device->calls.emplace_back("acquire image");
        if (g_device->image_status != AR_SUCCESS) return g_device->image_status;
        *out = acquire<ArImage>("image");
        return AR_SUCCESS;
    };
    a.ArImage_release = [](ArImage*) { release("image"); };
    a.ArImage_getFormat = [](const ::ArSession*, const ArImage*, ArImageFormat* out) { *out = AR_IMAGE_FORMAT_YUV_420_888; };
    a.ArImage_getWidth = [](const ::ArSession*, const ArImage*, std::int32_t* out) { *out = g_device->image_w; };
    a.ArImage_getHeight = [](const ::ArSession*, const ArImage*, std::int32_t* out) { *out = g_device->image_h; };
    a.ArImage_getNumberOfPlanes = [](const ::ArSession*, const ArImage*, std::int32_t* out) { *out = 3; };
    a.ArImage_getPlaneData = [](const ::ArSession*, const ArImage*, std::int32_t, const std::uint8_t** data, std::int32_t* length) {
        *data = g_device->y.data();
        *length = static_cast<std::int32_t>(g_device->y.size());
    };
    a.ArImage_getPlaneRowStride = [](const ::ArSession*, const ArImage*, std::int32_t, std::int32_t* out) { *out = g_device->row; };
    a.ArImage_getPlanePixelStride = [](const ::ArSession*, const ArImage*, std::int32_t, std::int32_t* out) { *out = g_device->pixel; };
    a.ArImage_getTimestamp = [](const ::ArSession*, const ArImage*, std::int64_t* out) { *out = g_device->timestamp; };
    a.ArPose_getPoseRaw = [](const ::ArSession*, const ArPose*, float* out) { std::copy(g_device->raw.begin(), g_device->raw.end(), out); };
    a.ArCamera_getDisplayOrientedPose = [](const ::ArSession*, const ::ArCamera*, ArPose*) { g_device->raw = {0, 0, 0, 1, 1, 2, 3}; };
    a.ArCamera_getPose = [](const ::ArSession*, const ::ArCamera*, ArPose*) {
        g_device->raw = {0, 0, 0.6f, 0.8f, 1, 2, 3};
        ++g_device->pose_reads;
    };
    a.ArFrame_acquireImageMetadata = [](const ::ArSession*, const ArFrame*, ArImageMetadata** out) -> ArStatus {
        if (g_device->metadata_status != AR_SUCCESS) return g_device->metadata_status;
        *out = acquire<ArImageMetadata>("metadata");
        return AR_SUCCESS;
    };
    a.ArImageMetadata_release = [](ArImageMetadata*) { release("metadata"); };
    a.ArImageMetadata_getConstEntry = [](const ::ArSession*, const ArImageMetadata*, std::uint32_t tag, ArImageMetadata_const_entry* e) -> ArStatus {
        static std::int64_t value = 0;
        static const std::uint8_t af = 4;
        static const float diopters = 0.5f;
        if (tag == ac::kTagAfMode) {
            *e = {};
            e->tag = tag;
            e->type = ac::kMetadataByte;
            e->count = 1;
            e->data.u8 = &af;
            return AR_SUCCESS;
        }
        if (tag == ac::kTagFocusDistance) {
            *e = {};
            e->tag = tag;
            e->type = ac::kMetadataFloat;
            e->count = 1;
            e->data.f = &diopters;
            return AR_SUCCESS;
        }
        if (tag == ac::kTagExposureTime) value = g_device->exposure;
        else if (tag == ac::kTagRollingShutterSkew) value = g_device->skew;
        else return AR_ERROR_METADATA_NOT_FOUND;
        e->tag = tag;
        e->type = ac::kMetadataInt64;
        e->count = 1;
        e->data.i64 = &value;
        return AR_SUCCESS;
    };
    return a;
}

class StandInShell final : public ac::Shell {
public:
    int permission = 1;
    std::array<std::int32_t, 3> shown{0, 1080, 2400};
    bool java(void*& env, void*& activity, std::string&) override {
        env = &env_;
        activity = &activity_;
        return true;
    }
    int camera_permission() override { return permission; }
    bool display(std::array<std::int32_t, 3>& out) override {
        out = shown;
        return true;
    }

private:
    int env_ = 0, activity_ = 0;
};

bool none_live(const Device& d) {
    for (const auto& [kind, n] : d.live)
        if (n != 0) return false;
    return true;
}

std::vector<std::string> only(const std::vector<std::string>& calls, std::string_view prefix) {
    std::vector<std::string> out;
    for (const std::string& c : calls)
        if (c.starts_with(prefix)) out.push_back(c);
    return out;
}

const ac::Api* g_api = nullptr;
ac::Shell* g_shell = nullptr;
std::unique_ptr<ar::Backend> stand_in_backend() { return ac::make_session(*g_api, *g_shell); }

ar::SessionConfig config() {
    ar::SessionConfig c;
    c.backend = ar::BackendKind::ArCore;
    c.plane_detection = true;
    return c;
}

}  // namespace

// Acceptance: the session pauses inside the activity's pause (before any further update) and resumes at the first update after its
// resume; a closed backend hears no suspension.
JAGE_TEST(arcore, the_session_pauses_with_the_activity_and_resumes_at_the_next_update) {
    Device d;
    g_device = &d;
    StandInShell shell;
    const ac::Api api = stand_in();
    backend::set_application_suspended(false);
    {
        std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
        ar::Frame f;
        JAGE_CHECK(b->configure(config()) == ar::Status::Ok && b->resume() == ar::Status::Ok);
        JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.new_image);
        f.index = 1;
        backend::set_application_suspended(true);
        JAGE_CHECK(d.calls.back() == "pause");
        JAGE_CHECK(b->update(0, f) == ar::Status::Ok && !f.new_image && f.tracking == ar::TrackingState::Paused);
        backend::set_application_suspended(false);
        JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.new_image);
        JAGE_CHECK(b->pause() == ar::Status::Ok && b->update(0, f) == ar::Status::Ok && !f.new_image);
        const std::vector<std::string> want{"resume", "update", "pause", "resume", "update", "pause"};
        std::vector<std::string> life;
        for (const std::string& c : d.calls)
            if (c == "resume" || c == "update" || c == "pause") life.push_back(c);
        JAGE_CHECK(life == want);
    }
    const std::size_t seen = d.calls.size();
    backend::set_application_suspended(true);
    backend::set_application_suspended(false);
    JAGE_CHECK(d.calls.size() == seen && none_live(d));
    g_device = nullptr;
}

// Acceptance: an install is requested once with user_requested 1, asked again with 0 only after the activity paused and resumed, a
// declined one is Unsupported and the next open starts over.
JAGE_TEST(arcore, the_install_is_asked_again_only_after_a_pause_and_a_resume) {
    Device d;
    g_device = &d;
    StandInShell shell;
    const ac::Api api = stand_in();
    backend::set_application_suspended(false);
    d.availability = AR_AVAILABILITY_SUPPORTED_NOT_INSTALLED;
    d.installs = {AR_INSTALL_STATUS_INSTALL_REQUESTED, AR_INSTALL_STATUS_INSTALLED};
    {
        std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
        JAGE_CHECK(b->configure(config()) == ar::Status::Pending && shell.install_requested);
        JAGE_CHECK(b->configure(config()) == ar::Status::Pending);
        backend::set_application_suspended(true);
        JAGE_CHECK(b->configure(config()) == ar::Status::Pending);
        JAGE_CHECK((only(d.calls, "install") == std::vector<std::string>{"install 1"}));
        backend::set_application_suspended(false);
        JAGE_CHECK(b->configure(config()) == ar::Status::Ok && !shell.install_requested);
        JAGE_CHECK((only(d.calls, "install") == std::vector<std::string>{"install 1", "install 0"}));
    }
    d.calls.clear();
    d.installs = {AR_INSTALL_STATUS_INSTALL_REQUESTED};
    std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
    JAGE_CHECK(b->configure(config()) == ar::Status::Pending);
    backend::set_application_suspended(true);
    backend::set_application_suspended(false);
    d.install_status = AR_UNAVAILABLE_USER_DECLINED_INSTALLATION;
    JAGE_CHECK(b->configure(config()) == ar::Status::Unsupported && !shell.install_requested);
    d.install_status = AR_SUCCESS;
    d.installs = {AR_INSTALL_STATUS_INSTALL_REQUESTED};
    JAGE_CHECK(b->configure(config()) == ar::Status::Pending);
    JAGE_CHECK((only(d.calls, "install") == std::vector<std::string>{"install 1", "install 0", "install 1"}));
    b.reset();
    JAGE_CHECK(none_live(d));
    g_device = nullptr;
}

// Acceptance: every object the backend acquires goes back: a failed configure at once, a configure again keeps one session's worth,
// point hits at once and plane hits beyond the one held plane, and the rest at close; a camera that drops leaves no stale buffer.
JAGE_TEST(arcore, every_acquired_object_returns_on_the_error_paths) {
    Device d;
    g_device = &d;
    StandInShell shell;
    const ac::Api api = stand_in();
    backend::set_application_suspended(false);
    std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
    d.configure_status = AR_ERROR_UNSUPPORTED_CONFIGURATION;
    JAGE_CHECK(b->configure(config()) == ar::Status::Unsupported && none_live(d));
    d.configure_status = AR_SUCCESS;
    JAGE_CHECK(b->configure(config()) == ar::Status::Ok);
    const std::map<std::string, int> one = d.live;
    JAGE_CHECK(b->configure(config()) == ar::Status::Ok && d.live == one && one.at("camera config") == 2);
    d.planes = 1;
    ar::Frame f;
    JAGE_CHECK(b->resume() == ar::Status::Ok && b->update(0, f) == ar::Status::Ok && f.tracking == ar::TrackingState::Tracking && b->planes().size() == 1);
    JAGE_CHECK(d.live["trackable"] == 1 && d.live["camera"] == 0 && d.live["point cloud"] == 0);
    d.hits_on_plane = {false, true, false};
    std::vector<ar::Hit> hits;
    JAGE_CHECK(b->hit_test(f, {10, 10}, hits) == ar::Status::Ok && hits.size() == 3 && d.live["trackable"] == 1 && d.live["hit"] == 0 && d.live["hit list"] == 0);
    JAGE_CHECK(hits[0].kind == ar::HitKind::Point && hits[0].trackable == 0 && hits[1].kind == ar::HitKind::Plane && hits[1].trackable == b->planes()[0].id);
    d.inside = 0;
    JAGE_CHECK(b->hit_test(f, {10, 10}, hits) == ar::Status::Ok && hits.size() == 2 && d.live["trackable"] == 1);
    std::uint64_t anchor = 0;
    JAGE_CHECK(b->create_anchor({}, b->planes()[0].id, anchor) == ar::Status::Ok && d.live["anchor"] == 1);
    ar::PlatformImage image;
    JAGE_CHECK(b->camera_texture(image) == ar::Status::Ok && image.handle == reinterpret_cast<void*>(std::uintptr_t{0x30}));
    d.update_status = AR_ERROR_CAMERA_NOT_AVAILABLE;
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.failure == ar::TrackingFailure::CameraUnavailable && b->camera_texture(image) == ar::Status::NotFound);
    b.reset();
    JAGE_CHECK(none_live(d));
    g_device = nullptr;
}

// Acceptance: without set_display the geometry follows the shell's display, so a rotation reaches ARCore before the next frame, once
// per change; set_display takes over from the shell.
JAGE_TEST(arcore, the_display_geometry_follows_a_rotation) {
    Device d;
    g_device = &d;
    StandInShell shell;
    const ac::Api api = stand_in();
    backend::set_application_suspended(false);
    std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
    ar::Frame f;
    JAGE_CHECK(b->configure(config()) == ar::Status::Ok && b->resume() == ar::Status::Ok);
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && b->update(0, f) == ar::Status::Ok && f.view_width == 1080 && f.view_height == 2400);
    shell.shown = {1, 2400, 1080};
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.view_width == 2400 && f.view_height == 1080 && b->display_rotation() == 1);
    b->set_display(3, 2400, 1080);
    shell.shown = {0, 1080, 2400};
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && b->display_rotation() == 3);
    JAGE_CHECK((only(d.calls, "display") == std::vector<std::string>{"display 0 1080x2400", "display 1 2400x1080", "display 3 2400x1080"}));
    const std::size_t at = d.calls.size();
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && only(std::vector<std::string>(d.calls.begin() + static_cast<std::ptrdiff_t>(at), d.calls.end()), "display").empty());
    b.reset();
    g_device = nullptr;
}

// Acceptance: the CPU image is the frame's Y plane in place (size, row stride, timestamp, the intrinsics of its size), held for one
// update and released at the next, at a pause and at close; a frame whose image is not yet available, exhausted or malformed has none.
JAGE_TEST(arcore, the_cpu_image_is_held_for_one_frame_and_released_on_every_path) {
    Device d;
    g_device = &d;
    d.y.assign(static_cast<std::size_t>(d.row) * 479 + 640, 255);
    for (std::size_t r = 0; r < 480; ++r)
        for (std::size_t x = 0; x < 640; ++x) d.y[r * 704 + x] = static_cast<std::uint8_t>(r % 200);
    StandInShell shell;
    const ac::Api api = stand_in();
    backend::set_application_suspended(false);
    std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
    ar::Frame f;
    ar::ImageView image;
    JAGE_CHECK(b->configure(config()) == ar::Status::Ok && b->camera_image(image) == ar::Status::NotFound);
    JAGE_CHECK(b->resume() == ar::Status::Ok && b->update(0, f) == ar::Status::Ok && f.new_image && b->camera_image(image) == ar::Status::Ok);
    JAGE_CHECK(image.width == 640 && image.height == 480 && image.row_stride == 704 && image.luminance.data() == d.y.data() && image.luminance.size() == d.y.size());
    JAGE_CHECK(image.timestamp_ns == f.timestamp_ns && image.intrinsics == (ar::Intrinsics{500, 501, 320, 240, 640, 480}) && f.intrinsics == image.intrinsics);
    std::vector<std::uint8_t> packed(640u * 480u);
    JAGE_CHECK(ar::pack_luminance(image, packed) && packed[639] == 0 && packed[640] == 1 && packed.back() == 479 % 200);
    double want = 0;
    for (std::size_t r = 0; r < 480; ++r) want += static_cast<double>(r % 200) * 640;
    JAGE_CHECK(ar::luminance_mean(image) == want / (640.0 * 480.0) && d.live["image"] == 1);
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && b->camera_image(image) == ar::Status::Ok && d.live["image"] == 1);
    for (const ArStatus st : {AR_ERROR_NOT_YET_AVAILABLE, AR_ERROR_RESOURCE_EXHAUSTED, AR_ERROR_DEADLINE_EXCEEDED}) {
        d.image_status = st;
        JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.new_image && b->camera_image(image) == ar::Status::NotFound && d.live["image"] == 0);
    }
    d.image_status = AR_SUCCESS;
    d.stream = {1280, 960};
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && b->camera_image(image) == ar::Status::Ok && image.intrinsics == (ar::Intrinsics{250, 250.5f, 160, 120, 640, 480}));
    JAGE_CHECK(f.intrinsics == image.intrinsics);
    ar::ImageView info;
    std::vector<std::uint8_t> copy(640u * 480u - 1);
    JAGE_CHECK(b->copy_camera_image(copy, info) == ar::Status::InvalidArgument && info.width == 640 && info.row_stride == 704 && info.luminance.empty());
    copy.resize(640u * 480u);
    JAGE_CHECK(b->copy_camera_image(copy, info) == ar::Status::Ok && copy == packed && info.intrinsics == image.intrinsics);
    // an update that fails or finds the camera gone keeps no image, and neither does a camera change
    d.update_status = AR_ERROR_CAMERA_NOT_AVAILABLE;
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && !f.new_image && b->camera_image(image) == ar::Status::NotFound && d.live["image"] == 0);
    d.update_status = AR_SUCCESS;
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && d.live["image"] == 1);
    d.update_status = AR_ERROR_FATAL;
    JAGE_CHECK(b->update(0, f) == ar::Status::Unsupported && d.live["image"] == 0);
    d.update_status = AR_SUCCESS;
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && d.live["image"] == 1);
    JAGE_CHECK(b->set_camera(b->camera_configs()[0]) == ar::Status::Ok && d.live["image"] == 0 && b->camera_image(image) == ar::Status::NotFound);
    d.pixel = 2;
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && b->camera_image(image) == ar::Status::NotFound && d.live["image"] == 0);
    d.pixel = 1;
    d.row = 600;
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && b->camera_image(image) == ar::Status::NotFound && d.live["image"] == 0);
    d.row = 704;
    JAGE_CHECK(b->update(0, f) == ar::Status::Ok && d.live["image"] == 1 && b->pause() == ar::Status::Ok && d.live["image"] == 0);
    JAGE_CHECK(b->camera_image(image) == ar::Status::NotFound);
    JAGE_CHECK(b->resume() == ar::Status::Ok && b->update(0, f) == ar::Status::Ok && d.live["image"] == 1);
    b.reset();
    JAGE_CHECK(none_live(d));
    // a session without the CPU image never acquires one
    d.calls.clear();
    ar::SessionConfig without = config();
    without.cpu_image = false;
    b = ac::make_session(api, shell);
    JAGE_CHECK(b->configure(without) == ar::Status::Ok && b->resume() == ar::Status::Ok && b->update(0, f) == ar::Status::Ok && f.new_image);
    JAGE_CHECK(b->camera_image(image) == ar::Status::Unsupported && only(d.calls, "acquire image").empty());
    b.reset();
    JAGE_CHECK(none_live(d));
    g_device = nullptr;
}

// Acceptance: each hardware buffer ARCore cycles through is acquired once and released when the camera stops, changes or the session
// closes; the view's texture coordinates are asked only when the display geometry changed.
JAGE_TEST(arcore, hardware_buffers_are_held_once_each_and_released_at_pause_camera_change_and_close) {
    Device d;
    g_device = &d;
    d.buffers = {0x100, 0x200, 0x300};
    StandInShell shell;
    const ac::Api api = stand_in();
    backend::set_application_suspended(false);
    std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
    ar::Frame f;
    JAGE_CHECK(b->configure(config()) == ar::Status::Ok && b->resume() == ar::Status::Ok);
    for (int i = 0; i < 7; ++i) JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.new_image);
    d.geometry_changed = 0;
    for (int i = 0; i < 2; ++i) JAGE_CHECK(b->update(0, f) == ar::Status::Ok);
    ar::BufferStats st = b->buffer_stats();
    JAGE_CHECK(d.live["buffer"] == 3 && st.acquired == 3 && st.released == 0 && st.held == 3 && st.epoch == 0 && d.transforms == 7);
    JAGE_CHECK(f.background.valid && f.background.width == 1920 && f.background.height == 1080 && f.background.format == 0x23 && f.background.buffer == 3);
    // the background's intrinsics are the texture's, read beside the CPU image's
    JAGE_CHECK((f.texture_intrinsics == ar::Intrinsics{1500, 1503, 961, 538, 1920, 1080}) && f.intrinsics.fx == 500 && f.intrinsics.width == 640);
    const auto at = [&](int i, float x, float y) { return f.background.uv[i].x == x && f.background.uv[i].y == y; };
    JAGE_CHECK(at(0, 1, 0) && at(1, 1, 1) && at(2, 0, 0) && at(3, 0, 1));
    ar::PlatformImage image;
    JAGE_CHECK(b->camera_texture(image) == ar::Status::Ok && image.handle == reinterpret_cast<void*>(std::uintptr_t{0x300}) && image.buffer == 3 && image.width == 1920);
    JAGE_CHECK(b->pause() == ar::Status::Ok && d.live["buffer"] == 0 && b->buffer_stats().epoch == 1 && b->camera_texture(image) != ar::Status::Ok);
    JAGE_CHECK(b->resume() == ar::Status::Ok && b->update(0, f) == ar::Status::Ok && d.live["buffer"] == 1 && f.background.epoch == 1 && d.transforms == 8);
    JAGE_CHECK(b->pause() == ar::Status::Ok && b->set_camera(b->camera_configs()[0]) == ar::Status::Ok && b->resume() == ar::Status::Ok && b->update(0, f) == ar::Status::Ok);
    JAGE_CHECK(d.live["buffer"] == 1 && b->buffer_stats().epoch == 2);
    b.reset();
    JAGE_CHECK(d.live["buffer"] == 0 && none_live(d));
}

// Acceptance: while a capture runs the backend reads the physical pose (only while the camera tracks) beside the display-oriented one, and the
// image's exposure and rolling shutter skew from its metadata, which goes back at once; metadata ARCore has not yet is left out.
JAGE_TEST(arcore, the_sensor_data_is_the_physical_pose_and_the_images_exposure_and_skew) {
    Device d;
    g_device = &d;
    StandInShell shell;
    const ac::Api api = stand_in();
    backend::set_application_suspended(false);
    {
        std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
        ar::Frame f;
        JAGE_CHECK(b->configure(config()) == ar::Status::Ok && b->resume() == ar::Status::Ok);
        JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.new_image && f.tracking == ar::TrackingState::Tracking);
        b->read_sensor(f);
        JAGE_CHECK((f.sensor.present & ar::kSensorPose) == 0 && f.camera.rotation.w == 1);
        b->set_sensor_reads(true);
        JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.new_image);
        b->read_sensor(f);
        JAGE_CHECK(f.sensor.present == (ar::kSensorPose | ar::kSensorExposure | ar::kSensorSkew));
        JAGE_CHECK(f.sensor.physical.rotation.z == 0.6f && f.sensor.physical.rotation.w == 0.8f && f.sensor.physical.position.y == 2 && f.camera.rotation.w == 1);
        JAGE_CHECK(f.sensor.exposure_ns == 8333333 && f.sensor.rolling_shutter_skew_ns == 21000000 && d.live["metadata"] == 0);
        // a capture's frame thread only acquires the metadata; the writer reads its entries later, or drops it unread
        void* token = nullptr;
        b->read_sensor_deferred(f, token);
        JAGE_CHECK(token != nullptr && d.live["metadata"] == 1 && f.sensor.present == ar::kSensorPose && f.sensor.exposure_ns == 0);
        ar::CameraSensor late = f.sensor;
        b->resolve_sensor(token, &late);
        JAGE_CHECK(late.present == (ar::kSensorPose | ar::kSensorExposure | ar::kSensorSkew) && late.exposure_ns == 8333333 && d.live["metadata"] == 0);
        b->read_sensor_deferred(f, token);
        b->resolve_sensor(token, nullptr);
        JAGE_CHECK(d.live["metadata"] == 0);
        // the next update invalidates ARCore's metadata, so the backend reads it first; the values wait for the writer by their token
        b->read_sensor_deferred(f, token);
        d.exposure = 4000000;
        JAGE_CHECK(d.live["metadata"] == 1 && b->update(0, f) == ar::Status::Ok && d.live["metadata"] == 0);
        void* next = nullptr;
        b->read_sensor_deferred(f, next);
        b->service_sensor();
        JAGE_CHECK(d.live["metadata"] == 0);
        ar::CameraSensor first, second;
        b->resolve_sensor(token, &first);
        b->resolve_sensor(next, &second);
        JAGE_CHECK(first.exposure_ns == 4000000 && second.exposure_ns == 4000000 && (first.present & ar::kSensorSkew) != 0);
        d.metadata_status = AR_ERROR_NOT_YET_AVAILABLE;
        JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.new_image);
        b->read_sensor(f);
        JAGE_CHECK(f.sensor.present == ar::kSensorPose && f.sensor.exposure_ns == 0);
        d.metadata_status = AR_SUCCESS;
        f.tracking = ar::TrackingState::Paused;
        b->read_sensor(f);
        JAGE_CHECK(f.sensor.present == (ar::kSensorExposure | ar::kSensorSkew) && f.sensor.physical == ar::Pose{});
    }
    JAGE_CHECK(none_live(d));
}

// A frame read at once while a full ring of frames waits for the writer leaves their values alone.
JAGE_TEST(arcore, a_frame_read_at_once_keeps_the_values_of_the_frames_waiting_for_the_writer) {
    Device d;
    g_device = &d;
    StandInShell shell;
    const ac::Api api = stand_in();
    backend::set_application_suspended(false);
    {
        std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
        ar::Frame f;
        JAGE_CHECK(b->configure(config()) == ar::Status::Ok && b->resume() == ar::Status::Ok);
        b->set_sensor_reads(true);
        JAGE_CHECK(b->update(0, f) == ar::Status::Ok && f.new_image);
        d.exposure = 4000000;
        void* token = nullptr;
        b->read_sensor_deferred(f, token);
        b->service_sensor();
        d.exposure = 7000000;
        for (int i = 0; i < 1100; ++i) b->read_sensor(f);
        JAGE_CHECK(f.sensor.exposure_ns == 7000000 && d.live["metadata"] == 0);
        ar::CameraSensor waiting;
        b->resolve_sensor(token, &waiting);
        JAGE_CHECK((waiting.present & ar::kSensorExposure) != 0 && waiting.exposure_ns == 4000000);
    }
    JAGE_CHECK(none_live(d));
    g_device = nullptr;
}

// A capture whose file cannot be written at the first frame ends, and the backend stops reading the sensor data it read for it.
JAGE_TEST(arcore, a_capture_whose_file_cannot_be_written_stops_the_sensor_reads) {
    Device d;
    g_device = &d;
    StandInShell shell;
    const ac::Api api = stand_in();
    g_api = &api;
    g_shell = &shell;
    backend::set_application_suspended(false);
    ar::register_backend(ar::BackendKind::ArCore, &stand_in_backend);
    const jage::test::TempDir path_tmp_1("arcore-capture-refused.jagear", false);
    const std::string& path = path_tmp_1.path();
    {
        ar::Session s;
        JAGE_CHECK(s.open(config()) == ar::Status::Ok && s.resume() == ar::Status::Ok);
        JAGE_CHECK(s.start_capture(path) == ar::Status::Ok);
        JAGE_CHECK(jage::platform::remove_file(path) && jage::platform::create_directories(path));
        std::int64_t clock = 0;
        JAGE_CHECK(s.update(clock += 16666666) == ar::Status::Ok && s.frame().new_image && !s.capturing());
        const int before = d.pose_reads;
        for (int i = 0; i < 4; ++i) JAGE_CHECK(s.update(clock += 16666666) == ar::Status::Ok);
        JAGE_CHECK(d.pose_reads == before && (s.frame().sensor.present & ar::kSensorPose) == 0);
    }
    ar::register_backend(ar::BackendKind::ArCore, nullptr);
    (void)jage::platform::remove_directory(path);
    JAGE_CHECK(none_live(d));
    g_device = nullptr;
}

// Acceptance: the session's focus mode reaches ARCore's config at the open and on a change, a refused change keeps the
// mode before it, every listed config says whether ARCore stabilises with it, and the frame's metadata names the focus in use.
JAGE_TEST(arcore, the_focus_mode_is_configured_and_each_config_says_whether_it_stabilises) {
    Device d;
    d.configs_per_facing = 2;
    d.stabilizing_configs = 1;
    g_device = &d;
    StandInShell shell;
    const ac::Api api = stand_in();
    backend::set_application_suspended(false);
    {
        std::unique_ptr<ar::Backend> b = ac::make_session(api, shell);
        ar::SessionConfig c = config();
        c.focus = ar::FocusMode::Fixed;
        d.focus = AR_FOCUS_MODE_AUTO;
        JAGE_CHECK(b->configure(c) == ar::Status::Ok && d.focus == AR_FOCUS_MODE_FIXED);
        const std::vector<ar::CameraConfig> configs = b->camera_configs();
        JAGE_CHECK(configs.size() == 4 && configs[0].stabilization && !configs[1].stabilization && configs[2].stabilization && !configs[3].stabilization);
        JAGE_CHECK(b->camera_focus().valid == false);
        JAGE_CHECK(b->set_focus(ar::FocusMode::Auto) == ar::Status::Ok && d.focus == AR_FOCUS_MODE_AUTO);
        d.configure_status = AR_ERROR_UNSUPPORTED_CONFIGURATION;
        JAGE_CHECK(b->set_focus(ar::FocusMode::Fixed) != ar::Status::Ok && d.focus == AR_FOCUS_MODE_AUTO);
        d.configure_status = AR_SUCCESS;
        ar::Frame f;
        JAGE_CHECK(b->set_camera(configs[0]) == ar::Status::Ok && b->resume() == ar::Status::Ok && b->update(0, f) == ar::Status::Ok && f.new_image);
        const ar::CameraFocus focus = b->camera_focus();
        JAGE_CHECK(focus.valid && focus.autofocus == 4 && focus.diopters == 0.5f && d.live["metadata"] == 0);
        JAGE_CHECK(b->set_max_exposure_ns(0) == ar::Status::Ok && b->set_max_exposure_ns(4000000) == ar::Status::Unsupported && !b->camera_exposure().cap_supported);
    }
    JAGE_CHECK(none_live(d));
}
