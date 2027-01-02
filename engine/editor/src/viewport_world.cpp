// The scene view: the edited scene through the engine's renderer, the id pass, the display pass, picking and the view commands.
#include "jage/renderer/camera_depth.hpp"
#include "view_sources.hpp"
#include "held_prefabs.hpp"
#include "rewind_desk.hpp"
#include "jage/editor/edit_systems.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/editor/volume_editor.hpp"

#include "vfx_graph_preview.hpp"
#include "id_pass.hpp"
#include "why_frame.hpp"
#include <algorithm>
#include <unordered_set>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <array>
#include <optional>
#include <set>
#include <utility>

#include "jage/animation/clip.hpp"
#include "jage/animation/pose.hpp"
#include "jage/animation/skeleton.hpp"
#include "jage/animation/system.hpp"
#include "jage/scripting/animation_view.hpp"
#include "jage/scripting/presentation.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/csg/render.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/csg.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/editor/scene_gizmos.hpp"
#include "gizmo_batches.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/player/derive_ahead.hpp"
#include "jage/player/player.hpp"
#include "jage/player/start_shaders.hpp"
#include "jage/player/world_start.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/impostors_beside.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/tool_textures.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/flipbook.hpp"
#include "jage/renderer/sprite_assets.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/ui/world.hpp"
#include "jage/ui/world_panels.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/camera2d.hpp"
#include "jage/water/water.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/shaders/compiler.hpp"
#include "placed_instances.hpp"
#include "object_brush.hpp"
#include "scene_2d_overlay.hpp"
#include "scene_tool.hpp"
#include "view_tools.hpp"
#include "sequence_preview.hpp"
#include "streamed_world.hpp"
#include "terrain_tool.hpp"
#include "tile_palette.hpp"

namespace jage::editor {
namespace {
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kStateKey = "editor.viewport";
constexpr float kNear = 0.05f, kFar = 5000.0f;
constexpr std::uint32_t kCutFrames = 4;  // the first metering after a cut is read by then
constexpr double kExposureFrameSeconds = 0.1;  // a frame's most time for the exposure: the one after a rest carries the wait
constexpr std::int64_t kFramePeriodNs = 16'666'667;                  // of a view somebody works in: what it leaves goes to the uploads
constexpr std::int64_t kLookRestNs = 2'000'000'000;  // the chunks around a client's camera stay this long for its next picture
constexpr std::int64_t kAwaitSettleNs = 30'000'000'000;               // render_now waits this long at most for awaited assets

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
Value num(double v) { return Value(v); }
Value num(float v) { return Value(static_cast<double>(v)); }

std::string viewport_shader(const char* file) {
    const std::string& folder = shaders::editor_shader_directory();
    if (folder.empty()) return {};
    const std::string path = platform::join(folder, file);
    return platform::exists(path) ? path : std::string{};
}

class IdFeature final : public renderer::RendererFeature {
public:
    explicit IdFeature(SceneView& view) : view_(view) {}
    [[nodiscard]] std::string_view name() const noexcept override { return "editor-viewport-ids"; }
    [[nodiscard]] renderer::RenderPassEvent event() const noexcept override { return renderer::RenderPassEvent::AfterRendering; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return view_.draws_terrain(); }
    [[nodiscard]] bool writes_camera_color() const noexcept override { return false; }
    void record(renderer::FeatureFrame& frame) override { view_.record_ids(frame); }
private:
    SceneView& view_;
};

struct IdPush { float view_projection[16]; std::uint32_t base, record_step, selected, mask, texture, sampler, array; float base_alpha; std::uint32_t ground; float ground_scale[2]; float ortho_near, ortho_span; std::uint32_t first_slot, pad[2]; };
static_assert(sizeof(IdPush) == 128, "IdPush matches viewport_ids.slang");
struct DisplayParams {
    float inverse_view_projection[16];  // camera-relative: ndc to a direction from the eye
    float camera[4];                    // position, grid fade distance
    float forward[4];                   // view direction, 1 when the id pass drew the mask and its depth
    float outline[4];                   // colour, width in pixels, 0 for none
    float grid[4];                      // minor alpha, major alpha, 1 to draw, pixels per point
    float size[4];                      // width, height, 1 / width, 1 / height
    float cells[4];                     // fine and coarse cells in metres, plane (0=XZ, 1=XY, 2=YZ), ortho_size (0 in perspective)
    float ground[4];                    // the frame's linear depth: its scale of the view's pixels in x and y, 1 when the display reads it
    float right[4];                     // camera right axis
    float up[4];                        // camera up axis
    float grid_color[4];                // grid ink RGB
};

r::BindingKind kind_of(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}
}  // namespace

// ---- camera math ---------------------------------------------------------------------------

std::span<const DrawModeInfo> scene_draw_modes() noexcept {
    static constexpr DrawModeInfo kModes[] = {
        {"shaded", "Shaded", "Shading", 0u, true},
        {"wireframe", "Wireframe", "Shading", renderer::kWireframeDebugView, false},
        {"shaded-wireframe", "Shaded Wireframe", "Shading", renderer::kShadedWireframeDebugView, true},
        {"unlit", "Unlit", "Shading", renderer::kUnlitDebugView, false},
        {"lighting", "Lighting", "Shading", renderer::kLightingDebugView, true},
        {"overdraw", "Overdraw", "Shading", renderer::kOverdrawDebugView, false},
        {"normals", "Normals", "Debug", 2u, false},
        {"roughness", "Roughness", "Debug", renderer::kRoughnessDebugView, false},
        {"metallic", "Metallic", "Debug", renderer::kMetallicDebugView, false},
        {"ao", "Ambient Occlusion", "Debug", 9u, false},
        {"motion", "Motion", "Debug", renderer::kMotionDebugView, false},
        {"lod", "LOD Level", "Debug", renderer::kLodDebugView, false},
        {"mip", "Mip Level", "Debug", renderer::kMipDebugView, false},
        {"texel-density", "Texel Density", "Debug", renderer::kTexelDensityDebugView, false},
        {"shadow-cascades", "Shadow Cascades", "Debug", renderer::kShadowCascadesDebugView, false},
        {"cells", "Cells and Portals", "Debug", renderer::kPortalsDebugView, true},
    };
    return kModes;
}

const DrawModeInfo* find_scene_draw_mode(std::string_view id) noexcept {
    for (const DrawModeInfo& m : scene_draw_modes()) if (m.id == id) return &m;
    return nullptr;
}

std::string mode_preparing_note(std::string_view mode, std::size_t left) {
    const DrawModeInfo* info = find_scene_draw_mode(mode);
    return left == 0 ? std::string() : "Preparing " + std::string(info != nullptr ? info->title : mode) + ", " + std::to_string(left) + " left";
}

bool SceneView::set_draw_mode(std::string_view mode) {
    if (mode.empty()) {
        if (!draw_mode_.empty()) { draw_mode_.clear(); redraw(); }
        return true;
    }
    const DrawModeInfo* info = find_scene_draw_mode(mode);
    if (info == nullptr) return false;
    if (draw_mode_ != info->id) { draw_mode_ = std::string(info->id); redraw(); }
    return true;
}

float fly_speed_after(float speed, float notches) noexcept { return std::clamp(speed * std::pow(kFlyNotch, notches), kFlyMin, kFlyMax); }

float flown_metres(float held) noexcept {
    const float rise = std::clamp(held - kFlyEven, 0.0f, kFlyRise);
    const float even = held < kFlyRamp ? held * held / (2 * kFlyRamp) : held - kFlyRamp / 2;
    return even + (kFlyBoost - 1) * (rise * rise / (2 * kFlyRise) + std::max(0.0f, held - kFlyEven - kFlyRise));
}

// A tenth of the drawn scene a second; what is larger than 500 m is a sky or a sea, no measure of it.
void fit_fly_speed(Session& s) {
    if (s.fly_speed_set) return;
    SceneView& view = scene_view(s);
    if (view.streamed() != nullptr) { s.fly_speed = kFlyWorld; return; }
    float lo[2] = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max()}, hi[2] = {std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};
    if (const renderer::Renderer* r = view.renderer(); r != nullptr)
        for (const renderer::GpuInstance& i : r->instances()) {
            if (!(i.bounds_min[0] <= i.bounds_max[0]) || i.bounds_max[0] - i.bounds_min[0] > 500 || i.bounds_max[2] - i.bounds_min[2] > 500) continue;
            for (int c = 0; c < 2; ++c) { lo[c] = std::min(lo[c], i.bounds_min[c * 2]); hi[c] = std::max(hi[c], i.bounds_max[c * 2]); }
        }
    s.fly_speed = lo[0] <= hi[0] ? std::clamp(std::max(hi[0] - lo[0], hi[1] - lo[1]) / 10, kFlyRoom, kFlyWorld) : kFlyRoom;
}

std::string fly_speed_text(float speed) {
    char text[32];
    std::snprintf(text, sizeof text, speed < 10 ? "%.2f m/s" : speed < 100 ? "%.1f m/s" : "%.0f m/s", static_cast<double>(speed));
    return text;
}

void camera_axes(const Camera& c, float right[3], float up[3], float forward[3]) noexcept {
    const float cy = std::cos(c.yaw), sy = std::sin(c.yaw), cp = std::cos(c.pitch), sp = std::sin(c.pitch);
    right[0] = cy; right[1] = 0; right[2] = sy;
    forward[0] = sy * cp; forward[1] = sp; forward[2] = -cy * cp;
    up[0] = -sy * sp; up[1] = cp; up[2] = cy * sp;
}

constexpr float kPi = 3.14159265f;
constexpr float kHalfPi = 1.57079633f;
constexpr float kOrthoMin = 0.05f, kOrthoMax = 5000.0f;

float ortho_pullback(const Camera& c) noexcept {
    return c.orthographic ? std::max(50.0f, c.ortho_size * 4.0f) : 0.0f;
}

void camera_render_eye(const Camera& c, float eye[3]) noexcept {
    const float pull = ortho_pullback(c);
    if (pull <= 0.0f) { eye[0] = c.x; eye[1] = c.y; eye[2] = c.z; return; }
    float rt[3], up[3], fw[3];
    camera_axes(c, rt, up, fw);
    eye[0] = c.x - fw[0] * pull; eye[1] = c.y - fw[1] * pull; eye[2] = c.z - fw[2] * pull;
}

ViewAxis camera_axis(const Camera& c) noexcept {
    float rt[3], up[3], fw[3];
    camera_axes(c, rt, up, fw);
    if (fw[2] < -0.999f) return ViewAxis::Front;
    if (fw[2] > 0.999f) return ViewAxis::Back;
    if (fw[0] < -0.999f) return ViewAxis::Right;
    if (fw[0] > 0.999f) return ViewAxis::Left;
    if (fw[1] < -0.999f) return ViewAxis::Top;
    if (fw[1] > 0.999f) return ViewAxis::Bottom;
    return ViewAxis::Free;
}

int camera_grid_plane(const Camera& c) noexcept {
    if (!c.orthographic) return 0;
    const ViewAxis ax = camera_axis(c);
    if (ax == ViewAxis::Front || ax == ViewAxis::Back) return 1;
    if (ax == ViewAxis::Right || ax == ViewAxis::Left) return 2;
    return 0;
}

void set_camera_orthographic(Camera& c, bool ortho) noexcept {
    if (c.orthographic == ortho) return;
    const float tan_half = std::tan(c.fov * kPi / 360.0f);
    if (ortho) {
        c.ortho_size = std::clamp(c.focus * tan_half, kOrthoMin, kOrthoMax);
        c.orthographic = true;
    } else {
        float rt[3], up[3], fw[3];
        camera_axes(c, rt, up, fw);
        const float pivot[3] = {c.x + fw[0] * c.focus, c.y + fw[1] * c.focus, c.z + fw[2] * c.focus};
        const float dist = std::max(0.05f, c.ortho_size / std::max(1e-4f, tan_half));
        c.x = pivot[0] - fw[0] * dist; c.y = pivot[1] - fw[1] * dist; c.z = pivot[2] - fw[2] * dist;
        c.focus = dist;
        c.orthographic = false;
    }
}

void set_camera_axis(Camera& c, ViewAxis axis, bool force_ortho) noexcept {
    if (axis == ViewAxis::Free) return;
    float rt[3], up[3], fw[3];
    camera_axes(c, rt, up, fw);
    const float pivot[3] = {c.x + fw[0] * c.focus, c.y + fw[1] * c.focus, c.z + fw[2] * c.focus};
    if (force_ortho && !c.orthographic) {
        c.ortho_size = std::clamp(c.focus * std::tan(c.fov * kPi / 360.0f), kOrthoMin, kOrthoMax);
        c.orthographic = true;
    }
    switch (axis) {
        case ViewAxis::Front:  c.yaw = 0.0f; c.pitch = 0.0f; break;
        case ViewAxis::Back:   c.yaw = kPi; c.pitch = 0.0f; break;
        case ViewAxis::Right:  c.yaw = -kHalfPi; c.pitch = 0.0f; break;
        case ViewAxis::Left:   c.yaw = kHalfPi; c.pitch = 0.0f; break;
        case ViewAxis::Top:    c.yaw = 0.0f; c.pitch = -kHalfPi; break;
        case ViewAxis::Bottom: c.yaw = 0.0f; c.pitch = kHalfPi; break;
        case ViewAxis::Free:   break;
    }
    camera_axes(c, rt, up, fw);
    c.x = pivot[0] - fw[0] * c.focus; c.y = pivot[1] - fw[1] * c.focus; c.z = pivot[2] - fw[2] * c.focus;
}

bool project_view_is_2d(const Session& s) noexcept {
    if (s.project() == nullptr) return false;
    const core::json::Value& settings = s.project()->settings();
    if (settings.type() != core::json::Type::Object) return false;
    const core::json::Value* view = settings.find("view");
    return view != nullptr && view->type() == core::json::Type::String && view->as_string() == "2d";
}

Camera default_2d_camera(const scene::Document* doc) noexcept {
    Camera c;
    c.x = 0.0f; c.y = 0.0f; c.z = 10.0f;
    c.yaw = 0.0f; c.pitch = 0.0f;
    c.fov = 50.0f; c.focus = 10.0f;
    c.orthographic = true;
    c.ortho_size = 5.0f;
    c.mode_2d = true;
    if (doc == nullptr) return c;
    bool found_main = false;
    for (const scene::LocalId id : doc->all()) {
        const scene::Entity* e = doc->find(id);
        if (e == nullptr) continue;
        const auto cam_it = e->components.find("Camera");
        if (cam_it == e->components.end()) continue;
        const Value* ortho = cam_it->second.find("orthographic");
        if (ortho == nullptr || ortho->type() != core::json::Type::Bool || !ortho->as_bool()) continue;
        const Value* main = cam_it->second.find("main");
        const bool is_main = main != nullptr && main->type() == core::json::Type::Bool && main->as_bool();
        if (found_main && !is_main) continue;
        found_main = is_main;
        if (const Value* sz = cam_it->second.find("ortho_size"); sz != nullptr && sz->is_number())
            c.ortho_size = std::clamp(static_cast<float>(sz->as_double()), kOrthoMin, kOrthoMax);
        if (const auto tr = e->components.find("Transform"); tr != e->components.end()) {
            if (const Value* pos = tr->second.find("position"); pos != nullptr && pos->type() == core::json::Type::Array && pos->as_array().size() >= 2) {
                if (pos->as_array()[0].is_number()) c.x = static_cast<float>(pos->as_array()[0].as_double());
                if (pos->as_array()[1].is_number()) c.y = static_cast<float>(pos->as_array()[1].as_double());
            }
        }
        if (found_main) break;
    }
    return c;
}

void set_camera_2d(Session& s, bool on) {
    Camera& c = s.camera;
    if (c.mode_2d == on) return;
    if (on) {
        c.saved_3d = Saved3DView{true, c.x, c.y, c.z, c.yaw, c.pitch, c.fov, c.focus, c.ortho_size, c.orthographic, s.tool};
        float rt[3], up[3], fw[3];
        camera_axes(c, rt, up, fw);
        const float px = c.x + fw[0] * c.focus;
        const float py = c.y + fw[1] * c.focus;
        const float pz = c.z + fw[2] * c.focus;
        if (!c.orthographic) c.ortho_size = std::clamp(c.focus * std::tan(c.fov * kPi / 360.0f), kOrthoMin, kOrthoMax);
        c.orthographic = true;
        c.yaw = 0.0f;
        c.pitch = 0.0f;
        c.x = px;
        c.y = py;
        c.z = pz + c.focus;
        c.mode_2d = true;
        s.tool = "rect";
    } else {
        c.mode_2d = false;
        if (c.saved_3d.valid) {
            const Saved3DView sv = c.saved_3d;
            c.x = sv.x; c.y = sv.y; c.z = sv.z;
            c.yaw = sv.yaw; c.pitch = sv.pitch; c.fov = sv.fov; c.focus = sv.focus;
            c.orthographic = sv.orthographic; c.ortho_size = sv.ortho_size;
            c.saved_3d = Saved3DView{};
            if (!sv.tool.empty()) s.tool = sv.tool;
        } else {
            set_camera_orthographic(c, false);
        }
    }
    if (OpenDocument* d = s.active()) d->camera = c;
    s.camera_moved();
    s.touch("tool");
}

scene::Mat4 camera_world(const Camera& c) noexcept {
    float rt[3], up[3], fw[3], eye[3];
    camera_axes(c, rt, up, fw);
    camera_render_eye(c, eye);
    scene::Mat4 m;
    for (int i = 0; i < 3; ++i) { m.at(i, 0) = rt[i]; m.at(i, 1) = up[i]; m.at(i, 2) = -fw[i]; }
    m.at(0, 3) = eye[0]; m.at(1, 3) = eye[1]; m.at(2, 3) = eye[2];
    return m;
}

bool world_to_view(const Camera& c, float width, float height, const float world[3], float& sx, float& sy, float& depth) noexcept {
    float rt[3], up[3], fw[3], eye[3];
    camera_axes(c, rt, up, fw);
    camera_render_eye(c, eye);
    const float d[3] = {world[0] - eye[0], world[1] - eye[1], world[2] - eye[2]};
    const float vx = d[0] * rt[0] + d[1] * rt[1] + d[2] * rt[2], vy = d[0] * up[0] + d[1] * up[1] + d[2] * up[2];
    depth = d[0] * fw[0] + d[1] * fw[1] + d[2] * fw[2];
    if (depth <= kNear) return false;
    if (c.orthographic) {
        const float px_per_m = (height * 0.5f) / std::max(1e-4f, c.ortho_size);
        sx = width * 0.5f + vx * px_per_m;
        sy = height * 0.5f - vy * px_per_m;
        return true;
    }
    const float f = (height / 2) / std::tan(c.fov * kPi / 360);
    sx = width / 2 + vx * f / depth;
    sy = height / 2 - vy * f / depth;
    return true;
}

void view_ray(const Camera& c, float width, float height, float sx, float sy, float origin[3], float direction[3]) noexcept {
    float rt[3], up[3], fw[3], eye[3];
    camera_axes(c, rt, up, fw);
    camera_render_eye(c, eye);
    if (c.orthographic) {
        const float m_per_px = (2.0f * c.ortho_size) / std::max(1.0f, height);
        const float ox = (sx - width * 0.5f) * m_per_px, oy = (height * 0.5f - sy) * m_per_px;
        for (int i = 0; i < 3; ++i) { origin[i] = eye[i] + rt[i] * ox + up[i] * oy; direction[i] = fw[i]; }
        return;
    }
    const float f = (height / 2) / std::tan(c.fov * kPi / 360);
    const float vx = (sx - width / 2) / f, vy = (height / 2 - sy) / f;
    float len = 0;
    for (int i = 0; i < 3; ++i) { direction[i] = fw[i] + rt[i] * vx + up[i] * vy; len += direction[i] * direction[i]; }
    len = std::sqrt(len);
    for (int i = 0; i < 3; ++i) direction[i] /= len;
    origin[0] = eye[0]; origin[1] = eye[1]; origin[2] = eye[2];
}

namespace {
// whose play or open world the view shows; none for a person's
CallerMarks shown_for(Session& s) { return s.playing() ? s.play_caller() : s.world_editing() != nullptr ? s.world_editing()->caller : CallerMarks{}; }
}  // namespace

// ---- the scene view ------------------------------------------------------------------------

namespace {
// What is read of a model's files, by key: once, beside the frames of a window.
template <typename T> class ModelReads {
public:
    // Null while a window reads it; `make` gives the read, which touches nothing of the session.
    const T* now(Session& s, const std::string& key, const std::function<std::function<T()>()>& make) JAGE_LIFETIMEBOUND {
        std::shared_ptr<std::optional<T>>& held = all_[key];
        const bool fresh = held == nullptr;
        if (fresh) held = std::make_shared<std::optional<T>>();
        if (held->has_value()) return &**held;
        if (s.saves_beside()) {
            if (!fresh) return nullptr;
            const auto made = std::make_shared<std::optional<T>>();
            std::string error;
            if (s.start_background("model-read-" + std::to_string(reinterpret_cast<std::uintptr_t>(held.get())), "", [made, read = make()] { *made = read(); },
                                   [made, held = std::weak_ptr<std::optional<T>>(held)](Session& to) {
                                       const auto there = held.lock();
                                       if (there == nullptr) return;
                                       *there = std::move(*made);
                                       scene_view(to).models_read();
                                   }, error)) return nullptr;
        }
        *held = make()();
        return &**held;
    }
    // The one read for `key`, else another whose key starts with `prefix`; null without one.
    const T* held(const std::string& key, const std::string& prefix) const JAGE_LIFETIMEBOUND {
        if (const auto it = all_.find(key); it != all_.end() && it->second->has_value()) return &**it->second;
        for (auto it = all_.lower_bound(prefix); it != all_.end() && it->first.starts_with(prefix); ++it) if (it->second->has_value()) return &**it->second;
        return nullptr;
    }
    // Those of `prefix` but `key` go.
    void only(const std::string& prefix, const std::string& key) { std::erase_if(all_, [&](const auto& r) { return r.first != key && r.first.starts_with(prefix); }); }
    void put(const std::string& prefix, const std::string& key, T value) {
        only(prefix, key);
        all_[key] = std::make_shared<std::optional<T>>(std::move(value));
    }
    struct Import {
        bool waiting = true;
        std::string error;
    };
    bool importing(assets::AssetId id) const {
        const auto it = importing_.find(id.value);
        return it != importing_.end() && it->second->waiting;
    }
    bool pending_or_failed(assets::AssetId id, std::string& error) const {
        const auto it = importing_.find(id.value);
        if (it == importing_.end()) return false;
        error = it->second->error;
        return it->second->waiting || !error.empty();
    }
    void wait_for(Session& s, assets::AssetId id, assets::detail::ImportWait imports) {
        auto& pending = importing_[id.value];
        pending = std::make_shared<Import>();
        s.until([alive = std::weak_ptr<Import>(pending), imports = std::move(imports)](Session& to, bool closing) {
            const auto active = alive.lock();
            if (!active) return true;
            if (!closing && !imports.ready()) return false;
            active->waiting = false;
            if (closing) return true;
            active->error = imports.failure();
            scene_view(to).models_read();
            return true;
        });
    }
    [[nodiscard]] bool reading() const {
        return std::ranges::any_of(importing_, [](const auto& r) { return r.second->waiting; }) ||
               std::ranges::any_of(all_, [](const auto& r) { return !r.second->has_value(); });
    }
    void clear() { all_.clear(); importing_.clear(); }

private:
    std::map<std::uint64_t, std::shared_ptr<Import>> importing_;
    std::map<std::string, std::shared_ptr<std::optional<T>>> all_;
};
struct ModelMotion { std::vector<animation::Clip> clips; animation::Skeleton rig; std::string error; };
struct ModelShapes { std::vector<ShapePreview> all; std::string error; };
using ModelSkins = std::map<std::string, assets::MeshSkin, std::less<>>;  // by their mesh's sub-asset name
bool actor_book(const ecs::World& world, ecs::Entity actor, renderer::Flipbook& book, std::string& error) {
    const auto* anim = world.get_read<renderer::SpriteAnimator>(actor);
    if (!anim || !world.has<renderer::SpriteRenderer>(actor)) return false;
    return renderer::derive_flipbook(world, anim->library.id ? ecs::Entity::from_id(anim->library.id) : actor, book, error);
}
}  // namespace

struct SceneView::PreviewData {
    CallerMarks caller;                      // of the call that set the preview
    std::string file;                        // the model file and its import the clips below came from
    std::vector<animation::Clip> clips;
    animation::Skeleton rig;
    int clip = -1;
    animation::ClipBinding binding;
    struct Joints { std::vector<std::string> names; std::vector<int> bones; };
    std::unordered_map<std::uint64_t, Joints> joints;  // a skinned mesh's joints, and as bones of the rig
    std::vector<scene::Mat4> model;          // the pose at `posed`, model space per bone
    std::uint64_t posed = ~std::uint64_t{0};
    ModelReads<ModelMotion> motions;                                     // the one a preview asked for, until it has it
    ModelReads<ModelSkins> skins;                                        // per model file and its import
    ModelReads<ModelShapes> targets;                                     // per mesh and its import
    ModelReads<std::vector<std::pair<std::string, float>>> listed;       // clip lists per model file and import
    std::optional<std::pair<std::string, float>> waits;                  // the preview's clip and time, for a model imported again
    // For the streamers' readers: the models whose clips or shapes were listed, and the takes of the last new import of one.
    struct Takes { std::string file; std::vector<animation::Clip> clips; animation::Skeleton rig; };
    struct Watch {
        std::mutex mutex;
        std::set<std::string, std::less<>> models;
        std::weak_ptr<const Takes> next;
    };
    std::shared_ptr<Watch> watch = std::make_shared<Watch>();  // a reader that ends after the view keeps it
    // In an open streamed world: the drawn entity of the preview, the stable id and the stream revision it was last looked up with.
    ecs::Entity root;
    std::pair<std::uint64_t, std::uint64_t> sought{};
    // The entity names of the previewed chunk with its prefabs, by stable id, and the document and prefab revision they are of.
    std::unordered_map<std::uint64_t, std::string> chunk_names;
    std::string named;
    void name_chunk(Session& s, const OpenDocument& d);
};

namespace {
std::string clips_key(std::string_view model, const assets::AssetRecord* record) { return std::string(model) + "|" + (record != nullptr ? std::string(platform::file_name(record->intermediate_dir)) : std::string()); }
bool plays(const std::vector<animation::Clip>& clips, const animation::Skeleton& rig) { return rig.size() != 0 || std::ranges::any_of(clips, [](const auto& c) { return !c.properties.empty(); }); }
}  // namespace

void SceneView::PreviewData::name_chunk(Session& s, const OpenDocument& d) {
    const std::string now = d.name + "|" + std::to_string(d.revision) + "|" + std::to_string(s.prefab_revision());
    if (named == now) return;
    named = now;
    chunk_names.clear();
    scene::PrefabCache prefabs;
    scene::Document expanded;
    std::vector<scene::Issue> issues;
    (void)scene::expand_prefabs(*d.doc, s.prefab_loader(prefabs), expanded, issues, prefabs);
    for (const scene::LocalId id : expanded.all()) if (const scene::Entity* e = expanded.find(id); e != nullptr) chunk_names[e->stable] = e->name;
}

struct SceneView::SpriteRefresh {
    std::vector<std::uint64_t> pages, ids;  // per page a sprite of it, or the page's id
    std::vector<renderer::PreparedSpritePage> prepared;
    std::vector<std::pair<std::uint64_t, std::string>> errors;  // page, reason
    jobs::Counter done;
};

struct SceneView::Matrices {
    const scene::Document* doc = nullptr;
    std::uint64_t revision = 0, project = 0, prefabs = 0;
    std::unordered_map<std::uint64_t, scene::Mat4> world;
};

namespace {
// Streams that end while a read or a derivation of theirs still runs, with the renderer they bind into; freed once both ended.
struct ClosingStream {
    std::shared_ptr<const void> ended = {};        // of a closed project: its last holder tells that
    std::unique_ptr<rhi::Device> device = {};      // a view's own, after the renderers on it
    std::unique_ptr<renderer::RendererStart> starting = {};
    std::unique_ptr<renderer::Renderer> renderer = {};
    std::unique_ptr<renderer::StreamedAssets> awaits = {};
    std::unique_ptr<StreamedWorld> world = {};
    bool last = false;                             // of a closed project: the threads of its impostors have ended too
    bool view = false;
    [[nodiscard]] bool closed() const {
        return (!starting || starting->done()) && (!view || renderer->threaded_jobs_unfinished() == 0) &&
               (!awaits || awaits->closed()) && (!world || world->closed()) && (!last || !renderer::ImpostorsBeside::threads_run());
    }
};
std::vector<ClosingStream>& closing_streams() { static std::vector<ClosingStream> v; return v; }

// The first one goes if it has ended; `beside`: what it knows of the project's assets on a job, a large index alone takes milliseconds.
bool free_closed_stream(bool beside) {
    std::vector<ClosingStream>& v = closing_streams();
    if (v.empty() || !v.front().closed()) return false;
    struct Left {
        std::shared_ptr<const void> ended;  // goes after the databases
        std::vector<std::shared_ptr<const void>> databases;
    };
    auto left = std::make_shared<Left>();
    {
        const ClosingStream c = std::move(v.front());
        v.erase(v.begin());
        left->ended = c.ended;
        if (beside) {
            if (c.awaits != nullptr) left->databases.push_back(c.awaits->take_databases());
            if (c.world != nullptr) c.world->take_databases(left->databases);
            if (renderer::ImpostorsBeside* i = c.renderer != nullptr ? c.renderer->impostors_beside() : nullptr; i != nullptr && i->closed()) left->databases.push_back(i->shared_from_this());
            for (std::shared_ptr<renderer::ImpostorsBeside>& i : renderer::ImpostorsBeside::take_closed()) left->databases.push_back(std::move(i));
        }
    }
    if (left->databases.empty() || !jobs::started()) return true;
    jobs::JobDesc job{"free-closed-streams", "editor", [left = std::move(left)]() mutable { left.reset(); }};
    job.background = true;
    jobs::run(std::move(job));
    return true;
}
// A renderer goes last: only once no stream that was put before it still ends.
void free_closed_streams(bool beside) {
    while (free_closed_stream(beside)) {}
}

// Every stream that still ends belongs to a project closed now: `told` turns true with the last of them.
void tell_when_closed(const std::shared_ptr<std::atomic<bool>>& told) {
    const std::shared_ptr<const void> ended(told.get(), [told](const void*) { told->store(true, std::memory_order_release); });
    std::vector<ClosingStream>& v = closing_streams();
    for (ClosingStream& c : v) if (c.ended == nullptr) c.ended = ended;
    if (!v.empty() || renderer::ImpostorsBeside::threads_run()) v.push_back({.ended = ended, .last = true});
}
}  // namespace

void retire_view(std::unique_ptr<renderer::RendererStart> start, std::unique_ptr<renderer::Renderer> renderer,
                 std::unique_ptr<renderer::StreamedAssets> assets) {
    if (start != nullptr && !start->done()) closing_streams().push_back({.starting = std::move(start)});
    if (assets) assets->close();
    if (renderer && (assets || renderer->threaded_jobs_unfinished() != 0))
        closing_streams().push_back({.renderer = std::move(renderer), .awaits = std::move(assets), .view = true});
}

void finish_closed_streams() {
    const core::BlockingLoad ends(core::BlockingLoad::Why::Teardown);
    std::vector<ClosingStream>& v = closing_streams();
    std::vector<std::shared_ptr<const void>> ended;  // told when the impostors' threads are gone too
    while (!v.empty()) {
        const ClosingStream closing = std::move(v.front());  // destroy its stream before its renderer, even when the next entry moves up
        ended.push_back(closing.ended);
        v.erase(v.begin());
    }
    renderer::ImpostorsBeside::finish_closed();
}

void step_closed_streams() {
    if (!streams_closing()) return;
    JAGE_PROFILE_ZONE("viewport.closed-streams", "editor");
    (void)free_closed_stream(true);
}

bool streams_closing() noexcept { return !closing_streams().empty(); }

struct SceneView::AssetRelease {
    bool wanted = false;       // what the shown world names changed since the last count
    std::int64_t due_ns = 0;   // when the next count comes; 0: none waits
    std::map<std::uint64_t, std::int64_t> unused;  // a scene asset -> since when the counts found it unused
    std::int64_t keep_ns = -1;
    std::uint64_t stream_revision = 0;
    struct Named { std::uint64_t revision = ~std::uint64_t{0}, prefabs = 0; std::vector<std::uint64_t> ids; };
    std::map<std::string, Named, std::less<>> open;  // what the other open documents name, per content revision
};

void SceneView::drop_awaits() {
    if (awaits_ == nullptr) return;
    if (renderer_ != nullptr) renderer_->set_levels_beside(false);
    awaits_->close();
    closing_streams().push_back({.awaits = std::move(awaits_)});
}

void SceneView::drop_renderer() {
    load_watch_ = {};
    const std::int64_t keep = release_->keep_ns;
    *release_ = AssetRelease{};
    release_->keep_ns = keep;
    if (renderer_ != nullptr && renderer_->impostors_beside() != nullptr) renderer_->impostors_beside()->close();
    if (renderer_ != nullptr) closing_streams().push_back({.renderer = std::move(renderer_)});
    if (!ends_beside_) free_closed_streams(in_window_);
}

void SceneView::scene_tools_leave() {
    if (SceneTools* tools = find_scene_tools(s_); tools != nullptr && renderer_ != nullptr && device_ != nullptr) tools->renderer_leaves(*renderer_, *device_);
    if (ViewTools* tools = find_view_tools(s_); tools != nullptr && renderer_ != nullptr && device_ != nullptr) tools->renderer_leaves(*renderer_, *device_);
    if (ObjectBrush* brush = find_object_brush(s_)) brush->renderer_leaves();
}

SceneView::SceneView(Session& session) : release_(std::make_unique<AssetRelease>()), s_(session), preview_data_(std::make_unique<PreviewData>()) { in_window_ = session.in_window(); }

SceneView::~SceneView() {
    if (flipped_scan_ != nullptr) flipped_scan_->stop();
    systems_.reset();
    renderer::stop_stencil_scans();  // the project closes or the editor quits
    if (sprite_job_ != nullptr) jobs::wait(sprite_job_->done);
    for (const auto& job : sprite_dropped_) jobs::wait(job->done);
    drop_scene();
    if (device_ != nullptr) device_->wait_idle();
    if (device_) scripting::bindings::ui_release_scene_canvases(*device_);
    graph_.reset();
    id_pass_.reset();
    picture_ids_.reset();
    drop_programs();
    drop_targets();
    drop_awaits();
    preparing_.reset();
    starting_.reset();
    starting_programs_.reset();
    drop_renderer();
    if (ends_beside_ && !started_jobs_) {
        if (own_device_ != nullptr) closing_streams().push_back({.device = std::move(own_device_)});
    } else if (device_ != nullptr || started_jobs_) {
        finish_closed_streams();  // the old device may go after this
    }
    own_device_.reset();
    if (started_jobs_ && jobs::started()) jobs::stop();
}

void SceneView::use_device(rhi::Device* device) {
    if (device == device_) return;
    reopen_world_ = reopen_world_ || (stream_ != nullptr && world_options_ != nullptr);  // an open world opens again on the new device's renderer
    drop_scene();
    if (device_ != nullptr) device_->wait_idle();
    if (device_) scripting::bindings::ui_release_scene_canvases(*device_);
    graph_.reset();
    id_pass_.reset();
    picture_ids_.reset();
    drop_programs();
    drop_targets();
    drop_awaits();
    preparing_.reset();
    starting_.reset();
    starting_programs_.reset();
    if (systems_ != nullptr) systems_->stop();
    scene_tools_leave();
    drop_renderer();
    if (device_ != nullptr) finish_closed_streams();  // their renderers go before it
    own_device_.reset();
    prepared_ = batched_ = false;
    renderer_error_.clear();
    device_ = device;
}

void SceneView::want(float width_points, float height_points) noexcept {
    wanted_ = true;
    set_size(static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(std::max(1.0f, width_points) * scale_))), static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(std::max(1.0f, height_points) * scale_))));
}

void SceneView::set_size(std::uint32_t width, std::uint32_t height) noexcept {
    const std::uint32_t nw = std::clamp<std::uint32_t>(width, 8, 8192), nh = std::clamp<std::uint32_t>(height, 8, 8192);
    if (nw != width_ || nh != height_) {
        if (graph_) graph_->trim(0);
        reset_auto_scale();
    }
    width_ = nw; height_ = nh;
}

std::uint64_t SceneView::content_sequence() const {
    const OpenDocument* d = const_cast<Session&>(s_).active();
    const std::uint64_t sequence = (d != nullptr ? d->undo->sequence() : 0) ^ (s_.prefab_revision() * 0x9e3779b97f4a7c15ull);
    return showing_stream() ? stream_->revision ^ (sequence << 32) : sequence;
}

SceneView::ModeFrame SceneView::chosen_mode() const {
    if (debug_view_ != 0) return {debug_view_, true, true};
    const DrawModeInfo* dm = find_scene_draw_mode(draw_mode());
    return dm != nullptr ? ModeFrame{dm->debug_view, dm->post, false} : ModeFrame{};
}

// In a window a mode is drawn once the renderer has the surface that stands for its programs; until then the mode before it stays.
void SceneView::hold_mode() {
    const ModeFrame chosen = chosen_mode();
    mode_held_ = false;
    if (s_.in_window() && has_rendered_ && chosen.view != mode_.view) {
        renderer::RenderSettings rs = *settings_;
        rs.debug_view = chosen.view;
        if (aa_method_ != renderer::AaMethod::None) rs.aa_method = aa_method_;
        if (preview_aa_method_) rs.aa_method = *preview_aa_method_;
        mode_held_ = !renderer_->debug_view_stands(rs, view_camera_->camera);
    }
    if (!mode_held_) mode_ = chosen;
}

SceneView::Key SceneView::key() const {
    Key k;
    const OpenDocument* d = const_cast<Session&>(s_).active();
    k.doc = d != nullptr ? d->doc.get() : nullptr;
    k.sequence = content_sequence();
    if (showing_stream()) k.doc = stream_.get();
    std::uint64_t h = core::fnv1a64(s_.primary().str());
    for (const scene::LocalId id : s_.selection()) h = h * 1099511628211ull ^ core::fnv1a64(id.str());
    k.selection = h;
    const Camera& c = s_.camera;
    const float cam[8] = {c.x, c.y, c.z, c.yaw, c.pitch, c.fov, c.orthographic ? 1.0f : 0.0f, c.ortho_size};
    std::memcpy(k.camera, cam, sizeof cam);
    const ModeFrame mode = mode_held_ ? mode_ : chosen_mode();
    k.width = width_; k.height = height_;
    k.debug_view = mode.view;
    k.wireframe_barycentric = wireframe_barycentric_;
    k.draw_post = mode.post;
    k.clipmap_tier = clipmap_tier_;
    k.gi_tier = gi_tier_;
    k.reflections_tier = reflections_tier_;
    k.scale = frame_scale();
    k.holds = s_.gpu_hold_revision();
    k.playing = s_.playing();
    k.whole_clock = k.playing && (s_.paused() || reads_back_ || whole_);
    k.camera_preview = camera_preview_active(s_);
    k.play_frames = s_.playing() ? s_.play_frames() : 0;
    const RewindDesk* desk = find_rewind_desk(const_cast<Session&>(s_));
    k.rewind = desk != nullptr ? desk->revision : 0;
    k.cloth_time = cloth_time_;
    k.clock = s_.playing() ? 0 : clock_.revision();
    k.systems = systems_ != nullptr ? systems_->revision() : 0;
    k.types = schema::registration_revision();
    const SceneTools* tools = find_scene_tools(const_cast<Session&>(s_));
    const ObjectBrush* brush = find_object_brush(const_cast<Session&>(s_));
    k.tools = (tools != nullptr ? tools->revision() : 0) ^ (brush != nullptr ? brush->revision() << 32 : 0);
    if (const ViewTools* own = find_view_tools(const_cast<Session&>(s_)); own != nullptr) k.tools ^= own->revision() * 0x9E3779B97F4A7C15ull;
    k.preview = preview_.entity.valid() ? preview_.revision : 0;
    k.graph_preview = graph_preview(s_).revision;
    k.culling = culling_revision_;
    k.sprites = s_.sprite_settings_revision();
    k.features = s_.renderer_features_revision();
    k.globals = s_.shader_globals_revision();
    k.texts = s_.texts_revision();
    k.assets = s_.asset_change_serial();
    k.water_assets = water::water_asset_revision();
    k.volumes = s_.volumes_revision();
    k.imports = imports_stamp();
    k.sprite_pages = sprite_swaps_;
    k.greybox = greybox_changes_;
    k.overlay = overlay_changes_;
    k.gizmos = s_.helpers.revision * 2 + (s_.component_icons ? 1u : 0u);
    k.overlays = overlays_shown();
    k.outline = outline_shown();
    k.mode_2d = c.mode_2d;
    k.game_pixels = game_pixels_active(s_);
    k.game_pixels_preset = s_.view_game_pixels_preset;
    k.game_pixels_zoom = s_.view_game_pixels_zoom;
    if (k.game_pixels) {
        const GamePixelsCamera gp = game_pixels_camera(const_cast<Session&>(s_), width_, height_);
        if (gp.active) { k.gp_cam[0] = gp.view_camera.x; k.gp_cam[1] = gp.view_camera.y; k.gp_cam[2] = gp.view_camera.ortho_size; }
    }
    k.overlay_tiles = s_.view_overlays.tiles;
    if (const TilePalette* tp = find_tile_palette(s_)) {
        k.dim_other_layers = tp->dim_other_layers;
        k.active_tile_layer = tp->active_layer.value;
    }
    k.tileset_rev = physics::tileset_revision();
    k.clean = clean_;
    k.neutral = s_.view_neutral && mode.post && !mode.own;
    if (k.neutral) k.light = s_.view_neutral_light;
    k.exposure = c.exposure; k.post = c.post; k.ev100 = c.ev100;
    k.effects = s_.view_look.on; k.fixed_brightness = s_.view_look.fixed_brightness;
    k.marks = s_.edit_marks.revision;
    k.prefs = user_preferences_revision(s_);
    k.impostors = impostor_work().bound;
    k.gizmos = core::hash_combine(k.gizmos, s_.view_overlays.revision);
    k.gizmos = core::hash_combine(k.gizmos, std::bit_cast<std::uint32_t>(scale_));
    k.gizmos = core::hash_combine(k.gizmos, wanted() && !picture_ ? 1u : 0u);
    k.grid = s_.snap.enabled ? s_.snap.move : 1.0f;
    return k;
}

namespace {
constexpr std::int64_t kSpriteRefreshDelayNs = 500'000'000;  // edits within this pause re-derive once
}  // namespace

void SceneView::refresh_sprite_pages() {
    if (renderer_ == nullptr || s_.assets() == nullptr) return;
    const std::vector<std::uint64_t> changed = s_.take_asset_changes();
    // an open streamed world's streamer reads the changed pages itself, beside the frames in Play too
    if (!changed.empty() && !showing_stream()) {
        const bool all = changed.size() == 1 && changed[0] == 0;
        const std::set<std::uint64_t> touched(changed.begin(), changed.end());
        const auto lock = s_.asset_lock();
        for (const std::uint64_t page : renderer_->asset_sprite_pages()) {
            bool hit = all || touched.contains(page);
            for (const std::uint64_t sprite : renderer_->sprite_page_members(page)) {
                if (hit) break;
                const auto owner = s_.assets()->find_subasset_owner(assets::AssetId{sprite});
                hit = owner != nullptr && touched.contains(owner->id.value);
            }
            // every change moves the read: it runs once the edits paused
            if (hit) { sprite_dirty_.insert(page); sprite_due_ = platform::monotonic_ns() + kSpriteRefreshDelayNs; }
        }
    }
    std::erase_if(sprite_dropped_, [](const std::unique_ptr<SpriteRefresh>& job) { return job->done.done(); });
    const auto swap_in = [&](SpriteRefresh& job) {
        for (const renderer::PreparedSpritePage& page : job.prepared) {
            std::string error;
            if (renderer_->sprite_page_block(page.page) == 0) continue;
            if (renderer::upload_sprite_page(*renderer_, page, renderer::Renderer::AssetOwner::Scenes, 0, error)) sprite_failed_.erase(page.page);
            else job.errors.emplace_back(page.page, error);
        }
        for (const auto& [page, error] : job.errors)
            if (sprite_failed_.insert(page).second) s_.log(core::Severity::Warning, "viewport", "the sprite page " + assets::AssetId{page}.str() + " keeps what it drew: " + error);
        ++sprite_swaps_;
    };
    const auto fill = [&](SpriteRefresh& job) {
        // a page is read through a sprite of it: a Multiple texture's own id names no one sprite
        for (const std::uint64_t page : sprite_dirty_) {
            const std::vector<std::uint64_t> members = renderer_->sprite_page_members(page);
            job.pages.push_back(page);
            job.ids.push_back(members.empty() ? page : members.front());
        }
        sprite_dirty_.clear();
    };
    const auto read = [](SpriteRefresh& job, assets::Database& db, const std::string& profile) {
        for (std::size_t i = 0; i < job.ids.size(); ++i) {
            renderer::PreparedSpritePage prepared;
            std::string error;
            if (renderer::prepare_sprite_page(db, job.ids[i], profile, prepared, error)) job.prepared.push_back(std::move(prepared));
            else job.errors.emplace_back(job.pages[i], std::move(error));
        }
    };
    const bool playing = s_.playing();
    if (sprite_job_ != nullptr) {
        if (sprite_job_->done.done()) {
            swap_in(*sprite_job_);
            sprite_job_.reset();
        } else if (playing) {
            // play never waits for a job, which needs the lock this thread may hold: its pages are read below on this thread
            sprite_dirty_.insert(sprite_job_->pages.begin(), sprite_job_->pages.end());
            sprite_dropped_.push_back(std::move(sprite_job_));
        } else return;
    }
    if (sprite_dirty_.empty() || (!playing && platform::monotonic_ns() < sprite_due_)) return;
    if (playing) {
        SpriteRefresh job;
        fill(job);
        {
            const auto lock = s_.asset_lock();
            read(job, *s_.assets(), renderer::sprite_bind_profile(*s_.assets()));
        }
        swap_in(job);
        return;
    }
    sprite_job_ = std::make_unique<SpriteRefresh>();
    fill(*sprite_job_);
    std::string profile;
    {
        const auto lock = s_.asset_lock();
        profile = renderer::sprite_bind_profile(*s_.assets());
    }
    SpriteRefresh* job = sprite_job_.get();
    Session* session = &s_;
    jobs::JobDesc d;
    d.name = "editor.sprite-refresh";
    d.subsystem = "editor";
    d.signal = &job->done;
    d.background = true;
    d.top_level = true;
    d.fn = [job, session, profile, read] {
        const auto lock = session->asset_lock();
        read(*job, *session->assets(), profile);
    };
    jobs::run(std::move(d));
}

void SceneView::set_culling(renderer::CullStage stage, bool freeze) noexcept {
    const bool own = stage != renderer::CullStage::Auto;  // Auto: the project's stage again
    if (cull_stage_set_ == own && (!own || stage == cull_stage_) && freeze == freeze_culling_) return;
    cull_stage_ = stage;
    cull_stage_set_ = own;
    freeze_culling_ = freeze;
    ++culling_revision_;
}

renderer::CullStage SceneView::cull_stage() const noexcept { return cull_stage_set_ || settings_ == nullptr ? cull_stage_ : settings_->cull_stage; }

void SceneView::set_draw_count(int pinned) noexcept {
    const int value = pinned < 0 ? -1 : pinned != 0 ? 1 : 0;
    if (value == draw_count_) return;
    draw_count_ = value;
    ++culling_revision_;
}

bool SceneView::draw_count() const noexcept { return draw_count_ >= 0 ? draw_count_ != 0 : settings_ == nullptr || settings_->draw_count; }

void SceneView::set_vegetation(int cells, int stage) noexcept {
    const int c = cells < 0 ? -1 : cells != 0 ? 1 : 0;
    const int g = stage < 0 || stage > static_cast<int>(renderer::VegetationStage::Gpu) ? -1 : stage;
    if (c == vegetation_cells_ && g == vegetation_stage_) return;
    vegetation_cells_ = c;
    vegetation_stage_ = g;
    ++culling_revision_;
}

bool SceneView::vegetation_cells() const noexcept { return vegetation_cells_ >= 0 ? vegetation_cells_ != 0 : settings_ == nullptr || settings_->vegetation_cells; }
renderer::VegetationStage SceneView::vegetation_stage() const noexcept {
    return vegetation_stage_ >= 0 ? static_cast<renderer::VegetationStage>(vegetation_stage_) : settings_ != nullptr ? settings_->vegetation_stage : renderer::VegetationStage::Auto;
}

void SceneView::set_occlusion(int pinned) noexcept {
    const int value = pinned < 0 || pinned > static_cast<int>(renderer::Occlusion::Off) ? -1 : pinned;
    if (value == occlusion_) return;
    occlusion_ = value;
    ++culling_revision_;
}

void SceneView::set_portals(int pinned) noexcept {
    const int value = pinned < 0 || pinned > static_cast<int>(renderer::Portals::Off) ? -1 : pinned;
    if (value == portals_) return;
    portals_ = value;
    ++culling_revision_;
}

renderer::Portals SceneView::portals() const noexcept { return portals_ >= 0 ? static_cast<renderer::Portals>(portals_) : settings_ != nullptr ? settings_->portals : renderer::Portals::On; }

renderer::Occlusion SceneView::occlusion() const noexcept { return occlusion_ >= 0 ? static_cast<renderer::Occlusion>(occlusion_) : settings_ != nullptr ? settings_->occlusion : renderer::Occlusion::Auto; }

void SceneView::set_occlusion_shadows(int pinned) noexcept {
    const int value = pinned < 0 || pinned > static_cast<int>(renderer::Occlusion::Off) ? -1 : pinned;
    if (value == occlusion_shadows_) return;
    occlusion_shadows_ = value;
    ++culling_revision_;
}

renderer::Occlusion SceneView::occlusion_shadows() const noexcept {
    return occlusion_shadows_ >= 0 ? static_cast<renderer::Occlusion>(occlusion_shadows_) : settings_ != nullptr ? settings_->occlusion_shadows : renderer::Occlusion::Auto;
}

void SceneView::set_occlusion_depth_normals(int pinned) noexcept {
    const int value = pinned < 0 || pinned > static_cast<int>(renderer::Occlusion::Off) ? -1 : pinned;
    if (value == occlusion_depth_normals_) return;
    occlusion_depth_normals_ = value;
    ++culling_revision_;
}

renderer::Occlusion SceneView::occlusion_depth_normals() const noexcept {
    return occlusion_depth_normals_ >= 0 ? static_cast<renderer::Occlusion>(occlusion_depth_normals_) : settings_ != nullptr ? settings_->occlusion_depth_normals : renderer::Occlusion::Auto;
}

const renderer::ExtractedCamera* SceneView::frame_camera() const noexcept { return has_rendered_ && view_camera_ ? view_camera_.get() : nullptr; }

const renderer::RenderStats* SceneView::render_stats() const noexcept { return renderer_ != nullptr && has_rendered_ ? &renderer_->stats() : nullptr; }

bool SceneView::showing_stream() const noexcept {
    if (stream_ == nullptr) return false;
    const OpenDocument* d = const_cast<Session&>(s_).active();
    return d == nullptr || s_.in_edited_world(d->name);
}

bool SceneView::stream_arrives() const {
    return showing_stream() && (!stream_->residency.settled() || stream_->replacing != 0 || stream_->residency.pending_assets() != 0 || stream_->residency.pending_proxies() != 0 ||
                                (stream_->terrain.terrain && stream_->terrain.terrain->counters().in_flight != 0));
}

bool SceneView::asset_changes() const {
    // the index is being written, or a reader has not taken the written one
    if (s_.writing_assets() || assets_seen_ != s_.assets_written() || (showing_stream() && (stream_->assets_seen != s_.assets_written() || stream_->replacing != 0)) || index_due()) return true;
    if (awaits_ == nullptr) return false;
    const renderer::StreamedAssetCounters c = awaits_->counters();
    return c.replacing != 0 || c.replaced != replaced_drawn_;
}

bool SceneView::stale() const {
    if (preparing_ != nullptr && !prepared_) return false;  // nothing to draw with yet; the end of the batch and of the renderer's start wake the window
    if (renderer_ != nullptr && starting_ != nullptr) return true;  // the renderer after a re-import is in the making
    if (stream_arrives() || (renderer_ != nullptr && renderer_->stencil_turns())) return true;
    if (showing_stream() && stream_->work != nullptr) return true;  // only a frame ends the open's progress
    if (asset_changes()) return true;
    if (terrain_editing_ != nullptr && terrain_editing_->active()) return true;
    if (renderer_ != nullptr && renderer_->tool_textures_seen() != renderer::tool_textures_version()) return true;
    // a client's picture ended: the chunks around its camera go with a frame
    if (!looks_.empty()) for (const Look& l : looks_) if (l.picture->ended && platform::monotonic_ns() >= l.until_ns) return true;
    if (showing_stream() && brings_new_) return true;
    if (const SceneTools* tools = find_scene_tools(const_cast<Session&>(s_)); tools != nullptr && tools->waiting()) return true;
    if ((!s_.playing() && edit_tile_stats_.pending > 0) || tileset_rev_drawn_ != physics::tileset_revision()) return true;
    if (const ViewTools* tools = find_view_tools(const_cast<Session&>(s_)); tools != nullptr && tools->waiting()) return true;
    if ((showing_stream() && (stream_->terrain_material_changed() || stream_->edits_waiting())) || systems_wait()) return true;
    if (!has_rendered_ || redraw_ || s_.reads_changed_effects() || s_.particle_asset_change_serial() != particle_changes_seen_ || release_due() || shader_wait_.waiting() || mode_held_ || light_comes_ || (drag_drawn_ && !s_.pointer_drag_active()) || drawn_wanted_ || ids_partial_ || converging_ > 0 || greybox_pending_ || loading_ > 0 || documents_due() || levels_ > 0 || impostor_work().loading > 0 || !stencil_known_ || !sprite_dirty_.empty() || sprite_job_ != nullptr || !(key() == rendered_)) return true;
    if (!overlays_shown() || (!live_gizmos_ && gizmo_version_ == s_.version() && !audition_running(s_) && !volatile_gizmos(s_))) return false;
    if (live_gizmos_ != collect_gizmos(s_, static_cast<float>(width_)/scale_, static_cast<float>(height_)/scale_).live_hash) return true;
    gizmo_version_ = s_.version();
    return false;
}

bool SceneView::systems_wait() const {
    if (systems_ == nullptr) return !s_.playing() && s_.edit_systems_on && !s_.edit_schemas().empty();
    return systems_->due() || (showing_stream() && ((systems_->asks_physics() && stream_->ground_waits()) || (systems_->reads_components() && stream_->components_wait())));
}

renderer::ImpostorWork SceneView::impostor_work() const {
    const renderer::ImpostorsBeside* beside = renderer_ != nullptr ? renderer_->impostors_beside() : nullptr;
    return beside != nullptr ? beside->work() : renderer::ImpostorWork{};
}

std::string impostors_left_text(std::size_t left) { return std::to_string(left) + (left == 1 ? " impostor is" : " impostors are") + " still being made: the picture shows the meshes in their place"; }
std::size_t SceneView::impostors_left() const { return impostor_work().left; }
std::size_t SceneView::assets_loading() const { return loads().total(); }

ViewLoads SceneView::loads() const {
    return {.pending = renderer_ != nullptr ? renderer_->await_counts().pending : 0,
            .index = awaits_ != nullptr && awaits_->index_under_way(),
            .volumes = volumes_wait_,
            .effects = s_.reads_changed_effects(),
            .impostors = impostor_work().loading};
}

bool SceneView::index_due() const {
    const auto under_way = [](const renderer::StreamedAssets* a) { return a != nullptr && a->index_under_way(); };
    return under_way(awaits_.get()) || (stream_ != nullptr && under_way(stream_->assets.get()));
}

bool SceneView::documents_due() const { return renderer_ != nullptr && renderer_->documents_due() != documents_due_; }
bool SceneView::take_documents_due() {
    const bool due = documents_due();
    if (due) documents_due_ = renderer_->documents_due();
    return due;
}

renderer::StreamedAssetCounters SceneView::asset_reads() const { return awaits_ != nullptr ? awaits_->counters() : renderer::StreamedAssetCounters{}; }

ViewLacks SceneView::lacks() const {
    ViewLacks out = lacks_from(StreamedWorld::kWindowLook);
    const bool draws = in_window_ && s_.has_project() && renderer_error_.empty() && device_ != nullptr && device_->capabilities().backend != r::Backend::Null;
    // a window shows none before its brightness is metered and its first light is there
    if (draws && (!display().valid() || display_state_ != r::ResourceState::ShaderRead || first_picture_comes())) {
        out.first = true;
        out.starts = renderer_ == nullptr;
        out.add("the view's first picture");
    } else if (draws && renderer_ != nullptr && renderer_->stats().exposure_waits && !renderer_->stats().exposure_known) {
        out.add("the first metering of the whole picture");
    }
    return out;
}

ViewLacks SceneView::picture_lacks() const {
    ViewLacks out = lacks();
    if (renderer_ == nullptr) return out;
    const auto comes = [&out](bool waits, std::string_view what) { if (waits) out.add(what); };
    const renderer::StreamedAssetCounters reads = asset_reads();
    const SceneTools* tools = find_scene_tools(const_cast<Session&>(s_));
    comes(index_due() && !loads().index, "the index of the newest imports");
    comes(reads.replacing != 0 || (awaits_ != nullptr && reads.replaced != replaced_drawn_), "changed assets that are read again");
    comes(!sprite_dirty_.empty() || sprite_job_ != nullptr, "changed sprites that are read again");
    comes(documents_due(), "assets of the scene that are bound again");
    comes(levels_ > 0, "the finest levels of textures");
    comes(rendered_.impostors != impostor_work().bound, "impostors that were just made");
    comes(renderer_->stencil_turns(), "the materials' stencil");
    comes(light_comes_, "the light of the environment or of reflection probes");
    comes(!s_.in_window() && renderer_->unsettled(), "what the sky still makes");  // in a window lacks() names it
    // a stream that has not settled is named with its chunks and their edits
    comes(showing_stream() && stream_->settled() && (stream_->edits_waiting() || stream_->terrain_material_changed()), "the last edits of the world");
    comes(terrain_editing_ != nullptr && terrain_editing_->behind(), "the last edits of the terrain");
    comes(tools != nullptr && tools->waiting(), "what a scene tool makes");
    comes(systems_wait() || (systems_ != nullptr && systems_->comes()), "what the project's edit systems draw");
    comes(sequence_preview(s_).waiting, "what the previewed sequence names");
    return out;
}

ViewLacks SceneView::lacks_from(std::size_t look) const {
    ViewLacks out;
    if (renderer_ == nullptr) return out;  // whoever draws it is told why
    if (starting_ != nullptr) out.add("the view's new renderer");
    if (s_.world_checking() || reopen_world_) out.add("a streamed world that opens");
    if (showing_stream()) stream_->lacks(look, out);
    if (const std::size_t n = assets_loading(); n != 0) {
        std::string names = awaits_ != nullptr ? awaits_->pending_names() : std::string();
        if (names.empty() && stream_ != nullptr && stream_->assets != nullptr) names = stream_->assets->pending_names();
        out.add(std::to_string(n) + (n == 1 ? " asset" : " assets") + (names.empty() ? std::string() : " (" + names + ")"));
    } else if (!stencil_known_) out.add("materials that are being read");
    if (greybox_pending_) out.add("CSG shapes");
    if (s_.in_window() && renderer_->unsettled()) out.add("what the sky still makes");
    if (renderer_->sky_light_comes()) out.add("the sky's light around the camera");
    if (s_.in_window()) {
        const std::size_t imports = s_.assets() != nullptr ? s_.assets()->in_flight() : 0;
        if (imports != 0) out.add(std::to_string(imports) + (imports == 1 ? " import" : " imports"));
        else if (s_.writing_assets() || assets_seen_ != s_.assets_written()) out.add("the newest imports");
    }
    // a client's picture is drawn again by itself when a shader was missing
    if (look == StreamedWorld::kWindowLook && shader_wait_.waiting()) out.add("shaders");
    return out;
}
bool SceneView::first_picture_comes() const noexcept { return renderer_ != nullptr && renderer_->first_environment_comes(); }

void SceneView::bring_in(std::vector<Camera> at) {
    const auto same = [](const Camera& a, const Camera& b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
    if (std::equal(at.begin(), at.end(), brings_.begin(), brings_.end(), same)) return;
    brings_ = std::move(at);
    brings_new_ = true;
}

bool SceneView::brought_in(const Camera& at) const {
    if (!showing_stream() || brings_new_) return false;
    for (std::size_t i = 0; i < brings_.size(); ++i)
        if (brings_[i].x == at.x && brings_[i].y == at.y && brings_[i].z == at.z) return stream_->looked_in(brings_from_ + i);
    return false;
}


bool SceneView::edits_drawn() const {
    const Key k = key();
    return has_rendered_ && (stream_ == nullptr || !stream_->edits_waiting()) && k.doc == rendered_.doc && k.sequence == rendered_.sequence && k.greybox == rendered_.greybox;
}

// The scene's frame camera is the last enabled screen camera in render order; the choice overrides what it gives, the look what is left to the scene.
namespace {
void apply_exposure(renderer::Camera& out, ecs::World& world, const Camera& choice, const ViewLook& look) {
    const std::vector<renderer::CameraEntry> cameras = renderer::cameras_in_render_order(world);
    const renderer::Camera* scene = nullptr;
    for (auto it = cameras.rbegin(); it != cameras.rend() && scene == nullptr; ++it) if (it->camera.target_texture.id == 0) scene = &it->camera;
    if (scene != nullptr) {
        if (choice.exposure == ExposureChoice::Scene) {
            out.exposure_mode = scene->exposure_mode; out.ev100 = scene->ev100; out.aperture = scene->aperture;
            out.shutter = scene->shutter; out.iso = scene->iso; out.exposure_compensation = scene->exposure_compensation;
        }
        if (choice.post == PostChoice::Scene) { out.post_processing = scene->post_processing; out.dithering = scene->dithering; }
    }
    if (choice.exposure == ExposureChoice::Fixed) { out.exposure_mode = renderer::ExposureMode::Fixed; out.ev100 = choice.ev100; }
    else if (choice.exposure == ExposureChoice::Auto) out.exposure_mode = renderer::ExposureMode::Auto;
    else if (look.fixed_brightness && out.exposure_mode == renderer::ExposureMode::Auto) out.exposure_mode = renderer::ExposureMode::Fixed;  // where the metering starts
    if (choice.post != PostChoice::Scene) out.post_processing = choice.post == PostChoice::On;
    else if (!look.draws(ViewEffect::Post)) out.post_processing = false;
    if (!out.post_processing && (choice.post != PostChoice::Scene || !look.draws(ViewEffect::Post))) out.dithering = false;
    if (!choice.mode_2d && look.draws(ViewEffect::Sky)) return;
    // without its sky the view stands on a grey of 12 percent at any exposure
    const double shown = renderer::pre_exposure(renderer::camera_ev100(out));
    const float grey = std::isfinite(shown) && shown > 0 ? static_cast<float>(0.12 / shown) : 0.12f;
    out.clear_flags = renderer::CameraClearFlags::SolidColor;
    out.clear_color = {grey, grey, grey, 1};
}

renderer::ViewEffects shown_effects(const ViewEffectSet& on, bool effect_preview) noexcept {
    const auto draws = [&on](ViewEffect e) { return on[static_cast<std::size_t>(e)]; };
    renderer::ViewEffects e;
    e.clouds = draws(ViewEffect::Clouds);
    e.fog = draws(ViewEffect::Fog);
    e.precipitation = draws(ViewEffect::Precipitation);
    e.particles = draws(ViewEffect::Particles) || effect_preview;  // VFX previews effects in any look
    e.motion = draws(ViewEffect::Motion);
    return e;
}
}  // namespace

// An open streamed world's streamer reads the awaited assets, as a player's client stream does; else the view's own.
void SceneView::route_awaits() {
    if (renderer_ == nullptr) return;
    renderer::StreamedAssets* a = stream_ != nullptr && stream_->assets != nullptr ? stream_->assets.get() : awaits_.get();
    // one streamer of the renderer replaces what the scenes bound; the view swaps its sprite pages itself
    if (awaits_ != nullptr) awaits_->set_follows_scenes(a == awaits_.get(), false);
    if (a != nullptr) renderer_->set_asset_awaiter([a](std::span<const std::uint64_t> ids) { a->want_assets(ids); }, [a](renderer::AwaitedDocument&& d) { a->want_document(std::move(d)); });
    else renderer_->set_asset_awaiter({});
    renderer_->set_slot_source([this](std::uint64_t id, renderer::Renderer::MissedAsset slot) -> std::optional<std::string> {
        const auto* db = s_.assets();
        if (!db) return std::string{};
        const assets::AssetId asset{id};
        auto record = db->find(asset);
        if (!record) record = db->find_subasset_owner(asset);
        if (!record) return std::string{};
        if (slot == renderer::Renderer::MissedAsset::Sprite && record->id == asset && record->kind == assets::Kind::Texture && record->error.empty()) {
            const auto manifest = db->manifest_snapshot();
            const auto* entry = manifest ? manifest->find(asset) : nullptr;
            if (entry && assets::sprite_mode_of(&entry->settings) == assets::SpriteMode::Single) {
                const auto drawn = import_dirs_.find(id);
                const bool changed = drawn == import_dirs_.end() || drawn->second.directory != core::fnv1a64(record->intermediate_dir);
                if (changed || record->in_flight || record->subassets.empty() || assets_seen_ != s_.assets_revision() || index_due()) return std::nullopt;
            }
        }
        return record->path;
    });
    renderer_->set_await_assets(a != nullptr);
}

void SceneView::drop_scene(bool renderer_stays) {
    for (const Look& l : looks_) if (!l.queued) { l.picture->error = "the streamed world closed before the picture was drawn"; l.picture->ended = true; }
    looks_.clear();
    if (systems_ != nullptr && stream_world_ != nullptr) systems_->world_leaves(*stream_world_);
    terrain_editing_.reset();
    if (stream_ != nullptr) {
        stream_->close();
        closing_streams().push_back({.world = std::move(stream_)});
        if (renderer_stays && renderer_ != nullptr) {
            route_awaits();
            (void)renderer_->release_all_streamed();
        }
    }
    if (!ends_beside_) free_closed_streams(in_window_);
    stream_bound_ = ~std::uint64_t{0};
    if (stream_world_ != nullptr) scripting::untrack_world(*stream_world_);
    stream_world_.reset();
    owner_.clear();
    selected_.clear();
    selected_key_ = ~std::uint64_t{0};
    mirror_structure_ = mirror_binding_ = mirror_transforms_ = ~std::uint64_t{0};
    play_world_ = nullptr;
    play_bound_ = 0;
    greybox_pending_ = false;
    greybox_revision_ = ~std::uint64_t{0};
    greybox_tried_ = {};
    held_.clear();
    held_world_ = 0;
    has_rendered_ = false;
}

void SceneView::drop_targets() {
    if (device_ != nullptr) {
        if (display_.valid()) device_->destroy(display_);
        if (id_pass_) id_pass_->drop_targets();
        if (drawn_readback_.valid()) device_->destroy(drawn_readback_);
        if (cam_preview_.valid()) device_->destroy(cam_preview_);
        if (cam_preview_hdr_.valid()) device_->destroy(cam_preview_hdr_);
    }
    drawn_readback_ = {};
    drawn_.clear();
    display_ = {}; cam_preview_ = {}; cam_preview_hdr_ = {};
    cover_drawn_ = false;
    cam_preview_ready_ = false;
    cam_preview_key_ = 0;
    display_state_ = cam_preview_state_ = cam_preview_hdr_state_ = r::ResourceState::Common;
}

void SceneView::rest_unseen() {
    if (renderer_ != nullptr) renderer_->rest_documents(!visible_);
    if (visible_ || renderer_ == nullptr) { unseen_ns_ = 0; return; }
    const std::int64_t now = platform::monotonic_ns();
    if (unseen_ns_ == 0) unseen_ns_ = now;
    if (asleep_ || now - unseen_ns_ < kRestAfterNs) return;
    if (graph_) graph_->empty_heap();
    renderer_->rest();
    load_watch_ = {};
    drop_targets();
    has_rendered_ = false;
    asleep_ = true;
}

// The imports the frame draws from (models, textures, fonts, vector art) as the database holds them. One that runs or failed stands as
// the view drew it last.
SceneView::Imports SceneView::import_dirs() const {
    Imports out;
    Session& s = const_cast<Session&>(s_);
    if (s.assets() == nullptr) return out;
    const bool drew = project_ == s.project_folder();
    const auto lock = s.asset_lock();
    for (const assets::AssetRecord& r : s.assets()->records()) {
        if (r.kind != assets::Kind::Model && r.kind != assets::Kind::Texture && r.kind != assets::Kind::Font && r.kind != assets::Kind::Vector) continue;
        if (r.imported && !r.in_flight) out[r.id.value] = {core::fnv1a64(r.intermediate_dir), core::fnv1a64(r.import_settings)};
        else if (const auto it = import_dirs_.find(r.id.value); drew && it != import_dirs_.end()) out.insert(*it);
    }
    return out;
}

// A stamp of import_dirs: each import that ends changes it, whatever else still runs.
std::uint64_t SceneView::imports_stamp() const {
    if (imports_version_ == s_.version()) return imports_seen_;
    std::uint64_t k = 0;
    for (const auto& [id, import] : import_dirs()) k = core::hash_combine(core::hash_combine(core::hash_combine(k, id), import.directory), import.settings);
    imports_version_ = s_.version();
    imports_seen_ = k;
    return k;
}

// Whether the renderer stays with every import that changed since it was made: pictures and models whose settings stand are replaced in
// place, sprite pages swap in at a frame start. Another setting of a bound model, a font or vector art needs new bindings.
bool SceneView::keeps_bindings(const Imports& now) const {
    if (renderer_ == nullptr || s_.assets() == nullptr) return false;
    Session& s = const_cast<Session&>(s_);
    const auto lock = s.asset_lock();
    // an open streamed world replaces in place all that is bound of its project's files
    const bool world = showing_stream();
    const renderer::StreamedAssets* const reader = world ? stream_->assets.get() : awaits_.get();
    std::vector<std::uint64_t> ids;
    std::vector<std::string> paths;
    std::vector<std::uint64_t> others;
    for (const auto& [id, import] : now) {
        const auto before = import_dirs_.find(id);
        if (before != import_dirs_.end() && before->second == import) continue;
        const auto r = s.assets()->find(assets::AssetId{id});
        if (r == nullptr) continue;
        const bool in_place = world || r->kind == assets::Kind::Texture ||
                              (r->kind == assets::Kind::Model && (before == import_dirs_.end() || before->second.settings == import.settings));
        if (!in_place || reader == nullptr) { others.push_back(id); continue; }
        ids.push_back(id);
        for (const assets::SubAsset& sub : r->subassets) ids.push_back(sub.id.value);
        paths.push_back(r->path);
    }
    std::ranges::sort(ids);
    if (!ids.empty() && !reader->replaces(ids, renderer::texture_store_names(*s.assets()->manifest_snapshot(), paths))) return false;
    if (others.empty()) return true;
    std::set<std::uint64_t> paged;
    for (const std::uint64_t page : renderer_->asset_sprite_pages()) {
        paged.insert(page);
        if (const auto owner = s.assets()->find_subasset_owner(assets::AssetId{page})) paged.insert(owner->id.value);
        for (const std::uint64_t sprite : renderer_->sprite_page_members(page))
            if (const auto owner = s.assets()->find_subasset_owner(assets::AssetId{sprite})) paged.insert(owner->id.value);
    }
    // the asset ids the mirrored scene names (MeshRenderer meshes and materials, sprites, any asset reference)
    std::set<std::uint64_t> bound_ids;
    const auto walk = [&](const auto& self, const core::json::Value& v) -> void {
        if (v.type() == core::json::Type::String) { if (const std::string& t = v.as_string(); t.size() == 16) if (const assets::AssetId id = assets::AssetId::parse(t); id.valid()) bound_ids.insert(id.value); }
        else if (v.type() == core::json::Type::Array) { for (const core::json::Value& x : v.as_array()) self(self, x); }
        else if (v.type() == core::json::Type::Object) { for (const auto& [k, x] : v.as_object()) self(self, x); }
    };
    if (const scene::Document* expanded = edit_mirror(s).expanded())
        for (const scene::LocalId id : expanded->all())
            if (const scene::Entity* e = expanded->find(id)) for (const auto& [type, value] : e->components) walk(walk, value);
    const auto drawn = [&](const assets::AssetRecord& r) {
        // one kept bound though no entity names it now counts as drawn: an undo shows it
        const auto held = [&](std::uint64_t id) { return bound_ids.contains(id) || renderer_->streamed_asset(id) || renderer_->asset_bound_now(id); };
        if (held(r.id.value)) return true;
        for (const assets::SubAsset& sub : r.subassets) if (held(sub.id.value)) return true;
        return false;
    };
    // the image files of the drawn models, as their imports found them
    std::set<std::string, std::less<>> model_images;
    for (const assets::AssetRecord& r : s.assets()->records()) {
        if (r.kind != assets::Kind::Model || !drawn(r)) continue;
        if (const core::json::Value* t = r.metadata.find("textures"); t != nullptr && t->type() == core::json::Type::Array)
            for (const core::json::Value& x : t->as_array())
                if (const core::json::Value* f = x.find("file"); f != nullptr && f->type() == core::json::Type::String && !f->as_string().empty()) model_images.insert(f->as_string());
    }
    const auto needs_rebind = [&](std::uint64_t id) {
        if (paged.contains(id)) return false;
        const auto r = s.assets()->find(assets::AssetId{id});
        if (r == nullptr) return false;
        if (drawn(*r)) return true;
        return r->kind == assets::Kind::Texture && (model_images.contains(r->path) || renderer_->textures().find(r->path) != 0);
    };
    return std::ranges::none_of(others, needs_rebind);
}

namespace {
// An entry of the scene view's own shaders; `vs` begins a vertex entry's name.
shaders::CompileRequest own_request(r::Device& device, const std::string& file, std::string_view entry) {
    shaders::CompileRequest req;
    req.site = "viewport_scene.cpp";
    req.source_path = file;
    req.search_paths = {std::string(platform::parent_path(file)), platform::join(shaders::engine_library_path(), "rhi"), platform::join(shaders::engine_library_path(), "renderer")};
    req.entry = entry;
    req.stage = entry.starts_with("vs") ? shaders::Stage::Vertex : shaders::Stage::Fragment;
    req.target = r::shader_target(device);
    return req;
}

// What the scene view compiles beyond its renderer.
std::vector<shaders::CompileRequest> own_requests(r::Device& device) {
    std::vector<shaders::CompileRequest> out;
    if (const std::string ids = viewport_shader("viewport_ids.slang"); !ids.empty())
        for (const char* entry : {"vsIds", "fsIds", "fsIdsGround", "vsIdsSprite", "fsIdsSprite"}) out.push_back(own_request(device, ids, entry));
    if (const std::string gizmos = viewport_shader("viewport_gizmos.slang"); !gizmos.empty())
        for (const char* entry : {"vsGizmo", "fsGizmo", "fsGizmoId"}) out.push_back(own_request(device, gizmos, entry));
    if (const std::string overlay = viewport_shader("viewport_overlay.slang"); !overlay.empty())
        for (const char* entry : {"vsOverlay", "fsOverlay"}) out.push_back(own_request(device, overlay, entry));
    return out;
}

// Everything the scene view compiles as it opens; jage assets derive takes the same list.
std::vector<shaders::CompileRequest> scene_view_requests(renderer::Renderer& renderer, r::Device& device) {
    const std::string view = viewport_shader("viewport.slang"), overlay = viewport_shader("viewport_overlay.slang");
    std::vector<shaders::CompileRequest> all = renderer.view_requests(std::array{std::pair{view, std::string("fsDisplay")}, std::pair{overlay, std::string("fsLayer")},
                                                                                 std::pair{overlay, std::string("fsCover")}, std::pair{overlay, std::string("fsDrawn")}});
    const std::vector<shaders::CompileRequest> own = own_requests(device);
    all.insert(all.end(), own.begin(), own.end());
    std::ranges::move(renderer.stand_in_requests(), std::back_inserter(all));
    return all;
}
JAGE_REGISTER(player::derive_view_shaders, player::DeriveViewShaders{"scene-view", &scene_view_requests});
}  // namespace

bool SceneView::shaders_ready() {
    if (!in_window_ || prepared_ || !renderer_error_.empty() || device_ == nullptr || device_->capabilities().backend == r::Backend::Null) return true;
    if (!jobs::started()) { jobs::start(); started_jobs_ = true; }
    if (!std::exchange(batched_, true)) preparing_ = std::make_unique<shaders::BackgroundBatch>(scene_view_requests(next_renderer().renderer(), *device_), "Prepare shaders", std::function<void(const shaders::CompileRequest&)>{}, true);
    if (preparing_ != nullptr && !preparing_->done()) return false;
    next_renderer().begin("Prepare the scene view");
    prepared_ = starting_->done();
    return prepared_;
}

std::string ViewLoadWatch::slow(const ViewLoads& loads, std::int64_t now) {
    constexpr std::array names{"await_counts.pending", "prefabs_pending", "stencil_pending", "index_under_way", "volumes_wait", "reads_changed_effects", "view_texts_loading", "impostors.loading"};
    const std::array waiting{loads.pending != 0, loads.prefabs != 0, loads.stencil, loads.index, loads.volumes, loads.effects, loads.texts, loads.impostors != 0};
    std::string out;
    for (std::size_t i = 0; i < waiting.size(); ++i) {
        std::int64_t& until = deadlines_[i];
        if (!waiting[i]) until = 0;
        else if (until == 0) until = now + 10'000'000'000;
        else if (until > 0 && now > until) {
            until = -1;
            if (!out.empty()) out += ", ";
            out += names[i];
        }
    }
    return out;
}

void ViewLoadWatch::warn(std::string_view view, std::string_view slow, const renderer::Renderer* r, std::string names, std::string_view scene) {
    if (r != nullptr && names.empty()) {
        std::vector<std::uint64_t> ids;
        std::uint64_t seen = ~std::uint64_t{0};
        if (r->awaited_order(seen, ids)) for (const std::uint64_t id : ids) if (r->awaits_asset(id)) {
            names = assets::AssetId{id}.str();
            break;
        }
    }
    std::string message = "the view has waited over 10 s for ";
    message += slow;
    if (!scene.empty()) { message += " in scene "; message += scene; }
    if (!names.empty()) message += " (" + names + ")";
    core::emit(core::Severity::Warning, view, message);
}

bool ShaderWait::frame(const renderer::Renderer& r, bool holds) {
    const rhi::LazyWork work = r.off_frame_work();
    const bool missed = std::exchange(missing_, holds || work.unfinished != 0);
    // one asked for and made within this frame, or made since it was drawn, is out of its picture as well
    return waiting_ = missing_ || missed || work.asked != std::exchange(asked_, work.asked);
}

bool SceneView::preparing(std::size_t& done, std::size_t& total) const noexcept {
    if (preparing_ == nullptr || prepared_) return false;
    done = preparing_->compiled();
    total = preparing_->total();
    return true;
}

bool SceneView::ensure_renderer(std::string& error, bool wait) {
    if (!s_.has_project()) { error = "no project open"; return false; }
    const std::uint64_t imports = imports_stamp();
    if (renderer_ != nullptr && starting_ == nullptr && project_ == s_.project_folder() && imports != imports_) {
        Imports now = import_dirs();
        if (keeps_bindings(now)) { imports_ = imports; import_dirs_ = std::move(now); }
    }
    // an import the streamer does not replace in place draws from a fresh renderer, as a reopened scene does; the old one draws until it is made
    if (renderer_ != nullptr && project_ == s_.project_folder() && imports != imports_ && in_window_ && !wait) {
        next_renderer().begin("Prepare the scene view");
        if (!starting_->done()) return true;
    }
    if (renderer_ != nullptr && (project_ != s_.project_folder() || imports != imports_ || (stream_ && stream_->terrain_material_changed()))) {
        // an open streamed world binds into the renderer: it opens again on the new one
        if (terrain_editing_ != nullptr) terrain_editing_->lose_release();
        reopen_world_ = stream_ != nullptr && project_ == s_.project_folder() && world_options_ != nullptr;
        if (device_ != nullptr) device_->wait_idle();
        drop_scene();
        graph_.reset();
        drop_awaits();
        drop_targets();
        id_pass_.reset();
        if (systems_ != nullptr) systems_->stop();
        scene_tools_leave();
        picture_ids_.reset();
        programs_.reset();
        drop_renderer();
        prepared_ = false;
        // a running clip preview reads the re-imported clips and rig at its clip and time
        preview_data_->listed.clear();
        preview_data_->targets.clear();
        preview_data_->motions.clear();
        preview_data_->skins.clear();
        preview_data_->file.clear();
        if (preview_.entity.valid()) { preview_data_->waits.emplace(preview_.clip, preview_.time); models_read(); }
    }
    if (renderer_ != nullptr) { reopen_stream(); return true; }
    if (!renderer_error_.empty()) { error = renderer_error_; return false; }
    if (device_ == nullptr) {
        r::DeviceDesc dd;
        dd.name = "jage-editor-viewport";
        own_device_ = r::create_device(dd);
        device_ = own_device_.get();
    }
    if (device_ == nullptr || device_->capabilities().backend == r::Backend::Null) { renderer_error_ = "the scene view needs a native graphics backend"; error = renderer_error_; return false; }
    if (!jobs::started()) { jobs::start(); started_jobs_ = true; }
    renderer::link_renderer_components();
    if (!shaders_ready()) {
        if (!wait) { error.clear(); return false; }
        if (preparing_ != nullptr) preparing_->wait();
        prepared_ = true;
    }
    preparing_.reset();
    const core::BlockingLoad allowed(core::BlockingLoad::Why::HeadlessCommand, !in_window_);
    renderer_ = next_renderer().take(error);
    starting_.reset();
    programs_ = std::move(starting_programs_);
    if (renderer_ == nullptr) { renderer_error_ = "the scene view's renderer: " + error; error = renderer_error_; return false; }
    project_ = s_.project_folder();
    imports_ = imports;
    import_dirs_ = import_dirs();
    settings_ = std::make_unique<renderer::RenderSettings>();
    globals_applied_.clear();
    globals_open_.clear();
    globals_seen_ = 0;
    std::vector<std::string> issues;
    (void)renderer::apply_renderer_json(*renderer_, renderer::project_renderer_json(s_.project()->settings(), nullptr), project_, *settings_, issues);
    // the project's scan runs on a job: a project that turns out to use stencil switches to it in the frame the answer comes
    const std::optional<bool> stencil = settings_->stencil ? std::optional<bool>(true)
                                      : settling_ ? std::optional<bool>(renderer::project_uses_stencil(project_, &s_.project()->settings()))
                                                  : renderer::project_uses_stencil_async(project_, &s_.project()->settings());
    renderer_->configure_stencil(stencil.value_or(false));
    stencil_known_ = stencil.has_value();
    renderer_->set_stencil_awaited(!stencil_known_);
    renderer_->set_sprite_settings(renderer::project_sprite_settings(s_.project()->settings(), &issues));
    sprite_settings_applied_ = s_.sprite_settings_revision();
    follow_features(true);
    scan_flipped();
    for (const std::string& i : issues) s_.log(core::Severity::Warning, "viewport", i);
    settings_->environment_amortised = false;  // an edit shows its environment in the frame it repaints, never a bake's frames later
    renderer_->add_feature(std::make_unique<IdFeature>(*this));
    // a document's meshes and materials bind off the frame: the extract awaits them, this streamer reads and uploads them
    (void)s_.publish_assets(assets_seen_);
    awaits_ = std::make_unique<renderer::StreamedAssets>(*renderer_, *s_.project());
    awaits_->set_follows_scenes(true, false);
    awaits_->set_impostor_grid(*settings_);
    // before the start: the streamer hands it the database it opens
    if (s_.in_window()) renderer_->set_impostors_beside(std::make_shared<renderer::ImpostorsBeside>(*renderer_, *s_.project()));
    watch_models(*awaits_);
    if (std::string aerr; !(s_.in_window() && !platform::batch_mode() ? awaits_->start_beside(aerr) : awaits_->start(aerr))) {
        s_.log(core::Severity::Warning, "viewport", "the scene view's asset streamer did not start, its assets bind on the frame: " + aerr);
        drop_awaits();
    }
    renderer_->set_levels_beside(awaits_ != nullptr && s_.in_window() && !platform::batch_mode());
    route_awaits();
    renderer_->set_shape_source([this](const ecs::World& w, ecs::Entity e, std::span<const schema::StringId> channels, std::span<float> weights) {
        const PreviewData& data = *preview_data_;
        if (preview_.entity.valid() && !s_.playing() && data.clip >= 0 && static_cast<std::size_t>(data.clip) < data.clips.size()) {
            const auto& clip = data.clips[static_cast<std::size_t>(data.clip)];
            if (previewed(w, e)) {
                const auto time = animation::state_sample_time(clip, clip.duration > 0 ? preview_.time / clip.duration : 0.0f, 0);
                constexpr std::string_view prefix = ":BlendShapes.";
                for (std::size_t k = clip.properties.size(); k-- > 0;) {
                    const std::string_view path = clip.properties[k].path;
                    if (!path.starts_with(prefix)) continue;
                    const auto it = std::ranges::find(channels, schema::StringId{core::fnv1a64(path.substr(prefix.size()))});
                    if (it != channels.end()) weights[static_cast<std::size_t>(it - channels.begin())] = animation::sample_property(clip, k, time);
                }
            }
        }
        animation::shape_weights(w, e, channels, weights);
    });
    renderer_->set_pose_source([this](const ecs::World& w, ecs::Entity e, std::uint64_t mesh, std::span<scene::Mat4> bones) { return preview_bones(w, e, mesh, bones) || animation::model_bones(w, e, mesh, bones); });
    renderer_->set_presentation_source([this](const ecs::World& w) {
        if (const auto* shown = preview_worlds(w)) return renderer::Renderer::PresentedFrame{shown, nullptr};
        return scripting::bindings::presented_frame(w);
    });
    renderer_->set_entity_name_source([this](const ecs::World& w, ecs::Entity e) { return s_.object_name(w, e); });
    graph_ = std::make_unique<rg::Graph>(*device_);
    graph_->set_gpu_timing(rg::GpuTiming::On);
    view_camera_ = std::make_unique<renderer::ExtractedCamera>();
    renderer_->set_checks_follow(s_.in_window());
    if (s_.in_window()) renderer_->set_threaded_pipelines(true, 0);
    renderer_->set_sky_beside(s_.in_window() && !platform::batch_mode());
    reopen_stream();
    return true;
}

bool SceneView::start_stream(std::unique_ptr<player::PreparedWorld> prepared, std::string& error) {
    if (prepared == nullptr) {
        // no window waits for it: made here
        const core::BlockingLoad allowed(core::BlockingLoad::Why::HeadlessCommand, !s_.open_world_in_background);
        const core::LoadWait here("a streamed world's start");
        if (!s_.settle_work(error, world_name_)) { error = "world " + world_name_ + ": " + error; return false; }
        prepared = std::make_unique<player::PreparedWorld>();
        s_.mark_files(*prepared);
        const player::WorldStartDesc desc{.project = s_.project(), .world = world_name_, .pack_wait_seconds = 0, .leave_out_newer = true};
        const bool made = player::prepare_world(desc, *prepared, error);
        s_.world_busy = prepared->pack.busy;
        if (!made) { error = "world " + world_name_ + ": " + error; return false; }
    }
    stream_world_ = std::make_unique<ecs::World>();
    scripting::track_world(*stream_world_);  // a build that changes a component's fields takes its rows along
    stream_ = std::make_unique<StreamedWorld>(s_);
    if (!stream_->start(std::move(*prepared), *stream_world_, *renderer_, *world_options_, error)) { drop_scene(true); return false; }
    if (stream_->terrain_block.set) terrain_editing_ = std::make_unique<TerrainEditing>(s_, *stream_, *stream_world_);
    route_awaits();
    return true;
}

void SceneView::reopen_stream() {
    if (!reopen_world_) return;
    std::string error;
    if (s_.world_editing() == nullptr || s_.world_editing()->world != world_name_) { reopen_world_ = false; return; }
    const StateMarksScope as_caller(s_.world_editing()->caller);
    std::unique_ptr<player::PreparedWorld> prepared = s_.take_prepared_world(world_name_);
    if (prepared == nullptr && s_.open_world_in_background) {
        if (s_.world_checking() || s_.prepare_world_open(world_name_, {}, error)) return;
    }
    reopen_world_ = false;
    if ((prepared == nullptr && !error.empty()) || !start_stream(std::move(prepared), error))
        s_.log(core::Severity::Warning, "viewport", "the world " + world_name_ + " did not open again on the new renderer: " + error);
}

bool SceneView::draws_terrain() const noexcept { return showing_stream() && stream_->terrain.terrain != nullptr; }

bool SceneView::ensure_targets(std::string& error) {
    if (display_.valid() && stats_.width == width_ && stats_.height == height_) return true;
    if (display_.valid()) device_->wait_idle();
    drop_targets();
    r::TextureDesc d;
    d.width = width_; d.height = height_;
    d.format = r::Format::RGBA8Unorm;
    d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
    d.name = "editor-viewport";
    display_ = device_->create_texture(d);
    if (!id_pass_) id_pass_ = std::make_unique<IdPass>(*device_, *renderer_, std::shared_ptr<IdPrograms>(programs_, &programs_->ids));
    if (!display_.valid() || !id_pass_->resize(width_, height_, error)) { drop_targets(); error = "the scene view's targets were not created"; return false; }
    stats_.width = width_; stats_.height = height_;
    has_rendered_ = false;
    return true;
}

namespace {
// One entry of a shader of the editor compiled for the device, its bindings read back.
bool compile_entry(r::Device& device, const char* source, const char* entry, r::ShaderStage stage, const char* name, std::unique_ptr<r::ShaderObject>& object, std::vector<r::ShaderBinding>& bindings, std::deque<shaders::CompileResult>& keep, std::string& error) {
    const std::string file = viewport_shader(source);
    if (file.empty()) { error = "engine/editor/shaders/" + std::string(source) + " not found"; return false; }
    const shaders::CompileRequest req = own_request(device, file, entry);
    const shaders::UncheckedAnswers for_a_frame;
    keep.push_back(shaders::compile(req));
    const shaders::CompileResult& res = keep.back();
    if (!res.ok) { error = std::string(source) + " " + entry + ": " + res.diagnostics; return false; }
    bindings.clear();
    for (const shaders::Binding& b : res.bindings) bindings.push_back(r::ShaderBinding{b.name, kind_of(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = stage;
    sd.code = res.code;
    sd.entry = shaders::entry_function_name(entry);
    sd.bindings = bindings;
    sd.code_hash = res.key;
    sd.name = name;
    object = device.create_shader(sd);
    if (object == nullptr) { error = std::string(source) + " " + entry + ": create_shader failed"; return false; }
    return true;
}
}  // namespace

IdPass::~IdPass() { drop_targets(); }

void IdPass::drop_targets() {
    if (ids_.valid()) device_->destroy(ids_);
    if (depth_tex_.valid()) device_->destroy(depth_tex_);
    if (cover_tex_.valid()) device_->destroy(cover_tex_);
    ids_ = {}; depth_tex_ = {}; cover_tex_ = {};
    ids_state_ = depth_state_ = cover_state_ = r::ResourceState::Common;
}

bool IdPass::resize(std::uint32_t width, std::uint32_t height, std::string& error) {
    if (width_ == width && height_ == height && ids_.valid() && depth_tex_.valid()) return true;
    drop_targets();
    width_ = width; height_ = height;
    r::TextureDesc d;
    d.width = width; d.height = height;
    r::TextureDesc i = d;
    i.format = r::Format::R32Uint;
    i.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    i.name = "editor-viewport-ids";
    ids_ = device_->create_texture(i);
    r::TextureDesc dt = d;
    dt.format = r::Format::R32Float;
    dt.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
    dt.name = "editor-viewport-depth";
    depth_tex_ = device_->create_texture(dt);
    if (ids_.valid() && depth_tex_.valid()) return true;
    drop_targets();
    error = "the id pass targets were not created";
    return false;
}

struct IdPrograms::Made {
    r::GraphicsPipelineDesc desc;
    r::VertexAttribute attribute;
    r::VertexBufferLayout buffer;
    r::PipelineHandle handle;
    r::OffFrameBuild build;
};

IdPrograms::IdPrograms(r::Device& device) : device_(&device) {}

IdPrograms::~IdPrograms() {
    finish();
    for (auto& [key, m] : pipelines_) if (m != nullptr && m->handle.valid()) device_->destroy(m->handle);
}

void IdPrograms::finish() const {
    for (const auto& [key, m] : pipelines_) if (m != nullptr) m->build.wait();
}

bool IdPrograms::make(std::string& error) {
    if (made_) return true;
    if (failed_) { error = "the id pass's shaders did not compile"; return false; }
    const auto build = [&](const char* entry, r::ShaderStage stage, std::unique_ptr<r::ShaderObject>& object, std::vector<r::ShaderBinding>& bindings) {
        if (!compile_entry(*device_, "viewport_ids.slang", entry, stage, "editor-viewport-ids", object, bindings, compiled_, error)) return false;
        std::array<std::uint32_t, 2>& slots = std::string_view(entry) == "vsIdsSprite" ? sprite_slots_ : slots_;
        if (stage == r::ShaderStage::Vertex)
            for (const r::ShaderBinding& b : bindings) {
                if (b.name == "gStore") slots[0] = b.slot;
                if (b.name == "gSelected") slots[1] = b.slot;
            }
        return true;
    };
    made_ = build("vsIds", r::ShaderStage::Vertex, vs_, vs_bindings_) && build("fsIds", r::ShaderStage::Fragment, fs_, fs_bindings_) && build("fsIdsGround", r::ShaderStage::Fragment, fs_ground_, fs_ground_bindings_) &&
            build("vsIdsSprite", r::ShaderStage::Vertex, sprite_vs_, sprite_vs_bindings_) && build("fsIdsSprite", r::ShaderStage::Fragment, sprite_fs_, sprite_fs_bindings_);
    failed_ = !made_;
    bool waits = false;
    if (made_) for (const bool ground : {false, true}) (void)pipeline(nullptr, 0, false, false, 0, false, ground, waits);
    return made_;
}

ViewPrograms::~ViewPrograms() {
    for (const auto& item : gizmo_buffers) if (item.second.handle.valid()) device_->destroy(item.second.handle);
    if (gizmo_id.valid()) device_->destroy(gizmo_id);
    if (gizmo_wire.valid()) device_->destroy(gizmo_wire);
    if (gizmo.valid()) device_->destroy(gizmo);
    if (overlay.valid()) device_->destroy(overlay);
}

bool ViewPrograms::make_gizmos(std::string& error) {
    if (gizmo.valid() && gizmo_wire.valid() && gizmo_id.valid()) return true;
    if (gizmo_failed_) { error = "the Scene gizmo pipeline is unavailable"; return false; }
    gizmo_failed_ = true;
    auto build = [&](const char* entry, r::ShaderStage stage, std::size_t n) {
        return compile_entry(*device_, "viewport_gizmos.slang", entry, stage, "editor-gizmos", gizmo_shaders_[n], gizmo_bindings_[n], compiled_, error);
    };
    if (!build("vsGizmo", r::ShaderStage::Vertex, 0) || !build("fsGizmo", r::ShaderStage::Fragment, 1) ||
        !build("fsGizmoId", r::ShaderStage::Fragment, 2)) return false;
    for (const auto& b : gizmo_bindings_[0]) {
        if (b.name == "gPrimitives") primitive_slot = b.slot;
        if (b.name == "gPoses") pose_slot = b.slot;
    }
    r::GraphicsPipelineDesc pd;
    pd.topology = r::PrimitiveTopology::TriangleStrip;
    pd.vertex = gizmo_shaders_[0].get();
    pd.fragment = gizmo_shaders_[1].get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 1;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.blend[0].enabled = true;
    pd.blend[0].src_color = pd.blend[0].src_alpha = r::BlendFactor::One;
    pd.blend[0].dst_color = pd.blend[0].dst_alpha = r::BlendFactor::OneMinusSrcAlpha;
    pd.name = "editor-gizmos";
    gizmo = device_->create_graphics_pipeline(pd);
    pd.name = "editor-gizmo-wires";
    pd.blend[0].dst_color = pd.blend[0].dst_alpha = r::BlendFactor::One;
    pd.blend[0].color_op = pd.blend[0].alpha_op = r::BlendOp::Max;
    gizmo_wire = device_->create_graphics_pipeline(pd);
    pd.fragment = gizmo_shaders_[2].get();
    pd.color_formats[0] = r::Format::R32Uint;
    pd.blend[0] = {};
    pd.name = "editor-gizmo-ids";
    gizmo_id = device_->create_graphics_pipeline(pd);
    gizmo_failed_ = !gizmo.valid() || !gizmo_wire.valid() || !gizmo_id.valid();
    if (gizmo_failed_) error = "the Scene gizmo pipelines could not be made";
    return !gizmo_failed_;
}

namespace {
struct GizmoPose {
    float x[4], y[4], z[4];
    std::uint32_t visible, owner, selected, pad;
};
struct GizmoPush {
    float right[4], up[4], forward[4], size[2], scale[2];
    std::uint32_t depth, ground, has, picking;
    float depth_offset, pad[3];
};
static_assert(sizeof(GizmoPose) == 64 && sizeof(GizmoPush) == 96);
struct GizmoBuffers {
    r::BufferHandle primitives, poses;
    std::uint32_t first, count;
    bool pickable, wires;
    bool ids_only = false, on_top = false;
};

renderer::Renderer::PostProgram* view_program(renderer::Renderer& renderer, const char* entry, std::string& error);

template<class T>
std::span<const std::uint8_t> gizmo_bytes(const std::vector<T>& data) {
    return {reinterpret_cast<const std::uint8_t*>(data.data()), data.size() * sizeof(T)};
}
}  // namespace

void SceneView::record_gizmos(rg::Graph& graph, rg::TextureId display, const GizmoBatches& frame,
                              std::uint32_t w, std::uint32_t h, rg::TextureId depth, rg::TextureId ground, rg::TextureId ids, const float* scale,
                              std::vector<std::uint64_t>& entities) {
    std::string error;
    if (!programs_->make_gizmos(error)) {
        if (!gizmo_failed_) s_.log(core::Severity::Error, "viewport", error);
        gizmo_failed_ = true;
        return;
    }
    auto& buffers = programs_->gizmo_buffers;
    const auto turn = programs_->gizmo_turn;
    GizmoPush push{};
    const Camera& camera = frame.camera;
    float eye[3];
    camera_axes(camera, push.right, push.up, push.forward);
    camera_render_eye(camera, eye);
    if (display.valid()) {
        // Game Pixels measures depth from the game camera without the editor's orthographic pullback.
        gizmo_depth_offset_ = camera.mode_2d ? view_camera_->world.m[14] - eye[2] : 0;
        push.depth_offset = gizmo_depth_offset_;
    }
    push.size[0] = static_cast<float>(w);
    push.size[1] = static_cast<float>(h);
    push.right[3] = 0.5f * push.size[1] / (camera.orthographic ? camera.ortho_size : std::tan(camera.fov * kPi / 360));
    push.up[3] = camera.orthographic ? camera.ortho_size : 0;
    push.forward[3] = scale_;
    push.scale[0] = scale[0];
    push.scale[1] = scale[1];
    push.has = (depth.valid() ? 1u : 0u) | (ground.valid() ? 2u : 0u) | (wanted() && !picture_ ? 4u : 0u);
    std::vector<GizmoBuffers> draws;
    std::vector<GizmoPose> poses, badge_poses;
    struct Badge { const GizmoPrimitive* primitive; std::uint32_t row; float depth; };
    std::vector<Badge> badges;
    entities.clear();
    if (ids.valid()) {
        const auto signs = scripting::bindings::ui_scene_signs(*renderer_);
        if (!signs.empty()) {
            auto locked = marked_entities(s_.edit_marks.locked);
            std::sort(locked.begin(), locked.end());
            std::vector<const ui::WorldTextRect*> ordered;
            for (const auto& sign : signs) if (!std::binary_search(locked.begin(), locked.end(), sign.entity)) ordered.push_back(&sign);
            const auto distance = [&](const ui::WorldTextRect* sign) {
                const auto& a = sign->corners[0];
                const auto& b = sign->corners[2];
                return (a.x+b.x)*push.forward[0] + (a.y+b.y)*push.forward[1] + (a.z+b.z)*push.forward[2];
            };
            std::stable_sort(ordered.begin(), ordered.end(), [&](const auto* a, const auto* b) {
                return a->on_top != b->on_top ? b->on_top : distance(a) > distance(b);
            });
            std::vector<GizmoPrimitive> faces;
            std::uint32_t tested = 0;
            for (const auto* sign : ordered) {
                const auto owner = 0xc0000000u | static_cast<std::uint32_t>(entities.size());
                entities.push_back(sign->entity);
                const auto row = static_cast<std::uint32_t>(poses.size());
                poses.push_back({{1,0,0,-eye[0]}, {0,1,0,-eye[1]}, {0,0,1,-eye[2]}, 1, owner, 0, 0});
                const auto& q = sign->corners;
                faces.push_back({q[0], 1, q[1], 0xffffffff, q[2], row, GizmoKind::Triangle, 1});
                faces.push_back({q[0], 1, q[2], 0xffffffff, q[3], row, GizmoKind::Triangle, 1});
                if (!sign->on_top) tested += 2;
            }
            if (!faces.empty()) {
                const auto geometry = renderer_->upload_frame_buffer(gizmo_bytes(faces), r::BufferUsage::Storage, "editor-sign-bounds");
                const auto matrices = renderer_->upload_frame_buffer(gizmo_bytes(poses), r::BufferUsage::Storage, "editor-sign-poses");
                const auto count = static_cast<std::uint32_t>(faces.size());
                if (geometry.valid() && matrices.valid()) {
                    if (tested) draws.push_back({geometry, matrices, 0, tested, true, false, true});
                    if (count > tested) draws.push_back({geometry, matrices, tested, count-tested, true, false, true, true});
                }
            }
        }
    }
    for (const auto* b : frame.drawn) {
        if (std::none_of(b->instances.begin(), b->instances.end(), [](const auto& i) { return i.visible; })) continue;
        poses.clear();
        for (const auto& i : b->instances) {
            const float* m = i.world.m;
            std::uint32_t owner = 0;
            // A mask marker shares the click with the stencilled sprite. Its anchor picks it without replacing the sprite's id.
            if (!(i.flags & GizmoLocked) && !(b->drawer == "Scene" && i.type == "SpriteMask")) {
                if (i.id.valid()) owner = 0x80000000u | i.id.value;
                else if (i.entity) {
                    owner = 0xc0000000u | static_cast<std::uint32_t>(entities.size());
                    entities.push_back(i.entity);
                }
            }
            poses.push_back({{m[0],m[4],m[8],m[12]-eye[0]}, {m[1],m[5],m[9],m[13]-eye[1]}, {m[2],m[6],m[10],m[14]-eye[2]},
                             i.visible ? 1u : 0u, owner, (i.flags & GizmoSelected) ? 1u : 0u, 0});
        }
        const auto count = b->lines + b->faces;
        for (std::size_t n = count; n < b->primitives.size(); ++n) {
            const auto& p = b->primitives[n];
            if (p.kind == GizmoKind::Outline || !poses[p.row].visible || (p.kind == GizmoKind::Label && !p.pickable)) continue;
            const bool field = p.kind >= GizmoKind::Point;
            if (field && (!poses[p.row].selected || !poses[p.row].owner || !b->instances[p.row].id.valid() || s_.playing())) continue;
            const auto at = b->instances[p.row].world.transform_point(p.a);
            const float distance = (at.x-eye[0])*push.forward[0] + (at.y-eye[1])*push.forward[1] + (at.z-eye[2])*push.forward[2];
            badges.push_back({&p, static_cast<std::uint32_t>(badge_poses.size()), distance});
            badge_poses.push_back(poses[p.row]);
            if (field) {
                badge_poses.back().owner = 0xe0000000u | static_cast<std::uint32_t>(entities.size());
                entities.push_back(0xffffffff00000000ull | b->instances[p.row].id.value);
            }
        }
        if (!count) continue;
        const auto bytes = gizmo_bytes(b->primitives).first(count * sizeof(GizmoPrimitive));
        r::BufferHandle geometry;
        if (b->transient) {
            geometry = renderer_->upload_frame_buffer(bytes, r::BufferUsage::Storage, "editor-gizmo-live");
        } else {
            auto& held = buffers[b->revision];
            held.turn = turn;
            if (!held.handle.valid()) {
                r::BufferDesc desc;
                desc.name = "editor-gizmo-geometry";
                desc.usage = r::BufferUsage::Storage;
                desc.size = bytes.size();
                desc.memory = r::MemoryKind::Upload;
                held.handle = device_->create_buffer(desc, bytes);
            }
            geometry = held.handle;
        }
        const auto matrices = renderer_->upload_frame_buffer(gizmo_bytes(poses), r::BufferUsage::Storage, "editor-gizmo-poses");
        if (!geometry.valid() || !matrices.valid()) continue;
        if (b->lines) draws.push_back({geometry, matrices, 0, b->lines, b->pickable, true});
        if (b->faces) draws.push_back({geometry, matrices, b->lines, b->faces, b->pickable, false});
    }
    std::stable_partition(draws.begin(), draws.end(), [](const auto& d) { return d.wires; });
    if (!badges.empty()) {
        std::stable_sort(badges.begin(), badges.end(), [&](const Badge& a, const Badge& b) {
            const bool ha = a.primitive->kind >= GizmoKind::Point, hb = b.primitive->kind >= GizmoKind::Point;
            if (ha != hb) return hb;
            const auto sa = badge_poses[a.row].selected, sb = badge_poses[b.row].selected;
            return sa != sb ? sa < sb : a.depth > b.depth;
        });
        std::vector<GizmoPrimitive> sorted;
        sorted.reserve(badges.size());
        bool pickable = false;
        for (const auto& badge : badges) {
            sorted.push_back(*badge.primitive);
            sorted.back().row = badge.row;
            if (sorted.back().kind >= GizmoKind::Point) sorted.back().pickable = 1;
            pickable |= sorted.back().pickable != 0;
        }
        const auto geometry = renderer_->upload_frame_buffer(gizmo_bytes(sorted), r::BufferUsage::Storage, "editor-gizmo-badges");
        const auto matrices = renderer_->upload_frame_buffer(gizmo_bytes(badge_poses), r::BufferUsage::Storage, "editor-badge-poses");
        if (geometry.valid() && matrices.valid()) draws.push_back({geometry, matrices, 0, static_cast<std::uint32_t>(sorted.size()), pickable, false});
    }
    if (display.valid()) ++programs_->gizmo_turn;
    if (display.valid()) std::erase_if(buffers, [&](const auto& item) {
        if (item.second.turn == turn) return false;
        if (item.second.handle.valid()) device_->destroy(item.second.handle);
        return true;
    });
    if (draws.empty()) return;
    const auto pass = [&](rg::TextureId target, bool pick, bool wires) {
        if (!target.valid()) return;
        rg::PassDesc p;
        p.name = pick ? "editor-gizmo-ids" : wires ? "editor-gizmos" : "editor-gizmo-faces";
        rg::PassAttachment attachment;
        attachment.texture = target;
        attachment.load = wires ? r::LoadOp::Clear : r::LoadOp::Load;
        attachment.store = r::StoreOp::Store;
        attachment.clear[0] = attachment.clear[1] = attachment.clear[2] = attachment.clear[3] = 0;
        p.colors = {attachment};
        if (depth.valid()) p.reads.push_back({depth, rg::Access::ShaderRead});
        if (ground.valid()) p.reads.push_back({ground, rg::Access::ShaderRead});
        push.picking = pick ? 1u : 0u;
        p.execute = [programs = programs_, dev = device_, w, h, depth, ground, draws, push, wires](rg::PassContext& ctx) {
            auto params = push;
            params.depth = depth.valid() ? dev->bindless_index(ctx.texture(depth)) : 0;
            params.ground = ground.valid() ? dev->bindless_index(ctx.texture(ground)) : params.depth;
            if (!depth.valid()) params.depth = params.ground;
            ctx.list.set_viewport(r::Viewport{0,0,static_cast<float>(w),static_cast<float>(h),0,1});
            ctx.list.set_scissor(r::Rect{0,0,w,h});
            ctx.list.set_pipeline(params.picking ? programs->gizmo_id : wires ? programs->gizmo_wire : programs->gizmo);
            for (const auto& draw : draws) {
                if (params.picking ? !draw.pickable : draw.ids_only || draw.wires != wires) continue;
                params.has = (draw.on_top ? 0u : push.has) | (draw.first << 3);
                ctx.list.push_constants({reinterpret_cast<const std::uint8_t*>(&params), sizeof params});
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, programs->primitive_slot, draw.primitives, 0);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, programs->pose_slot, draw.poses, 0);
                ctx.list.draw(4, draw.count, 0, 0);
            }
        };
        (void)graph.add_pass(std::move(p));
    };
    if (display.valid() && std::any_of(draws.begin(), draws.end(), [](const auto& d) { return d.wires; })) {
        auto* program = view_program(*renderer_, "fsLayer", error);
        if (!program) {
            if (!gizmo_failed_) s_.log(core::Severity::Error, "viewport", error);
            gizmo_failed_ = true;
            return;
        }
        r::TextureDesc desc;
        desc.width = w;
        desc.height = h;
        desc.format = r::Format::RGBA8Unorm;
        desc.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        desc.name = "editor-gizmo-wires";
        const auto layer = graph.create_texture(desc);
        pass(layer, false, true);
        renderer_->add_fullscreen_pass(graph, "editor-gizmo-layer", program, {layer}, display, w, h, [](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
            const std::uint32_t data[8] = {0, 0, idx[0], 0, 0, 0, 0, 0};
            std::memcpy(out, data, sizeof data);
            return sizeof data;
        }, {}, true);
    }
    if (std::any_of(draws.begin(), draws.end(), [](const auto& d) { return !d.wires && !d.ids_only; })) pass(display, false, false);
    if (std::any_of(draws.begin(), draws.end(), [](const auto& d) { return d.pickable; })) pass(ids, true, false);
}

struct SceneLabels {
    explicit SceneLabels(r::Device& device) : canvas(device) {}

    struct Sheet {
        std::uint64_t id;
        ui::WorldFonts resources;
        ui::Document doc;
        ui::Painter painter;
        ui::LabelLayer layer;

        Sheet(ecs::World& world, ui::WorldFonts fonts)
            : id(world.id()), resources(std::move(fonts)), painter(resources.fonts), layer(world, doc, scripting::bindings::ui_label_settings()) {
            doc.set_localization(resources.terms);
            doc.set_measure(painter.measure());
        }
    };
    ui::CanvasRenderer canvas;
    ui::DrawList list;
    std::unique_ptr<Sheet> sheet;
    bool waiting = false;

    void record(rg::Graph& graph, rg::TextureId target, renderer::Renderer& renderer, ecs::World& world, const renderer::RenderSettings& rs,
                std::uint32_t width, std::uint32_t height, float scale, bool settle) {
        auto resources = scripting::bindings::ui_scene_fonts(renderer);
        if (!sheet || sheet->id != world.id() || sheet->resources.fonts != resources.fonts || sheet->resources.terms != resources.terms) {
            sheet = std::make_unique<Sheet>(world, resources);
            canvas.share_textures(resources.pages);
        }
        auto& fonts = *resources.fonts;
        fonts.place_finished();
        const auto w = ui::layout_extent(width, scale), h = ui::layout_extent(height, scale);
        sheet->doc.set_size(static_cast<float>(w), static_cast<float>(h));
        sheet->doc.set_pixel_grid(scale);
        if (settle) sheet->layer.settle();
        sheet->layer.update_labels(*rs.view, rs, 1.0f / 60);
        if (fonts.clock() == ui::GlyphClock::Fixed) fonts.settle();
        auto& pages = *resources.pages;
        pages.take_atlases(fonts);
        pages.sync_glyphs(fonts);
        if (fonts.clock() == ui::GlyphClock::Fixed && pages.glyphs_pending()) pages.settle();
        sheet->painter.paint(sheet->doc, list);
        pages.sync_glyphs(fonts);
        waiting = sheet->painter.texts_waiting() != 0 || pages.glyphs_pending();
        canvas.begin_frame();
        rg::PassDesc pass;
        pass.name = "editor-world-labels";
        rg::PassAttachment ink;
        ink.texture = target;
        ink.load = r::LoadOp::Load;
        ink.store = r::StoreOp::Store;
        pass.colors = {ink};
        pass.prologue = [&pages](rg::PassContext& ctx) { (void)pages.record(ctx.list, r::FrameUploads::Mode::Bounded); };
        pass.execute = [this, w, h, width, height](rg::PassContext& ctx) { canvas.render(list, ctx.list, w, h, width, height); };
        (void)graph.add_pass(std::move(pass));
    }
};

renderer::RendererStart& SceneView::next_renderer() {
    if (starting_ != nullptr) return *starting_;
    starting_ = std::make_unique<renderer::RendererStart>(*device_);
    starting_programs_ = std::make_shared<ViewPrograms>(*device_);
    starting_->also([programs = starting_programs_, device = device_, window = in_window_](renderer::Renderer& r) {
        programs->labels = std::make_shared<SceneLabels>(*device);
        if (!window) return;
        programs->make(r);
        (void)r.make_stand_in_surfaces();
        player::log_own_shaders(*device);
    });
    return *starting_;
}

bool ViewPrograms::make_overlay(std::string& error) {
    if (overlay.valid()) return true;
    if (!compile_entry(*device_, "viewport_overlay.slang", "vsOverlay", r::ShaderStage::Vertex, "editor-viewport-overlay", overlay_vs_, overlay_vs_bindings_, compiled_, error) ||
        !compile_entry(*device_, "viewport_overlay.slang", "fsOverlay", r::ShaderStage::Fragment, "editor-viewport-overlay", overlay_fs_, overlay_fs_bindings_, compiled_, error)) return false;
    for (const r::ShaderBinding& b : overlay_vs_bindings_) if (b.name == "gOverlay") overlay_slot = b.slot;
    r::GraphicsPipelineDesc pd;
    pd.vertex = overlay_vs_.get();
    pd.fragment = overlay_fs_.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 1;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.blend[0].enabled = true;
    pd.blend[0].dst_color = pd.blend[0].dst_alpha = r::BlendFactor::One;
    pd.blend[0].color_op = pd.blend[0].alpha_op = r::BlendOp::Max;
    pd.name = "editor-viewport-overlay";
    overlay = device_->create_graphics_pipeline(pd);
    if (!overlay.valid()) error = "the overlay's pipeline was not made";
    return overlay.valid();
}

namespace {
// The full-screen programs of the view's own passes; the renderer keeps them.
renderer::Renderer::PostProgram* view_program(renderer::Renderer& renderer, const char* entry, std::string& error) {
    const std::string_view name = entry;
    const bool display = name == "fsDisplay", layer = name == "fsLayer";
    return renderer.fullscreen_program(viewport_shader(display ? "viewport.slang" : "viewport_overlay.slang"), entry, display || layer ? r::Format::RGBA8Unorm : r::Format::R32Float, 1,
                                       layer ? renderer::Renderer::Blend::Premultiplied : renderer::Renderer::Blend::None, error);
}
}  // namespace

void ViewDisplay::make(renderer::Renderer& renderer) {
    renderer.prepare_upscale(renderer::RenderScaleFilter::Bilinear);
    program = view_program(renderer, "fsDisplay", error);
    if (program != nullptr) (void)renderer::Renderer::pipeline_of(*program);
}

void ViewDisplay::record(renderer::Renderer& renderer, rg::Graph& g, rg::TextureId src, rg::TextureId dst,
                         std::uint32_t width, std::uint32_t height) const {
    DisplayParams params{};
    params.size[0] = static_cast<float>(width); params.size[1] = static_cast<float>(height);
    params.size[2] = 1.0f / params.size[0]; params.size[3] = 1.0f / params.size[1];
    const rg::BufferId pb = renderer.frame_constants(g, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params), sizeof params), "editor-view-display");
    const std::uint32_t point = renderer.sampler_index(false, false);
    renderer.add_fullscreen_pass(g, "editor-view-display", program, {src, src, src, src}, dst, width, height, [point](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
        const std::uint32_t push[5] = {idx[0], idx[1], idx[2], idx[3], point};
        std::memcpy(out, push, sizeof push);
        return sizeof push;
    }, pb);
}

void ViewPrograms::make(renderer::Renderer& renderer) {
    std::string error;  // the pass that misses one says why
    renderer.prepare_upscale(renderer::RenderScaleFilter::Bilinear);  // a scene without HDR goes into the view's half-float target through it
    for (const char* entry : {"fsDisplay", "fsLayer", "fsCover", "fsDrawn"})
        if (const renderer::Renderer::PostProgram* program = view_program(renderer, entry, error); program != nullptr) (void)renderer::Renderer::pipeline_of(*program);
    renderer.prepare_upscale(renderer::RenderScaleFilter::Bicubic);  // Auto's scale falls below 1 on any frame
    renderer.prepare_clear_fog();  // the sky goes at any click
    (void)ids.make(error);
    (void)make_overlay(error);
    (void)make_gizmos(error);
    renderer.make_physical_sky();
}

void SceneView::set_overlay(std::vector<OverlayMark> marks, std::uint32_t width, std::uint32_t height) {
    const std::uint64_t hash = core::xxh64(marks.data(), marks.size() * sizeof(OverlayMark));
    if (hash == overlay_hash_ && marks.size() == overlay_.size() && width == overlay_width_ && height == overlay_height_) return;
    overlay_ = std::move(marks);
    overlay_hash_ = hash;
    overlay_width_ = width;
    overlay_height_ = height;
    ++overlay_changes_;
}

void SceneView::drop_programs() {
    programs_.reset();
    overlay_failed_ = gizmo_failed_ = false;
}

// The panel's marks over the display image, against the id pass's depth and a streamed world's terrain.
void SceneView::record_overlay(rg::Graph& g, rg::TextureId display) {
    if (overlay_.empty() || overlay_width_ != width_ || overlay_height_ != height_ || (!depth_.valid() && !ground_.valid()) || overlay_failed_) return;
    std::string error;
    if (!programs_->make_overlay(error)) { overlay_failed_ = true; s_.log(core::Severity::Error, "viewport", error); return; }
    renderer::Renderer::PostProgram* program = view_program(*renderer_, "fsLayer", error);
    if (program == nullptr) { overlay_failed_ = true; s_.log(core::Severity::Error, "viewport", error); return; }
    r::TextureDesc ld;
    ld.width = width_; ld.height = height_;
    ld.format = r::Format::RGBA8Unorm;
    ld.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    ld.name = "editor-viewport-overlay";
    const rg::TextureId layer = g.create_texture(ld);
    const r::BufferHandle marks = renderer_->upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(overlay_.data()), overlay_.size() * sizeof(OverlayMark)), r::BufferUsage::Storage, "editor-viewport-overlay");
    rg::PassDesc p;
    p.name = "editor-viewport-overlay";
    rg::PassAttachment a;
    a.texture = layer;
    a.load = r::LoadOp::Clear;
    a.store = r::StoreOp::Store;
    a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 0;
    p.colors = {a};
    if (depth_.valid()) p.reads.push_back(rg::ResourceUse{depth_, rg::Access::ShaderRead});
    if (ground_.valid()) p.reads.push_back(rg::ResourceUse{ground_, rg::Access::ShaderRead});
    p.execute = [pipe = programs_->overlay, slot = programs_->overlay_slot, marks, count = static_cast<std::uint32_t>(overlay_.size()), w = width_, h = height_, depth = depth_, ground = ground_, gx = ground_scale_[0], gy = ground_scale_[1], dev = device_](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        ctx.list.set_pipeline(pipe);
        ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot, marks, 0);
        struct { float size[2]; std::uint32_t depth, ground; float ground_scale[2]; std::uint32_t has, pad; } push{{static_cast<float>(w), static_cast<float>(h)}, 0, 0, {gx, gy}, (depth.valid() ? 1u : 0u) | (ground.valid() ? 2u : 0u), 0};
        push.ground = ground.valid() ? dev->bindless_index(ctx.texture(ground)) : dev->bindless_index(ctx.texture(depth));
        push.depth = depth.valid() ? dev->bindless_index(ctx.texture(depth)) : push.ground;
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        ctx.list.draw(count * 6, 1, 0, 0);
    };
    (void)g.add_pass(std::move(p));
    renderer_->add_fullscreen_pass(g, "editor-viewport-layer", program, {layer}, display, width_, height_, [](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
        const std::uint32_t push[8] = {0, 0, idx[0], 0, 0, 0, 0, 0};
        std::memcpy(out, push, sizeof push);
        return sizeof push;
    }, {}, true);
}

rg::TextureId IdPass::record_cover(rg::Graph& g, rg::TextureId ground, const float* ground_scale) {
    const auto water = renderer_->water_depth(g);
    if ((!ground.valid() && !water.valid()) || !depth_.valid()) return {};
    std::string error;
    renderer::Renderer::PostProgram* program = view_program(*renderer_, "fsCover", error);
    if (program == nullptr) return {};
    if (!cover_tex_.valid()) {
        r::TextureDesc cd;
        cd.width = width_; cd.height = height_;
        cd.format = r::Format::R32Float;
        cd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        cd.name = "editor-viewport-cover";
        cover_tex_ = device_->create_texture(cd);
        cover_state_ = r::ResourceState::Common;
        if (!cover_tex_.valid()) return {};
    }
    const rg::TextureId cover = g.import_texture(cover_tex_, cover_state_, "editor-viewport-cover");
    const std::uint32_t has = 1u | (ground.valid() ? 2u : 0u) | (water.valid() ? 4u : 0u);
    renderer_->add_fullscreen_pass(g, "editor-viewport-cover", program, {depth_, ground.valid() ? ground : depth_, water.valid() ? water : depth_}, cover, width_, height_, [gx = ground_scale[0], gy = ground_scale[1], has](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
        const std::uint32_t push[8] = {0, 0, idx[0], idx[1], std::bit_cast<std::uint32_t>(gx), std::bit_cast<std::uint32_t>(gy), has, idx[2]};
        std::memcpy(out, push, sizeof push);
        return sizeof push;
    });
    g.export_resource(cover, r::ResourceState::CopySource);
    return cover;
}

bool SceneView::drawn_from_here() const noexcept {
    const Camera& c = s_.camera;
    return c.x == drawn_camera_.x && c.y == drawn_camera_.y && c.z == drawn_camera_.z && c.yaw == drawn_camera_.yaw && c.pitch == drawn_camera_.pitch && c.fov == drawn_camera_.fov && c.orthographic == drawn_camera_.orthographic && c.ortho_size == drawn_camera_.ortho_size;
}

void SceneView::want_drawn() {
    if (drawn_readback_.valid() && drawn_from_here()) return;  // it is on its way
    drawn_.clear();
    drawn_wanted_ = true;
}

// The linear depth point-sampled to at most 1280 pixels a row and copied to a buffer the CPU reads once its frame is done.
void SceneView::record_drawn(rg::Graph& g) {
    if (!std::exchange(drawn_wanted_, false) || !linear_.valid()) return;
    std::string error;
    renderer::Renderer::PostProgram* program = view_program(*renderer_, "fsDrawn", error);
    if (program == nullptr) { s_.log(core::Severity::Warning, "viewport", error); return; }
    const std::uint32_t step = std::max(1u, (linear_width_ + 1279) / 1280);
    drawn_width_ = std::max(1u, linear_width_ / step);
    drawn_height_ = std::max(1u, linear_height_ / step);
    r::TextureDesc td;
    td.width = drawn_width_; td.height = drawn_height_;
    td.format = r::Format::R32Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "editor-viewport-drawn";
    const rg::TextureId small = g.create_texture(td);
    renderer_->add_fullscreen_pass(g, "editor-viewport-drawn", program, {linear_}, small, drawn_width_, drawn_height_, [step](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
        const float size[2] = {static_cast<float>(step), static_cast<float>(step)};
        const std::uint32_t maps[6] = {idx[0], idx[0], 0, 0, 0, 0};  // the block's ground scale and flags, which fsDrawn does not read
        std::memcpy(out, size, sizeof size);
        std::memcpy(out + sizeof size, maps, sizeof maps);
        return sizeof size + sizeof maps;
    });
    const std::uint32_t pitch = r::texture_copy_pitch(drawn_width_ * 4);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(pitch) * drawn_height_;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    bd.name = "editor-viewport-drawn";
    if (drawn_readback_.valid()) device_->destroy(drawn_readback_);
    drawn_readback_ = device_->create_buffer(bd);
    if (!drawn_readback_.valid()) return;
    rg::PassDesc p;
    p.name = "editor-viewport-drawn-copy";
    p.reads = {rg::ResourceUse{small, rg::Access::CopySource}};
    p.side_effects = true;
    p.execute = [small, to = drawn_readback_, pitch, w = drawn_width_, h = drawn_height_](rg::PassContext& ctx) {
        r::TextureRegion region;
        region.width = w; region.height = h;
        ctx.list.copy_texture_to_buffer(ctx.texture(small), region, to, 0, pitch);
    };
    (void)g.add_pass(std::move(p));
    drawn_frame_ = device_->frame_index();
    drawn_camera_ = s_.camera;
    drawn_clear_.clear();
    std::set<std::uint32_t> clear;
    for (const renderer::Bucket& b : renderer_->buckets()) if (b.transparent) clear.insert(b.material);
    const auto& instances = renderer_->instances();
    if (!clear.empty()) for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(instances.size()); ++i) if (clear.contains(instances[i].material)) drawn_clear_.push_back(renderer_->store_entity(i));
    std::sort(drawn_clear_.begin(), drawn_clear_.end());
}

void SceneView::take_drawn() {
    if (!drawn_readback_.valid() || device_->frame_index() < drawn_frame_ + device_->frames_in_flight()) return;
    const std::uint32_t pitch = r::texture_copy_pitch(drawn_width_ * 4);
    if (const auto* bytes = static_cast<const std::uint8_t*>(device_->map(drawn_readback_)); bytes != nullptr) {
        drawn_.resize(static_cast<std::size_t>(drawn_width_) * drawn_height_);
        for (std::uint32_t row = 0; row < drawn_height_; ++row) std::memcpy(drawn_.data() + static_cast<std::size_t>(row) * drawn_width_, bytes + static_cast<std::size_t>(row) * pitch, static_cast<std::size_t>(drawn_width_) * 4);
        device_->unmap(drawn_readback_);
    }
    device_->destroy(drawn_readback_);
    drawn_readback_ = {};
}

bool SceneView::sees_past(const schema::Vec3& point, std::uint64_t entity) const {
    const Camera& c = s_.camera;
    if (drawn_.empty() || !drawn_from_here()) return false;
    if (std::binary_search(drawn_clear_.begin(), drawn_clear_.end(), entity)) return false;
    const float at[3] = {point.x, point.y, point.z};
    const auto w = static_cast<float>(drawn_width_), h = static_cast<float>(drawn_height_);
    float x = 0, y = 0, depth = 0;
    if (!world_to_view(c, w, h, at, x, y, depth) || x < 0 || y < 0 || x >= w || y >= h) return false;
    // the pixels around the point: one of them at its depth shows the surface, or an edge of it
    for (const float dx : {-0.5f, 0.5f})
        for (const float dy : {-0.5f, 0.5f}) {
            const auto px = static_cast<std::size_t>(std::clamp(x + dx, 0.0f, w - 1)), py = static_cast<std::size_t>(std::clamp(y + dy, 0.0f, h - 1));
            const float drawn = drawn_[py * drawn_width_ + px];
            if (drawn > 0 && drawn < depth * 1.02f + 0.1f) return false;
        }
    return true;
}

// One pipeline per vertex layout: JAGE's 64-byte vertex, or a packed runtime mesh's position attribute; per sprite mask stencil state
// on a target with a stencil plane.
r::PipelineHandle IdPrograms::pipeline(renderer::Renderer* renderer, std::uint32_t layout, bool sprite, bool stencil_target, std::uint32_t stencil, bool events, bool ground, bool& waits) {
    const std::array<std::uint32_t, 3> key{layout, stencil, (sprite ? 1u : 0u) | (stencil_target ? 2u : 0u) | (events ? 4u : 0u) | (ground ? 8u : 0u)};
    std::unique_ptr<Made>& held = pipelines_[key];
    if (held == nullptr) {
        held = std::make_unique<Made>();
        Made& m = *held;
        m.buffer = {64, false};
        m.attribute = {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
        if (layout != 0) {
            const renderer::GpuVertexLayout* l = renderer->meshes().layout(layout);
            if (l == nullptr || !l->position.present) (void)m.build.ready(*device_, {});
            else {
                m.buffer.stride = l->stride;
                m.attribute.format = l->position.format;
                m.attribute.offset = l->position.offset;
            }
        }
        r::GraphicsPipelineDesc& pd = m.desc;
        pd.vertex = sprite ? sprite_vs_.get() : vs_.get();
        pd.fragment = sprite ? sprite_fs_.get() : ground ? fs_ground_.get() : fs_.get();
        pd.attributes = {&m.attribute, 1};
        pd.vertex_buffers = {&m.buffer, 1};
        pd.raster.cull = r::CullMode::None;
        pd.depth.test = true; pd.depth.write = true; pd.depth.compare = renderer::camera_depth(*device_).nearer();
        pd.color_count = 3;
        pd.color_formats[0] = r::Format::R32Uint; pd.color_formats[1] = r::Format::R8Unorm; pd.color_formats[2] = r::Format::R32Float;
        pd.depth_format = stencil_target ? r::Format::D32FloatS8 : r::Format::D32Float;
        if (stencil_target && stencil != 0) pd.depth.stencil = renderer::unpack_stencil_state(stencil);
        if (events) {
            // a mask's push or pop: the stencil alone, over whatever was drawn, as the frame draws it
            pd.depth.write = false; pd.depth.compare = r::CompareOp::Always;
            for (std::uint32_t t = 0; t < 3; ++t) pd.blend[t].write_mask = 0;
        }
        pd.name = "editor-viewport-ids";
    }
    Made& m = *held;
    if (!m.build.ready(*device_, [&m, device = device_] { m.handle = device->create_graphics_pipeline(m.desc); })) { waits = true; return {}; }
    return m.handle;
}

void SceneView::scan_flipped() {
    if (s_.project() == nullptr || s_.assets() == nullptr) return;
    flipped_prefabs_ = s_.prefab_revision();
    if (!s_.in_window() || platform::batch_mode() || !jobs::started()) {
        const auto lock = s_.asset_lock();
        flipped_ = renderer::collect_project_flipped_materials(*s_.project(), *s_.assets());
        apply_flipped(nullptr);
        return;
    }
    if (flipped_scan_ != nullptr) { flipped_again_ = true; return; }
    flipped_scan_ = renderer::FlippedScan::start(project_);
}

void SceneView::apply_flipped(const scene::Document* doc) {
    std::set<std::string, std::less<>> flipped(flipped_.begin(), flipped_.end());
    const auto add = [&](const std::vector<std::string>& keys) { flipped.insert(keys.begin(), keys.end()); };
    const PrefabsNow prefabs(s_);
    if (doc != nullptr) add(renderer::collect_document_flipped_materials(*s_.project(), *doc, &prefabs.load));
    for (const auto& open : s_.documents())
        if (open != nullptr && open->doc != nullptr && open->doc.get() != doc) add(renderer::collect_document_flipped_materials(*s_.project(), *open->doc, &prefabs.load));
    if (stream_ != nullptr && stream_->index.has_flipped()) add(renderer::world_index_flipped_materials(stream_->index));
    renderer_->set_census_flipped_materials(std::vector<std::string>(flipped.begin(), flipped.end()), false);
}

void SceneView::bind_assets(const scene::Document& doc, bool again) {
    if (s_.assets() == nullptr || renderer_ == nullptr) return;
    std::string err;
    ++stats_.scene_binds;
    const renderer::BindReads reads = settling_ ? renderer::BindReads::All : s_.playing() && !again ? renderer::BindReads::LeaveDrawn : renderer::BindReads::LeaveAwaited;
    {
        const auto lock = s_.asset_lock();
        (void)renderer::bind_project_assets(*renderer_, *s_.project(), *s_.assets(), doc, err, settings_.get(), renderer::Renderer::AssetOwner::Scenes, {}, reads);
        if (flipped_prefabs_ != s_.prefab_revision()) scan_flipped();
        apply_flipped(&doc);
    }
    enable_wanted_stencil(&doc);
    if (err != bind_error_) { bind_error_ = err; if (!err.empty()) s_.log(core::Severity::Warning, "viewport", err); }
    note_plain_lamps(doc);
}

// Said once per project and platform: the platform Build And Run last built for, else this machine's.
void SceneView::note_plain_lamps(const scene::Document& doc) {
    const core::json::Value* chosen = s_.build_and_run.find("platform");
    const std::string platform = chosen != nullptr && chosen->type() == core::json::Type::String ? chosen->as_string() : std::string(build::host_platform());
    const std::string asked = project_ + "|" + platform;
    if (asked == plain_lamps_asked_ || !renderer::has_shaped_lamps(doc)) return;
    plain_lamps_asked_ = asked;
    const build::Exporter* exporter = build::find_exporter(platform);
    const std::string targets = exporter != nullptr ? build::plain_lamp_targets(*exporter, s_.project()->settings()) : std::string();
    const std::string name(doc.name());
    if (!targets.empty()) s_.log(core::Severity::Warning, "viewport", renderer::plain_lamps_text(std::span(&name, 1), targets));
}

void SceneView::enable_wanted_stencil(const scene::Document* doc) {
    if (renderer_->stencil_active()) return;
    bool wants = doc != nullptr && renderer::document_uses_sprite_masks(*doc);
    for (std::uint32_t slot = 0; slot < renderer_->materials().count() && !wants; ++slot) wants = renderer_->materials().stencil_state(renderer_->materials().handle_at(slot)) != 0u;
    if (wants) renderer_->enable_stencil_for_editor();
}

namespace {
constexpr std::int64_t kAssetKeepNs = 20'000'000'000;  // an undo within it finds its assets bound
}  // namespace

void SceneView::set_asset_keep_ns(std::int64_t ns) noexcept { release_->keep_ns = ns; release_->wanted = true; }

void SceneView::want_release() noexcept { release_->wanted = true; }

bool SceneView::release_due() const noexcept {
    const AssetRelease& a = *release_;
    if (renderer_ == nullptr || s_.playing()) return false;
    return a.wanted || (a.due_ns != 0 && platform::monotonic_ns() >= a.due_ns);
}

// After the sync of a frame: the shown world's users counted, what stayed unused for the keep time freed at the renderer's next frame start.
void SceneView::step_release() {
    AssetRelease& a = *release_;
    if (renderer_ == nullptr || s_.playing()) return;
    ecs::World* world = shown_world();
    if (world == nullptr) return;
    const std::int64_t now = platform::monotonic_ns();
    if (a.wanted) a.due_ns = now;
    if (a.due_ns == 0 || now < a.due_ns || renderer_->release_pending()) { (void)scene::note_asset_users(*world); return; }
    a.wanted = false;
    a.due_ns = 0;
    scene::AssetUsers users(renderer_->scene_asset_ids());
    scene::count_asset_users(*world, users);
    // a greybox's materials are named by its meshes, the other open scenes' assets by their documents
    for (const auto& [entity, mesh] : csg::render_meshes(*world)) for (const std::uint64_t id : mesh.materials) users.add(id);
    const OpenDocument* shown = showing_stream() ? s_.document(stream_->name) : s_.active();
    std::erase_if(a.open, [&](const auto& o) { return s_.document(o.first) == nullptr; });
    for (const auto& d : s_.documents()) {
        if (d == nullptr || d->doc == nullptr || d.get() == shown || s_.in_edited_chunk(d->name)) continue;
        AssetRelease::Named& named = a.open[d->name];
        if (named.revision != d->revision || named.prefabs != s_.prefab_revision()) {
            named.revision = d->revision;
            named.prefabs = s_.prefab_revision();
            const PrefabsNow prefabs(s_);
            scene::Document expanded;
            std::vector<scene::Issue> issues;
            (void)scene::expand_prefabs(*d->doc, prefabs.load, expanded, issues, prefabs.cache);
            named.ids = scene::document_asset_ids(expanded);
        }
        users.add(named.ids);
    }
    // a scene's far-field set is named by no entity
    const OpenDocument* streamed = showing_stream() ? s_.document(stream_->name) : nullptr;
    const scene::Document* bound = !showing_stream() ? edit_mirror(s_).expanded() : streamed != nullptr ? streamed->doc.get() : nullptr;
    if (showing_stream()) users.add(scene::scene_asset_id(stream_->name));
    else if (bound != nullptr) users.add(scene::scene_asset_id(bound->name()));
    if (bound != nullptr) users.add(renderer_->document_assets(bound->name()));
    const std::int64_t keep = a.keep_ns >= 0 ? a.keep_ns : in_window_ ? kAssetKeepNs : 0;
    std::vector<std::uint64_t> due;
    std::int64_t next = 0;
    std::erase_if(a.unused, [&](const auto& u) { return !users.unused(u.first); });
    for (const std::uint64_t id : users.candidates()) {
        if (users.used(id)) continue;
        const std::int64_t since = a.unused.try_emplace(id, now).first->second;
        if (now - since >= keep) due.push_back(id);
        else next = next == 0 ? since + keep : std::min(next, since + keep);
    }
    a.due_ns = next;
    if (due.empty()) return;
    for (const std::uint64_t id : due) a.unused.erase(id);
    renderer_->release_unused_assets(scene::AssetUsers(std::move(due)));
    ++stats_.asset_releases;
    greybox_tried_ = {};
    // a binder on this thread holds more for the shown document than was counted: it binds that again before the frame start that frees
    if (bound != nullptr && (settling_ || !renderer_->awaiting_documents())) bind_assets(*bound);
}

bool SceneView::sync_edit(std::string& error) {
    EditMirror& mirror = edit_mirror(s_);
    if (!mirror.sync(error)) return false;
    const scene::Document* expanded = mirror.expanded();
    if (mirror.structure() != mirror_structure_) {
        mirror_structure_ = mirror.structure();
        owner_ = mirror.owners();
        selected_key_ = ~std::uint64_t{0};
    }
    if (const bool due = take_documents_due(); due || mirror.binding() != mirror_binding_ || s_.particle_asset_change_serial() != particle_changes_seen_) {
        mirror_binding_ = mirror.binding();
        mirror_transforms_ = mirror.transforms();
        particle_changes_seen_ = s_.particle_asset_change_serial();
        if (expanded != nullptr) { bind_assets(*expanded); volumes_seen_ = s_.volumes_revision(); volumes_wait_ = false; }
        want_release();
    } else if (mirror.transforms() != mirror_transforms_) {
        mirror_transforms_ = mirror.transforms();
        if (expanded != nullptr && renderer_ != nullptr && s_.project() != nullptr) {
            const std::vector<std::string> flipped = renderer::collect_document_flipped_materials(*s_.project(), *expanded);
            if (!flipped.empty()) renderer_->add_census_flipped_materials(flipped);
        }
    }
    return true;
}

// The greybox of the edited world: rebuilt off the frame, the earlier result drawn until the new one is ready; `wait` finishes it.
void SceneView::sync_greybox(ecs::World& world, bool wait) {
    const std::uint64_t revision = showing_stream() ? stream_->revision : edit_mirror(s_).revision();
    if (revision == greybox_revision_ && !greybox_pending_) return;
    if (showing_stream()) csg::adopt_combines(world, world);
    const bool was = greybox_pending_;
    greybox_pending_ = csg::update_combines(world, wait);
    greybox_revision_ = revision;
    if (was || greybox_pending_) ++greybox_changes_;
    world.advance_tick();  // the render children of two frames' results never carry one tick
}

// The entities of the shown world a set of marks covers: the marked ones and everything below them, render children included.
std::vector<std::uint64_t> SceneView::marked_entities(const std::set<std::uint64_t>& marks) {
    std::vector<std::uint64_t> out;
    ecs::World* world = marks.empty() || s_.playing() ? nullptr : shown_world();
    if (world == nullptr) return out;
    std::vector<ecs::Entity> walk;
    ecs::Query q(*world, ecs::QueryDesc{{ecs::type_id<ecs::StableId>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t row = 0; row < v.count; ++row) if (marks.contains(v.get_read<ecs::StableId>()[row].value)) walk.push_back(v.entities()[row]);
    while (!walk.empty()) {
        const ecs::Entity e = walk.back();
        walk.pop_back();
        if (!world->alive(e)) continue;
        out.push_back(e.id());
        for (const schema::EntityRef c : ecs::children_of(*world, e)) walk.push_back(ecs::Entity::from_id(c.id));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    if (!out.empty()) {
        std::vector<ecs::Entity> tile_walk;
        ecs::Query rq(*world, ecs::QueryDesc{{ecs::type_id<physics::TileResident2D>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : rq.chunks()) {
            const auto res = v.get_read<physics::TileResident2D>();
            for (std::uint32_t row = 0; row < v.count; ++row)
                if (std::binary_search(out.begin(), out.end(), res[row].layer.id)) tile_walk.push_back(v.entities()[row]);
        }
        while (!tile_walk.empty()) {
            const ecs::Entity e = tile_walk.back();
            tile_walk.pop_back();
            if (!world->alive(e)) continue;
            out.push_back(e.id());
            for (const schema::EntityRef c : ecs::children_of(*world, e)) tile_walk.push_back(ecs::Entity::from_id(c.id));
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }
    return out;
}

// What the user hid is withheld from this view's renderer alone; a light keeps shining.
void SceneView::hold_hidden(ecs::World& world) {
    constexpr std::uint64_t kGroup = core::fnv1a64("editor.hidden");
    std::vector<renderer::HeldPart> parts;
    if (const std::map<SlotMark, std::string>& slots = s_.edit_marks.slots; !slots.empty() && !s_.playing()) {
        JAGE_PROFILE_ZONE("editor.hidden_slots", "editor");
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<ecs::StableId>(), ecs::type_id<renderer::MeshRenderer>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks())
            for (std::uint32_t row = 0; row < v.count; ++row) {
                const std::uint64_t stable = v.get_read<ecs::StableId>()[row].value;
                for (auto at = slots.lower_bound({stable, 0}); at != slots.end() && at->first.stable == stable; ++at) parts.push_back({v.entities()[row].id(), at->first.slot});
            }
    }
    renderer_->hold_parts(world.id(), std::move(parts));
    std::vector<std::uint64_t> hidden = marked_entities(s_.edit_marks.hidden);
    std::erase_if(hidden, [&world](std::uint64_t id) { return world.has<renderer::Light>(ecs::Entity::from_id(id)) || world.has<renderer::Environment>(ecs::Entity::from_id(id)) || world.has<renderer::Volume>(ecs::Entity::from_id(id)) || world.has<renderer::ReflectionProbe>(ecs::Entity::from_id(id)); });
    const bool same = hidden == held_ && held_world_ == world.id() && std::all_of(hidden.begin(), hidden.end(), [&](std::uint64_t id) { return renderer_->is_entity_held(world.id(), id); });
    if (same) return;
    renderer_->release_entity_group(kGroup);
    for (const std::uint64_t id : hidden) renderer_->hold_entity_group(world.id(), id, kGroup);
    held_ = std::move(hidden);
    held_world_ = world.id();
}

// An entity the document does not hold (a greybox's render child) belongs to its nearest ancestor that has an owner.
scene::LocalId SceneView::owner_of(std::uint64_t world_entity) {
    ecs::World* world = shown_world();
    ecs::Entity e = ecs::Entity::from_id(world_entity);
    for (int hops = 0; hops < 64 && e.valid(); ++hops) {
        if (const auto it = owner_.find(e.id()); it != owner_.end()) return it->second;
        if (world == nullptr || !world->alive(e)) break;
        if (const auto* res = world->get_read<physics::TileResident2D>(e); res != nullptr && res->layer.id != 0) {
            if (const auto it = owner_.find(res->layer.id); it != owner_.end()) return it->second;
        }
        e = ecs::parent_of(*world, e);
    }
    return {};
}

// The selected entities and the render children of the greyboxes among them, sorted.
bool SceneView::outline_shown() const {
    const ViewTools* const tools = find_view_tools(const_cast<Session&>(s_));
    const ViewTool* const tool = tools != nullptr ? tools->active() : nullptr;
    return tool == nullptr || tool->outline;
}

std::vector<std::uint64_t> SceneView::outlined() {
    std::vector<std::uint64_t> out(selected_.begin(), selected_.end());
    if (picked_ != nullptr) out.insert(out.end(), picked_hits_.entities.begin(), picked_hits_.entities.end());
    if (ecs::World* world = shown_world(); world != nullptr && !out.empty())
        for (std::size_t i = 0, n = out.size(); i < n; ++i) {
            const ecs::Entity e = ecs::Entity::from_id(out[i]);
            if (!world->alive(e) || !world->has<csg::CsgCombine>(e)) continue;
            for (const ecs::Entity c : csg::render_children(*world, e)) out.push_back(c.id());
        }
    std::sort(out.begin(), out.end());
    return out;
}

ecs::World* SceneView::shown_world() { return s_.playing() && s_.world() != nullptr ? s_.world() : edit_world(); }

ecs::World* SceneView::edit_world() { return showing_stream() ? stream_world_.get() : edit_mirror(s_).world(); }

namespace {
renderer::Camera viewport_camera(const Camera& camera) {
    renderer::Camera result;
    result.fov = camera.fov;
    result.orthographic = camera.orthographic;
    result.ortho_size = camera.ortho_size;
    result.near_plane = kNear;
    result.far_plane = std::max(kFar, ortho_pullback(camera) * 4.0f);
    return result;
}
}  // namespace

void SceneView::prepare_animation_view() {
    if (s_.world() == nullptr) return;
    animation::LodProjector project;
    if (visible() && width_ && height_) {
        const float aspect = static_cast<float>(width_) / static_cast<float>(height_);
        const float shadows = settings_ && settings_->shadows ? settings_->shadow_distance : 0;
        project = scripting::bindings::animation_view(viewport_camera(s_.camera), camera_world(s_.camera), aspect,
                                                      scripting::bindings::shadow_reach(*s_.world(), shadows));
    }
    animation::set_preview_view(*s_.world(), std::move(project));
}

void SceneView::sync_play() {
    const scene::Document* play = s_.play_document();
    const std::uint64_t bound = reinterpret_cast<std::uintptr_t>(play);
    const auto bind_all = [&](bool again) {
        if (play == nullptr) return;
        bind_assets(*play, again);
        for (const auto& doc : s_.play_persistent()) bind_assets(*doc, again);
    };
    if (play_world_ == s_.world() && play_bound_ == bound) {
        if (s_.particle_asset_change_serial() != particle_changes_seen_) {
            particle_changes_seen_ = s_.particle_asset_change_serial();
            bind_all(false);
        }
        if (take_documents_due()) bind_all(true);
        return;
    }
    play_world_ = s_.world();
    play_bound_ = bound;
    particle_changes_seen_ = s_.particle_asset_change_serial();
    owner_.clear();
    const OpenDocument* d = s_.active();
    if (play != nullptr) {
        for (const scene::LocalId id : play->all()) {
            const ecs::Entity e = s_.play_entity(id);
            if (e.valid()) owner_[e.id()] = d != nullptr ? document_owner(*d->doc, *play, id) : scene::LocalId{};
        }
        bind_all(false);
    }
    selected_key_ = ~std::uint64_t{0};
}

bool SceneView::sync(std::string& error) {
    const StateMarksScope as_caller(shown_for(s_));
    refresh_sprite_pages();
    if (s_.playing() && s_.world() != nullptr) { sync_play(); if (renderer_ != nullptr && s_.volumes_revision() != volumes_seen_) volumes_wait_ = !rebind_project_volumes(s_, *renderer_, volumes_seen_); return true; }
    if (play_world_ != nullptr) { if (renderer_ != nullptr) renderer_->restore_asset_materials(); play_world_ = nullptr; play_bound_ = 0; mirror_structure_ = mirror_binding_ = ~std::uint64_t{0}; want_release(); }  // back from play: the owners and assets are the mirror's again
    if (showing_stream()) {
        // the world document's assets bound again whenever it changed; the chunks' assets stream with them
        if (const OpenDocument* w = s_.document(stream_->name); w != nullptr) {
            const std::uint64_t wseq = w->revision ^ (s_.prefab_revision() * 0x9e3779b97f4a7c15ull);
            if (const bool due = take_documents_due(); due || wseq != stream_bound_ || s_.particle_asset_change_serial() != particle_changes_seen_) {
                stream_bound_ = wseq;
                particle_changes_seen_ = s_.particle_asset_change_serial();
                bind_assets(*w->doc);
                want_release();
            }
        }
        if (release_->stream_revision != stream_->revision) { release_->stream_revision = stream_->revision; want_release(); }
        if (terrain_editing_ != nullptr) terrain_editing_->before_frame(s_.frame_budget);
        if (renderer_ != nullptr && s_.volumes_revision() != volumes_seen_) volumes_wait_ = !rebind_project_volumes(s_, *renderer_, volumes_seen_);
        free_closed_streams(in_window_);
        stream_->looks.clear();
        for (const Look& l : looks_) stream_->looks.push_back(l.camera);
        brings_from_ = stream_->looks.size();
        stream_->looks.insert(stream_->looks.end(), brings_.begin(), brings_.end());
        brings_new_ = false;
        stream_->frame(*stream_world_);
        if (terrain_editing_ != nullptr) terrain_editing_->frame();
        sync_greybox(*stream_world_, finish_greybox_);
        return true;
    }
    if (!sync_edit(error)) return false;
    if (renderer_ != nullptr && s_.volumes_revision() != volumes_seen_) volumes_wait_ = !rebind_project_volumes(s_, *renderer_, volumes_seen_);
    if (ecs::World* world = edit_world(); world != nullptr) sync_greybox(*world, finish_greybox_);
    return true;
}

bool SceneView::open_world(std::string_view world, const StreamedWorldOptions& options, std::string& error) {
    if (!ensure_renderer(error, false)) {
        if (starting_ == nullptr) return false;
        // the renderer opens it in its first frame, as it does after a re-import
        world_name_ = std::string(world);
        world_options_ = std::make_unique<StreamedWorldOptions>(options);
        reopen_world_ = true;
        return true;
    }
    drop_scene(true);
    world_name_ = std::string(world);
    world_options_ = std::make_unique<StreamedWorldOptions>(options);
    if (!start_stream(s_.take_prepared_world(world), error)) { world_options_.reset(); return false; }
    reopen_world_ = false;
    if (WorldEditing* we = s_.world_editing(); we != nullptr) we->ready = true;
    s_.flush_recovered_world_rehomes();
    return true;
}

bool SceneView::streams(std::string_view world, const StreamedWorldOptions& options) const noexcept {
    return (stream_ != nullptr || reopen_world_) && world_options_ != nullptr && world_name_ == world && *world_options_ == options;
}

void SceneView::reload_terrain() {
    if (!world_options_) return;
    if (terrain_editing_) terrain_editing_->lose_release();
    drop_scene(true);
    reopen_world_ = true;
}

void SceneView::close_world() {
    if (terrain_editing_ != nullptr) terrain_editing_->lose_release();
    world_options_.reset();
    world_name_.clear();
    reopen_world_ = false;
    if (WorldEditing* we = s_.world_editing(); we != nullptr) we->ready = false;
    if (stream_ != nullptr) drop_scene(true);
}

bool SceneView::hold_world(double seconds) { return stream_ != nullptr && stream_world_ != nullptr && stream_->hold(*stream_world_, seconds); }

// The selection and every entity below it draw outlined (a selected parent outlines its children).
void SceneView::mark_selected() {
    if (showing_stream()) {
        const OpenDocument* d = s_.active();
        std::uint64_t k = core::fnv1a64(s_.primary().str()) ^ stream_->revision ^ core::fnv1a64(d != nullptr ? d->name : std::string());
        for (const scene::LocalId id : s_.selection()) k = k * 1099511628211ull ^ core::fnv1a64(id.str());
        if (k == selected_key_) return;
        selected_key_ = k;
        selected_.clear();
        if (d == nullptr || s_.selection().empty()) return;
        std::vector<std::uint64_t> stables;
        std::unordered_set<std::uint64_t> met;  // a selected child of a selected parent counts once
        std::vector<scene::LocalId> walk(s_.selection().begin(), s_.selection().end());
        while (!walk.empty()) {
            const scene::Entity* e = d->doc->find(walk.back());
            walk.pop_back();
            if (e == nullptr || !met.insert(e->stable).second) continue;
            stables.push_back(e->stable);
            walk.insert(walk.end(), e->children.begin(), e->children.end());
        }
        std::vector<std::uint64_t> drawn;
        stream_->drawn(*stream_world_, stables, drawn);
        selected_.insert(drawn.begin(), drawn.end());
        return;
    }
    std::uint64_t k = core::fnv1a64(s_.primary().str()) ^ owner_.size();
    for (const scene::LocalId id : s_.selection()) k = k * 1099511628211ull ^ core::fnv1a64(id.str());
    if (k == selected_key_) return;
    selected_key_ = k;
    selected_.clear();
    const OpenDocument* d = s_.active();
    if (d == nullptr || s_.selection().empty()) return;
    std::vector<scene::LocalId> chosen = s_.selection();
    std::sort(chosen.begin(), chosen.end());
    for (const auto& [entity, owner] : owner_)
        for (const scene::Entity* e = d->doc->find(owner); e != nullptr; e = e->parent.valid() ? d->doc->find(e->parent) : nullptr)
            if (std::binary_search(chosen.begin(), chosen.end(), e->id)) { selected_.insert(entity); break; }
}

EditSystemsRun& SceneView::systems() {
    if (systems_ == nullptr) systems_ = std::make_unique<EditSystemsRun>(s_);
    return *systems_;
}
EditSystemsRun& edit_systems(Session& s) { return scene_view(s).systems(); }

// The game's systems before a frame, their written values taken back after it, however the frame ends.
struct SceneView::SystemsFrame {
    SceneView& v;
    SystemsFrame(SceneView& view, ecs::World& world) : v(view) {
        if (v.s_.playing() || (v.s_.edit_schemas().empty() && v.systems_ == nullptr)) return;
        scripting::EditFrame f;
        const Camera& c = v.s_.camera;
        const schema::Quat q = camera_rotation(c);
        const float pose[8] = {c.x, c.y, c.z, q.x, q.y, q.z, q.w, c.fov};
        for (std::size_t i = 0; i < 8; ++i) f.view[i] = static_cast<double>(pose[i]);
        f.elapsed = v.clock_.seconds();
        f.delta = v.clock_.animate() ? std::max(0.0, f.elapsed - v.systems_time_) : 0;
        v.systems_time_ = f.elapsed;
        const bool stream = v.showing_stream();
        const EditMirror& mirror = edit_mirror(v.s_);
        if (stream && v.systems().asks_physics()) v.stream_->rebuild_ground(world);
        if (stream && v.systems().reads_components()) v.stream_->show_components(world, v.finish_greybox_);
        f.colliders = stream ? (v.stream_->residency.counters().transitions * 1099511628211ull ^ v.stream_->ground.revision) * 1099511628211ull : mirror.revision();
        f.changes = stream ? v.stream_->revision : mirror.revision();
        v.systems().before_draw(world, *v.renderer_, *v.device_, f, stream ? nullptr : mirror.expanded());
    }
    ~SystemsFrame() {
        if (v.systems_ != nullptr) v.systems_->after_draw();
        v.systems_drawn_ = v.systems_ != nullptr && v.systems_->wrote();
        v.measured_made_ = false;
    }
    SystemsFrame(const SystemsFrame&) = delete;
    SystemsFrame& operator=(const SystemsFrame&) = delete;
};

// While the view's time stands an automatic exposure follows a flight over real time; a jump, a picture read back and a view nobody watches take it at once.
void SceneView::expose(renderer::RenderSettings& rs, const Key& k, std::int64_t now) {
    const double given = std::exchange(given_seconds_, -1.0);
    const std::int64_t before = std::exchange(exposed_ns_, now);
    exposure_clock_ += std::clamp(given >= 0 ? given : static_cast<double>(now - before) / 1e9, 0.0, kExposureFrameSeconds);
    const bool flew = std::exchange(flights_drawn_, s_.camera_flights()) != s_.camera_flights();
    const bool after_picture = std::exchange(read_back_, picture_ || settling_ || reads_back_);
    if (s_.in_window()) rs.exposure_known = s_.known_exposure(Session::ExposedView::Scene);
    else rs.exposure_at_once = renderer_->stats().exposure_waits;  // the clock stands between a session's frames
    // x, y, z, yaw, pitch and the projection's kind
    const bool there = std::memcmp(k.camera, rendered_.camera, 5 * sizeof(float)) == 0 && k.camera[6] == rendered_.camera[6];
    // before a whole picture is metered a camera set to its place starts there, with a running clock too
    if (has_rendered_ && !there && !flew && renderer_->stats().exposure_waits) rs.exposure_at_once = true;
    if (!(s_.playing() ? s_.paused() : !clock_.animate())) return;
    const bool chosen = k.exposure != rendered_.exposure || k.neutral != rendered_.neutral || k.effects != rendered_.effects || k.fixed_brightness != rendered_.fixed_brightness;
    // a cut lasts until the histories of the new picture have converged, or a flight begins
    if (!has_rendered_ || k.doc != rendered_.doc || chosen || (!there && (!flew || after_picture))) cut_frames_ = std::max(renderer_->still_frames(), kCutFrames);
    else if (flew || renderer_->stats().exposure_known) cut_frames_ = 0;
    rs.exposure_at_once = !s_.in_window() || read_back_ || cut_frames_ > 0;
    if (cut_frames_ > 0) --cut_frames_;
    if (!has_rendered_ || redraw_ || !(k == rendered_)) exposure_since_ = exposure_clock_;
    if (s_.in_window()) { rs.exposure_seconds = exposure_clock_; rs.exposure_since = exposure_since_; }
}

// The frame that would have drawn a waiting picture failed: its caller gets the reason.
void SceneView::fail_pictures(const std::string& why) {
    for (const Look& l : looks_) if (!l.queued) { l.picture->error = why; l.picture->ended = true; }
    std::erase_if(looks_, [](const Look& l) { return !l.queued; });
    if (renderer_ != nullptr) renderer_->fail_pictures(why);
}

bool SceneView::render_in_frame(std::string& error) {
    if (draw_in_frame(error)) return true;
    if (!error.empty()) fail_pictures(error);  // empty: it has not begun to draw, and the pictures wait
    return false;
}

renderer::FrameTime SceneView::upload_time() const { return renderer::FrameTime::of_frame(kFramePeriodNs, platform::monotonic_ns() - frame_began_ns_); }

bool SceneView::draw_in_frame(std::string& error) {
    frame_began_ns_ = platform::monotonic_ns();
    const StateMarksScope as_caller(shown_for(s_));
    const bool starts = in_window_ && !settling_ && renderer_ == nullptr;
    if (!ensure_renderer(error, false)) return false;
    if (starts) { error.clear(); return false; }  // the renderer's start had this frame, the next one draws
    if (!ensure_targets(error)) return false;
    renderer_->rest_documents(false);
    asleep_ = false;
    unseen_ns_ = 0;
    // an import or a re-import while the editor is open: the view's streamer reads the written index
    renderer::StreamedAssets* const streamed = stream_ != nullptr ? stream_->assets.get() : nullptr;
    if (s_.publish_assets(assets_seen_)) {
        // in Play the edited world takes no frame, and its streamer still feeds this view
        for (renderer::StreamedAssets* a : {awaits_.get(), s_.playing() ? streamed : nullptr}) {
            std::string rerr;
            if (a == nullptr) continue;
            if (s_.in_window()) a->refresh_beside();
            else if (!a->refresh(rerr)) s_.log(core::Severity::Warning, "viewport", rerr);
        }
        if (awaits_ == nullptr && renderer_->impostors_beside() != nullptr) renderer_->impostors_beside()->source(nullptr);
        scan_flipped();
    }
    if (flipped_scan_ != nullptr && flipped_scan_->done()) {
        const std::shared_ptr<renderer::FlippedScan> scan = std::exchange(flipped_scan_, nullptr);
        if (scan->folder() == project_ && !flipped_again_) { flipped_ = scan->take(); apply_flipped(nullptr); redraw_ = true; }
        if (std::exchange(flipped_again_, false) || scan->folder() != project_) scan_flipped();
    }
    if (std::string aerr; awaits_ != nullptr && !awaits_->poll(aerr)) {
        s_.log(core::Severity::Warning, "viewport", "the scene view's asset streamer did not start, its assets bind on the frame: " + aerr);
        drop_awaits();
        route_awaits();
    }
    if (std::string aerr; streamed != nullptr && !streamed->poll(aerr)) s_.log(core::Severity::Warning, "viewport", aerr);
    if (!stencil_known_) {
        if (const std::optional<bool> st = renderer::project_uses_stencil_async(project_, &s_.project()->settings())) {
            stencil_known_ = true;
            renderer_->set_stencil_awaited(false);
            if (*st && !renderer_->stencil_active()) { renderer_->turn_stencil_on(); redraw_ = true; }
        }
    }
    if (!stale() && !pictures_waiting()) return true;
    if (!device_->takes_work()) return true;  // the pause after a hang: the picture before it stays
    renderer_->set_stand_in_surfaces(s_.in_window() && !s_.playing() && !picture_ && !reads_back_);  // a picture read back waits for the programs instead
    JAGE_PROFILE_ZONE("editor.viewport.render", "editor");
    renderer_->set_whole_frames(whole_);
    const std::int64_t start = platform::monotonic_ns();
    std::erase_if(looks_, [&](const Look& l) { return l.queued && l.picture->ended && l.until_ns != 0 && start >= l.until_ns; });
    if (loading_ > 0) enable_wanted_stencil(nullptr);  // the materials bound after the last frame
    if (!sync(error)) return false;
    step_release();
    queue_looks();
    ecs::World* world = shown_world();
    if (world == nullptr) { error = "no world to draw"; return false; }
    (void)scripting::bindings::ui_scene_signs(*renderer_);
    ecs::Query label_query(*world, ecs::QueryDesc{{ecs::type_id<ui::WorldLabel>()}, {}, {}, {}, false});
    const bool labels = label_query.any();
    ecs::Query panels(*world, ecs::QueryDesc{{ecs::type_id<ui::WorldPanel>()}, {}, {}, {}, false});
    if (!s_.playing() && s_.assets() && scripting::bindings::bound_assets() != s_.assets()) {
        ecs::Query signs(*world, ecs::QueryDesc{{ecs::type_id<ui::WorldText>()}, {}, {}, {}, false});
        if (labels || signs.any() || panels.any()) {
            s_.bind_script_assets();
            scripting::bindings::set_ui_glyph_clock(s_.in_window());
        }
    }
    tileset_rev_drawn_ = physics::tileset_revision();
    bind_greybox_materials(s_, *renderer_, *world, settings_.get(), true, greybox_tried_);
    const renderer::ViewEffects effects = shown_effects(s_.view_look.on, graph_preview(s_).enabled);
    if (!s_.playing()) clock_.prepare(*world, effects.particles);
    apply_shader_globals();
    const SystemsFrame systems_frame(*this, *world);
    if (SceneTools* tools = find_scene_tools(s_); tools != nullptr && !s_.playing()) tools->frame(*renderer_, *device_);
    if (!s_.playing() && !view_tool_registry.all().empty()) view_tools(s_).frame(*renderer_, *device_);
    if (ObjectBrush* brush = find_object_brush(s_); brush != nullptr && !s_.playing()) brush->frame(*renderer_);
    csg::sync_render(*renderer_, *world);  // before the extraction, so a result shows in the frame it came in
    hold_hidden(*world);
    mark_selected();
    hold_mode();
    const Key k = key();
    const bool changed = !has_rendered_ || redraw_ || !(k == rendered_);
    if (!has_rendered_ || redraw_) cam_preview_key_ = 0;
    // a frame whose camera moved draws no ids unless a reader asked; the frame after it stands draws them again
    ids_full_ = ids_asked_ || !has_rendered_ || std::memcmp(k.camera, rendered_.camera, sizeof k.camera) == 0;
    // an edit moves the picture as a camera does: a drag draws at the moving scale
    if (!has_rendered_ || k.sequence != rendered_.sequence || std::memcmp(k.camera, rendered_.camera, sizeof k.camera) != 0) moved_ns_ = start;
    if (has_rendered_ && k.scale < rendered_.scale && s_.view_scale == 0 && !keeps_both_sets()) graph_->trim(1);
    ids_asked_ = ids_partial_ = false;
    // In-place non-streaming document edits reset contact-shadow history alone so edit+undo converges identically
    // without disturbing AO or exposure histories during clip previews or streaming residency steps.
    const bool content_edited = has_rendered_ && !showing_stream() && k.doc == rendered_.doc && (k.sequence != rendered_.sequence || k.greybox != rendered_.greybox);
    if (content_edited && !s_.playing()) renderer_->reset_contact_shadows_history();
    // a sorting layer edit re-sorts the next frame
    if (sprite_settings_applied_ != s_.sprite_settings_revision() && s_.project() != nullptr) {
        renderer_->set_sprite_settings(renderer::project_sprite_settings(s_.project()->settings()));
        sprite_settings_applied_ = s_.sprite_settings_revision();
    }
    if (features_applied_ != s_.renderer_features_revision() && s_.project() != nullptr) follow_features(false);
    renderer::RenderSettings rs = *settings_;
    rs.width = width_; rs.height = height_;
    rs.environment_beside = rs.reflection_probes_beside = s_.in_window() && !platform::batch_mode() && !waited_for_;
    drag_drawn_ = s_.pointer_drag_active();
    rs.reflection_probes_follow = !s_.playing() && !drag_drawn_;
    rs.reflection_probe_fade = rs.reflection_probes_beside ? renderer::kReflectionProbeFadeSeconds : 0;
    rs.upscaler = renderer::UpscalerBackend::None;
    rs.render_scale = k.scale;  // the id pass, the outline, the grid and the overlay stay at the view's size
    rs.render_scale_filter = renderer::RenderScaleFilter::Bicubic;
    const std::array<std::uint32_t, 2> drawn = renderer::render_scale_size(rs, width_, height_);
    frame_width_ = drawn[0]; frame_height_ = drawn[1];
    ground_scale_[0] = static_cast<float>(drawn[0]) / static_cast<float>(width_); ground_scale_[1] = static_cast<float>(drawn[1]) / static_cast<float>(height_);
    if (k.debug_view != 0) rs.debug_view = k.debug_view;
    rs.wireframe_barycentric = wireframe_barycentric_;
    // the cells' light view lights the cells for its frames
    if (rs.debug_view == renderer::kClipmapLightDebugView || rs.debug_view == 45) rs.gi_bounce = renderer::GiBounce::Pixel;
    if (aa_method_ != renderer::AaMethod::None) rs.aa_method = aa_method_;
    if (preview_aa_method_) rs.aa_method = *preview_aa_method_;
    if (preview_aa_sharpness_) rs.aa_sharpness = *preview_aa_sharpness_;
    rendered_aa_sharpness_ = rs.aa_sharpness;
    // a fade between two levels draws as a dither, which only a temporal resolve blends: without one the view switches levels hard
    if (rs.aa_method != renderer::AaMethod::Temporal) rs.lod_cross_fade = false;
    rs.reference_offset = reference_offset_;
    rs.reference_offset_pixels[0] = reference_offset_pixels_[0];
    rs.reference_offset_pixels[1] = reference_offset_pixels_[1];
    if (clipmap_tier_ >= 0) {
        rs.scene_clipmap = static_cast<renderer::SceneClipmapTier>(clipmap_tier_);
        if (rs.scene_clipmap != renderer::SceneClipmapTier::Off) rs.dynamic_gi = true;
    }
    if (gi_tier_ >= 0) {
        rs.scene_clipmap = static_cast<renderer::SceneClipmapTier>(gi_tier_);
        rs.dynamic_gi = gi_tier_ > 0;
        rs.gi_bounce = gi_tier_ > 0 ? renderer::GiBounce::Pixel : renderer::GiBounce::Off;
        rs.final_gather = gi_tier_ == 3 ? renderer::FinalGather::High : gi_tier_ == 2 ? renderer::FinalGather::Medium : renderer::FinalGather::Off;
        if (gi_tier_ >= 2) rs.depth_normals_prepass = true;
        if (gi_tier_ == 2) rs.msaa = 1;
    }
    if (reflections_tier_ >= 0) rs.reflections = static_cast<renderer::ReflectionsTier>(reflections_tier_);
    if (sun_visibility_ >= 0) rs.sun_visibility = sun_visibility_ > 0;
    if (cull_stage_set_) rs.cull_stage = cull_stage_;
    if (draw_count_ >= 0) rs.draw_count = draw_count_ != 0;
    if (occlusion_ >= 0) rs.occlusion = static_cast<renderer::Occlusion>(occlusion_);
    if (portals_ >= 0) rs.portals = static_cast<renderer::Portals>(portals_);
    if (occlusion_shadows_ >= 0) rs.occlusion_shadows = static_cast<renderer::Occlusion>(occlusion_shadows_);
    if (occlusion_depth_normals_ >= 0) rs.occlusion_depth_normals = static_cast<renderer::Occlusion>(occlusion_depth_normals_);
    if (vegetation_cells_ >= 0) rs.vegetation_cells = vegetation_cells_ != 0;
    if (vegetation_stage_ >= 0) rs.vegetation_stage = static_cast<renderer::VegetationStage>(vegetation_stage_);
    rs.freeze_culling = freeze_culling_;
    renderer::ExtractedCamera& cam = *view_camera_;
    Camera scene_camera = s_.camera;
    cam.camera = viewport_camera(s_.camera);
    apply_exposure(cam.camera, *world, s_.camera, s_.view_look);
    if (!k.draw_post) { rs.post = false; cam.camera.post_processing = false; cam.camera.dithering = false; }
    rs.neutral_light = k.neutral;
    rs.neutral_turn = k.light.turn;
    rs.neutral_height = k.light.height;
    rs.effects = effects;
    if (s_.camera.mode_2d) rs.effects.clouds = rs.effects.fog = rs.effects.precipitation = false;
    expose(rs, k, start);
    cam.world = camera_world(s_.camera);
    cam.valid = true;
    cam.entity = 0;
    if (game_pixels_active(s_)) {
        const std::vector<renderer::CameraEntry> cameras = renderer::cameras_in_render_order(*world);
        const renderer::CameraEntry* chosen = nullptr;
        const scene::Camera2D* grid = nullptr;
        for (auto it = cameras.rbegin(); it != cameras.rend(); ++it) {
            if (it->camera.target_texture.id != 0) continue;
            if (const auto* g2 = world->get_read<scene::Camera2D>(it->entity); g2 != nullptr) { chosen = &(*it); grid = g2; break; }
        }
        if (chosen != nullptr && grid != nullptr) {
            renderer::Camera fitted_cam = chosen->camera;
            renderer::Mat4 fitted_world = scene::transforms_scheduled(*world) ? scene::world_of(*world, chosen->entity) : chosen->world;
            const float live_pos[2] = {fitted_world.m[12], fitted_world.m[13]};
            const GamePixelsCamera gp = game_pixels_camera(s_, width_, height_, live_pos);
            if (gp.active && renderer::fit_camera_2d(*grid, gp.preset_w, gp.preset_h, fitted_cam, fitted_world)) {
                scene_camera = gp.view_camera;
                cam.camera = fitted_cam;
                cam.camera.viewport = {0.0f, 0.0f, 1.0f, 1.0f};
                cam.camera.aspect = static_cast<float>(width_) / static_cast<float>(std::max(1u, height_));
                cam.camera.ortho_size = gp.view_camera.ortho_size;
                cam.world = fitted_world;
                cam.world.m[12] = gp.view_camera.x;
                cam.world.m[13] = gp.view_camera.y;
                rs.parallax_camera_2d = chosen->entity.id();
                rs.post = false;
                rs.aa_method = renderer::AaMethod::None;
                rs.render_scale = 1.0f;
                rs.neutral_light = false;
                rs.effects = renderer::ViewEffects{};
                frame_width_ = width_;
                frame_height_ = height_;
                ground_scale_[0] = ground_scale_[1] = 1.0f;
            }
        }
    }
    rs.view = &cam;
    scripting::bindings::ui_scene_panels(*renderer_, *world, rs);
    if (!s_.playing() && cloth_playing_) rs.time_seconds = cloth_time_;
    if (s_.playing() && s_.simulation() != nullptr) {
        const sim::Simulation& played = *s_.simulation();
        player::detail::set_picture_clock(rs, played, played, k.whole_clock);
    }
    else {
        if (clock_.active()) { rs.time_seconds = clock_.seconds(); rs.post_time = renderer::post_time_of(rs.time_seconds); }
        if (!clock_.animate()) rs.lod_cross_fade_duration = 0;  // a time that stands still never leaves the level before
    }
    view_time_ = rs.time_seconds;
    view_post_time_ = rs.post_time;
    rg::Graph& g = *graph_;
    g.begin();
    r::TextureDesc sd;
    sd.width = width_; sd.height = height_;
    sd.format = r::Format::RGBA16Float;
    sd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    sd.name = "editor-viewport-scene";
    const rg::TextureId scene = g.create_texture(sd);
    mask_ = depth_ = ids_id_ = ground_ = linear_ = {};
    auto& fx = graph_preview(s_);
    fx.attach(s_, *renderer_);
    ecs::Entity sampled;
    std::uint64_t authored = 0;
    if (!s_.playing() && !showing_stream() && preview_.entity.valid() && preview_.model == "sprite-sheet") {
        const auto actor = edit_mirror(s_).entity(preview_.entity);
        renderer::Flipbook book;
        std::string reason;
        if (actor.valid() && actor_book(*world, actor, book, reason)) {
            if (const auto* clip = book.find(schema::intern(preview_.clip))) {
                const auto tick = core::saturate_cast<std::uint32_t>(std::floor(static_cast<double>(preview_.time) * s_.sim_base_hz + 0.00001));
                bool entered = false;
                world->advance_tick();
                sampled = actor;
                auto& sprite = world->get<renderer::SpriteRenderer>(actor)->sprite;
                authored = sprite.id;
                sprite = clip->sample(tick, entered).sprite;
            }
        }
    }
    if (!s_.playing() && !showing_stream()) {
        const float aspect = static_cast<float>(width_) / static_cast<float>(std::max(1u, height_));
        const float rx = cam.world.m[0], ry = cam.world.m[1], rz = cam.world.m[2];
        const float ux = cam.world.m[4], uy = cam.world.m[5], uz = cam.world.m[6];
        const float fwx = -cam.world.m[8], fwy = -cam.world.m[9], fwz = -cam.world.m[10];
        const float ex = cam.world.m[12], ey = cam.world.m[13], ez = cam.world.m[14];
        physics::TileViewRect tile_rect{};
        if (cam.camera.orthographic) {
            const float hh = std::max(0.05f, cam.camera.ortho_size);
            const float hw = hh * aspect;
            if (std::fabs(fwz) > 0.05f) {
                tile_rect.min_x = tile_rect.min_y = std::numeric_limits<float>::max();
                tile_rect.max_x = tile_rect.max_y = std::numeric_limits<float>::lowest();
                for (const float sx : {-hw, hw}) {
                    for (const float sy : {-hh, hh}) {
                        const float ox = ex + rx * sx + ux * sy;
                        const float oy = ey + ry * sx + uy * sy;
                        const float oz = ez + rz * sx + uz * sy;
                        const float t = -oz / fwz;
                        const float wx = ox + fwx * t, wy = oy + fwy * t;
                        tile_rect.min_x = std::min(tile_rect.min_x, wx);
                        tile_rect.max_x = std::max(tile_rect.max_x, wx);
                        tile_rect.min_y = std::min(tile_rect.min_y, wy);
                        tile_rect.max_y = std::max(tile_rect.max_y, wy);
                    }
                }
            } else {
                const float r = std::max(hw, hh);
                tile_rect = {ex - r, ey - r, ex + r, ey + r};
            }
        } else {
            const float th = std::tan(cam.camera.fov * kPi / 360.0f);
            const float tw = th * aspect;
            bool all_hit = true;
            tile_rect.min_x = tile_rect.min_y = std::numeric_limits<float>::max();
            tile_rect.max_x = tile_rect.max_y = std::numeric_limits<float>::lowest();
            for (const float sx : {-tw, tw}) {
                for (const float sy : {-th, th}) {
                    const float dx = fwx + rx * sx + ux * sy;
                    const float dy = fwy + ry * sx + uy * sy;
                    const float dz = fwz + rz * sx + uz * sy;
                    if (std::fabs(dz) < 1e-4f) { all_hit = false; break; }
                    const float t = -ez / dz;
                    if (!(t > 0.0f && t < 5000.0f)) { all_hit = false; break; }
                    const float wx = ex + dx * t, wy = ey + dy * t;
                    tile_rect.min_x = std::min(tile_rect.min_x, wx);
                    tile_rect.max_x = std::max(tile_rect.max_x, wx);
                    tile_rect.min_y = std::min(tile_rect.min_y, wy);
                    tile_rect.max_y = std::max(tile_rect.max_y, wy);
                }
                if (!all_hit) break;
            }
            if (!all_hit) {
                const float span = std::max(16.0f, s_.camera.focus * std::max(th, tw) * 2.0f);
                const float cx = ex + fwx * s_.camera.focus, cy = ey + fwy * s_.camera.focus;
                tile_rect = {cx - span, cy - span, cx + span, cy + span};
            }
        }
        std::string tile_err;
        if (!edit_mirror(s_).stream_edit_tiles(tile_rect, s_.view_overlays.tiles, edit_tile_stats_, tile_err) && !tile_err.empty() && tile_err != edit_tile_error_) {
            edit_tile_error_ = tile_err;
            s_.log(core::Severity::Warning, "viewport", "tile layer: " + tile_err);
        } else if (tile_err.empty()) {
            edit_tile_error_.clear();
        }
        if (edit_tile_stats_.loaded > 0 || edit_tile_stats_.unloaded > 0) hold_hidden(*world);
        const TilePalette* tp = find_tile_palette(s_);
        const bool dim_others = tp != nullptr && tp->dim_other_layers && tp->active_layer.valid();
        const ecs::Entity active_ent = dim_others ? edit_mirror(s_).entity(tp->active_layer) : ecs::Entity{};
        const std::uint64_t active_id = active_ent.valid() ? active_ent.id() : 0;
        const std::uint64_t world_struct = edit_mirror(s_).structure();
        const bool dim_changed = dim_others != edit_tile_dim_applied_ || active_id != edit_tile_dim_active_ ||
                                 world_struct != edit_tile_dim_world_ || edit_tile_stats_.loaded > 0 ||
                                 edit_tile_stats_.hash != edit_tile_dim_hash_;
        if (dim_changed && (dim_others || edit_tile_dim_applied_)) {
            ecs::Query rq(*world, ecs::QueryDesc{{ecs::type_id<physics::TileResident2D>()}, {}, {}, {}, false});
            for (const ecs::ChunkView& ch : rq.chunks()) {
                const auto res = ch.get_read<physics::TileResident2D>();
                for (std::uint32_t i = 0; i < ch.count; ++i) {
                    const float alpha = (dim_others && active_id != 0 && res[i].layer.id != active_id) ? 0.35f : 1.0f;
                    for (const schema::EntityRef child : ecs::children_of(*world, ch.entities()[i])) {
                        const ecs::Entity ce = ecs::Entity::from_id(child.id);
                        const auto* sr_r = world->get_read<renderer::SpriteRenderer>(ce);
                        if (sr_r != nullptr && sr_r->color.a != alpha) world->get<renderer::SpriteRenderer>(ce)->color.a = alpha;
                    }
                }
            }
        }
        edit_tile_dim_applied_ = dim_others;
        edit_tile_dim_active_ = active_id;
        edit_tile_dim_world_ = world_struct;
        edit_tile_dim_hash_ = edit_tile_stats_.hash;
    } else {
        edit_tile_stats_.pending = 0;
    }
    renderer_->render(*world, g, scene, rs);
    if (sampled.valid()) {
        world->advance_tick();
        world->get<renderer::SpriteRenderer>(sampled)->sprite.id = authored;
    }
    fx.detach(*renderer_);
    // an object whose stand-in surface is still made is nowhere in this frame: the picture before it stays
    if (renderer_->stats().stand_in_waiting != 0) return hold_frame(error);
    // a window keeps the picture before it until the exposure is metered
    const bool held = s_.in_window() && renderer_->stats().exposure_unmetered && !picture_ && !settling_ && !reads_back_;
    r::TextureDesc hd = sd;
    hd.format = r::Format::RGBA8Unorm;
    hd.name = "editor-viewport-held";
    const rg::TextureId display = held ? g.create_texture(hd) : g.import_texture(display_, display_state_, "editor-viewport");
    renderer::Renderer::PostProgram* program = view_program(*renderer_, "fsDisplay", error);
    if (program == nullptr) { g.release(); return false; }
    const auto* gizmos = clean_ ? nullptr : &collect_gizmos(s_, static_cast<float>(width_) / scale_, static_cast<float>(height_) / scale_, &scene_camera);
    DisplayParams params{};
    {
        float rt[3], up[3], fw[3], eye[3];
        camera_axes(s_.camera, rt, up, fw);
        camera_render_eye(s_.camera, eye);
        scene::Mat4 rotation = camera_world(s_.camera);
        rotation.at(0, 3) = rotation.at(1, 3) = rotation.at(2, 3) = 0;
        const float aspect = static_cast<float>(width_) / static_cast<float>(height_);
        const scene::Mat4 vp = renderer::camera_projection(cam.camera, aspect) * rotation.inverse_rigid();
        std::memcpy(params.inverse_view_projection, vp.inverse().m, sizeof params.inverse_view_projection);
        params.camera[0] = eye[0]; params.camera[1] = eye[1]; params.camera[2] = eye[2];
        params.camera[3] = std::max(60.0f, std::fabs(s_.camera.y) * 30.0f);
        params.forward[0] = fw[0]; params.forward[1] = fw[1]; params.forward[2] = fw[2]; params.forward[3] = mask_.valid() && gizmos ? 1.0f : 0.0f;  // the grid asks for the depth also while nothing is chosen
        params.ground[0] = ground_scale_[0]; params.ground[1] = ground_scale_[1]; params.ground[2] = ground_.valid() && overlays_shown() ? 1.0f : 0.0f;
        const UserPreferences& prefs = user_preferences(s_);
        params.outline[0] = prefs.selection_outline[0]; params.outline[1] = prefs.selection_outline[1]; params.outline[2] = prefs.selection_outline[2];
        const float outline = gizmos && gizmos->outline ? gizmos->outline->width : 2;
        params.outline[3] = gizmos && (gizmos->outline || picked_) ? std::max(1.0f, std::round(outline * scale_)) : 0.0f;
        params.grid[0] = 0.22f; params.grid[1] = 0.45f; params.grid[2] = (overlays_shown() && !s_.camera.mode_2d) ? 1.0f : 0.0f; params.grid[3] = scale_;  // lines a point wide at any scale
        params.grid_color[0] = prefs.grid[0]; params.grid_color[1] = prefs.grid[1]; params.grid_color[2] = prefs.grid[2]; params.grid_color[3] = 1.0f;
        // with snapping on the grid is the move step's, its coarse lines ten of them; a metre without
        float fine = s_.snap.enabled ? s_.snap.move : 1.0f;
        if (s_.camera.orthographic) {
            const float view_h = std::max(1.0f, static_cast<float>(height_) / std::max(0.5f, scale_));
            const float min_cell = (2.0f * s_.camera.ortho_size / view_h) * 8.0f;
            while (fine < min_cell && fine < 10000.0f) fine *= 10.0f;
        }
        params.cells[0] = fine;
        params.cells[1] = fine * 10.0f;
        params.cells[2] = static_cast<float>(camera_grid_plane(s_.camera));
        params.cells[3] = s_.camera.orthographic ? s_.camera.ortho_size : 0.0f;
        params.right[0] = rt[0]; params.right[1] = rt[1]; params.right[2] = rt[2]; params.right[3] = 0.0f;
        params.up[0] = up[0]; params.up[1] = up[1]; params.up[2] = up[2]; params.up[3] = 0.0f;
        params.size[0] = static_cast<float>(width_); params.size[1] = static_cast<float>(height_); params.size[2] = 1.0f / static_cast<float>(width_); params.size[3] = 1.0f / static_cast<float>(height_);
    }
    const rg::BufferId pb = renderer_->frame_constants(g, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params), sizeof params), "editor-viewport-display");
    const std::uint32_t point = renderer_->sampler_index(false, false);
    renderer_->add_fullscreen_pass(g, "editor-viewport-display", program, {scene, mask_.valid() ? mask_ : scene, depth_.valid() ? depth_ : scene, ground_.valid() ? ground_ : scene}, display, width_, height_, [point](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
        const std::uint32_t push[5] = {idx[0], idx[1], idx[2], idx[3], point};
        std::memcpy(out, push, sizeof push);
        return sizeof push;
    }, pb);
    if (labels && programs_->labels && programs_->labels->canvas.valid())
        programs_->labels->record(g, display, *renderer_, *world, rs, width_, height_, std::max(0.5f, scale_), !s_.playing() || settling_);
    else if (programs_->labels) programs_->labels->sheet.reset();
    if (!clean_) record_overlay(g, display);
    live_gizmos_ = gizmos ? gizmos->live_hash : 0;
    gizmo_version_ = s_.version();
    if (gizmos) record_gizmos(g, display, *gizmos, width_, height_, depth_, ground_, ids_partial_ || surface_ids_ ? rg::TextureId{} : ids_id_, ground_scale_, gizmo_entities_);
    const rg::TextureId cover = depth_.valid() && !ids_partial_ ? id_pass_->record_cover(g, ground_, ground_scale_) : rg::TextureId{};
    record_drawn(g);
    if (!held) g.export_resource(display, r::ResourceState::ShaderRead);
    if (ids_id_.valid()) g.export_resource(ids_id_, r::ResourceState::CopySource);
    if (depth_.valid()) g.export_resource(depth_, r::ResourceState::CopySource);
    if (!g.compile()) { error = "the scene view's render graph did not compile"; g.release(); return false; }
    g.execute();
    levels_ = renderer_->levels_left();  // before the uploads, so the last levels to come are drawn
    if (showing_stream()) stream_->upload(upload_time());
    bool replaced = false;
    if (awaits_ != nullptr) {
        awaits_->register_graph_schemas();
        awaits_->publish_models();
        const std::uint64_t shown = awaits_->counters().replaced;  // what this upload replaces the next frame draws
        replaced = std::exchange(replaced_drawn_, shown) != shown;
        awaits_->upload(upload_time());
    } else if (renderer::ImpostorsBeside* beside = renderer_->impostors_beside(); beside != nullptr) {
        std::uint64_t spent = 0;
        beside->upload(upload_time().until(), spent);  // no streamer to do it
    }
    if (!held) { display_state_ = g.final_state(display); shown_ = true; }
    if (ids_id_.valid()) id_pass_->ids_state_ = g.final_state(ids_id_);
    if (depth_.valid()) id_pass_->depth_state_ = g.final_state(depth_);
    cover_drawn_ = cover.valid();
    if (cover_drawn_) id_pass_->cover_state_ = g.final_state(cover);
    const double gpu = scene_gpu_ms(g.frame_data());
    stats_.passes = 0;
    for (const rg::PassStats& p : g.frame_data().passes) stats_.passes += p.culled ? 0 : 1;
    if (gpu > 0) stats_.gpu_ms = gpu;
    stats_.cpu_ms = static_cast<double>(platform::monotonic_ns() - start) / 1e6;
    ++stats_.renders;
    stats_.render_scale = k.scale;
    // the rate: the frames of each second that had one
    const std::int64_t done = platform::monotonic_ns();
    if (rate_from_ns_ == 0 || done - rate_from_ns_ > 2'000'000'000) { rate_from_ns_ = done; rate_frames_ = 0; }
    ++rate_frames_;
    if (done - rate_from_ns_ >= 1'000'000'000) { stats_.frames_per_second = static_cast<double>(rate_frames_) * 1e9 / static_cast<double>(done - rate_from_ns_); rate_from_ns_ = done; rate_frames_ = 0; }
    rendered_ns_ = done;
    stats_.id_frames += ids_id_.valid() && !ids_partial_ ? 1 : 0;
    // a 1:1 frame of a resting camera or a synchronous settling frame (capture, pick, startup settle) is no measure for Auto's step
    if (!settling_ && gpu > 0 && k.scale <= moving_scale()) auto_scale_frame(stats_.gpu_ms);
    converging_ = changed ? renderer_->still_frames() - 1 : (converging_ > 0 ? converging_ - 1 : 0);
    // the scene clipmap builds over frames: the view repaints until it has settled
    if (const renderer::SceneClipmap* clipmap = renderer_->scene_clipmap(); clipmap != nullptr && clipmap->tier() != renderer::SceneClipmapTier::Off && !clipmap->stats().settled) converging_ = std::max<std::uint32_t>(converging_, 1);
    // what a source makes off the frame arrives in a later one: the view draws on, and past it until the histories converged
    const bool sources = renderer_->unsettled() || (labels && programs_->labels && programs_->labels->waiting);
    if (sources || sources_arriving_) converging_ = std::max(converging_, renderer_->still_frames());
    sources_arriving_ = sources;
    ViewLoads work = loads();
    loading_ = work.total();
    work.stencil = !stencil_known_ || renderer_->stencil_turns();
    if (const std::string slow = load_watch_.slow(work, start); !slow.empty()) {
        std::string names = awaits_ != nullptr ? awaits_->pending_names() : std::string();
        if (names.empty() && stream_ != nullptr && stream_->assets != nullptr) names = stream_->assets->pending_names();
        ViewLoadWatch::warn("viewport", slow, renderer_.get(), std::move(names), s_.active() != nullptr ? s_.active()->name : std::string_view{});
    }
    // the picture that stands once all is there is the one its histories and its exposure come from
    const bool arriving = loading_ > 0 || greybox_pending_ || stream_arrives();
    if (std::exchange(arriving_, arriving) && !arriving) converging_ = std::max(converging_, renderer_->still_frames() - 1);
    rendered_ = k;
    has_rendered_ = true;
    redraw_ = false;
    // what arrived last changed the picture: the histories converge on it
    if (const bool waited = shader_wait_.waiting(); (!shader_wait_.frame(*renderer_, mode_held_) && waited) || replaced) converging_ = std::max(converging_, renderer_->still_frames() - 1);
    if (const bool comes = renderer_->environment_comes() || renderer_->reflection_probes_come() || renderer_->reflection_probes_lack() || renderer_->reflection_probes_due(); std::exchange(light_comes_, comes) && !comes) converging_ = std::max(converging_, renderer_->still_frames() - 1);
    if (in_window_ && !arriving && !shader_wait_.waiting()) renderer_->start_is_over();  // its first picture stands
    mode_waiting_ = mode_held_ ? std::max<std::size_t>(1, static_cast<std::size_t>(renderer_->off_frame_work().unfinished)) : renderer_->stats().view_waiting;
    // the exposure goes on after the picture stands, until it is at rest
    if (converging_ > 0 || arriving || replaced || shader_wait_.waiting()) exposure_since_ = exposure_clock_;
    else if (const renderer::RenderStats& st = renderer_->stats(); (st.exposure_settles && (st.exposure_histogram || st.exposure_mean)) || st.exposure_waits) converging_ = 1;  // a data mode meters nothing
    if ((!s_.playing() || s_.paused()) && (arriving || light_comes_ || shader_wait_.waiting() || documents_due())) renderer_->note_partial_picture();
    if (k.debug_view == 0) s_.note_exposure(Session::ExposedView::Scene, renderer_->stats().exposure_place);
    if (picture_) {
        // a picture shows no preview card: its preview stays as it is
    } else if (camera_preview_active(s_)) {
        std::string perr;
        if (!render_camera_preview_in_frame(*world, perr) && !perr.empty()) s_.log(core::Severity::Warning, "viewport", perr);
    } else {
        cam_preview_ready_ = false;
    }
    renderer_->release_unused_camera_graphs();
    return true;
}

bool SceneView::ensure_camera_preview_targets(std::string& error) {
    if (cam_preview_.valid() && cam_preview_hdr_.valid()) return true;
    if (device_ == nullptr) { error = "no graphics device"; return false; }
    const bool hdr_rt = device_->capabilities().hdr_targets && device_->supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
    r::TextureDesc hd;
    hd.width = kCameraPreviewWidth; hd.height = kCameraPreviewHeight;
    hd.format = hdr_rt ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    hd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    hd.name = "editor-camera-preview-hdr";
    cam_preview_hdr_ = device_->create_texture(hd);
    r::TextureDesc d;
    d.width = kCameraPreviewWidth; d.height = kCameraPreviewHeight;
    d.format = r::Format::RGBA8Unorm;
    d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
    d.name = "editor-camera-preview";
    cam_preview_ = device_->create_texture(d);
    cam_preview_hdr_state_ = cam_preview_state_ = r::ResourceState::Common;
    if (!cam_preview_.valid() || !cam_preview_hdr_.valid()) { error = "cannot create camera preview targets"; return false; }
    return true;
}

bool SceneView::render_camera_preview_in_frame(ecs::World& world, std::string& error) {
    renderer::ExtractedCamera cam;
    std::uint64_t pk = 0;
    if (!extract_selected_camera(s_, cam, pk)) { cam_preview_ready_ = false; return true; }
    // the view's own camera, size and aids change nothing in the preview
    Key content = rendered_;
    const Key view_only{};
    std::memcpy(content.camera, view_only.camera, sizeof content.camera);
    content.width = view_only.width; content.height = view_only.height; content.scale = view_only.scale;
    content.selection = view_only.selection; content.overlay = view_only.overlay; content.overlays = view_only.overlays; content.clean = view_only.clean;
    content.grid = view_only.grid; content.culling = view_only.culling; content.debug_view = view_only.debug_view;
    content.wireframe_barycentric = view_only.wireframe_barycentric; content.draw_post = view_only.draw_post;
    if (!cam_preview_ready_ || pk != cam_preview_key_ || !(content == cam_preview_content_)) cam_preview_left_ = renderer_->still_frames();
    else if (loading_ > 0 || cam_preview_loading_) cam_preview_left_ = std::max<std::uint32_t>(cam_preview_left_, 1);
    if (cam_preview_left_ == 0 && cam_preview_.valid()) return true;
    cam_preview_loading_ = loading_ > 0;
    if (!ensure_camera_preview_targets(error)) return false;
    renderer::RenderSettings rs = *settings_;
    rs.neutral_light = rendered_.neutral;
    rs.neutral_turn = rendered_.light.turn;
    rs.neutral_height = rendered_.light.height;
    rs.effects = shown_effects(rendered_.effects, graph_preview(s_).enabled);  // the weather and the particles of a frame are gathered once, for the view
    rs.width = kCameraPreviewWidth; rs.height = kCameraPreviewHeight;
    rs.time_seconds = view_time_;
    rs.post_time = view_post_time_;
    rs.render_scale = 1;
    rs.debug_view = 0;
    rs.aa_method = renderer::AaMethod::None;
    rs.occlusion = renderer::Occlusion::Off;
    rs.freeze_culling = false;
    rs.reference_offset = false;
    rs.lod_cross_fade = false;  // the picture stands still, a fade in it would stay half done
    if (!renderer_->render_secondary_camera(world, cam, cam_preview_hdr_, cam_preview_hdr_state_, kCameraPreviewWidth, kCameraPreviewHeight, rs)) {
        error = "camera preview render failed";
        return false;
    }
    renderer::Renderer::PostProgram* program = renderer_->fullscreen_program(viewport_shader("viewport.slang"), "fsDisplay", r::Format::RGBA8Unorm, 1, renderer::Renderer::Blend::None, error);
    if (program == nullptr) return false;
    rg::Graph& g = *graph_;
    g.begin();
    const rg::TextureId src = g.import_texture(cam_preview_hdr_, cam_preview_hdr_state_, "editor-camera-preview-hdr");
    const rg::TextureId dst = g.import_texture(cam_preview_, cam_preview_state_, "editor-camera-preview");
    ViewDisplay{program, {}}.record(*renderer_, g, src, dst, kCameraPreviewWidth, kCameraPreviewHeight);
    g.export_resource(src, r::ResourceState::ShaderRead);
    g.export_resource(dst, r::ResourceState::ShaderRead);
    if (!g.compile()) { error = "camera preview display graph did not compile"; g.release(); return false; }
    g.execute();
    cam_preview_hdr_state_ = g.final_state(src);
    cam_preview_state_ = g.final_state(dst);
    cam_preview_key_ = pk;
    cam_preview_content_ = content;
    // the scene clipmap still builds: the preview goes on with the view
    if (cam_preview_left_ > 1 || converging_ == 0) --cam_preview_left_;
    ++cam_preview_renders_;
    cam_preview_ready_ = true;
    return true;
}

bool SceneView::pictures_waiting() const noexcept {
    return (renderer_ != nullptr && renderer_->pictures_waiting() != 0) || std::ranges::any_of(looks_, [](const Look& l) { return !l.queued; });
}

void SceneView::queue_looks() {
    if (looks_.empty()) return;
    const std::int64_t now = platform::monotonic_ns();
    for (std::size_t i = 0; i < looks_.size(); ++i) {
        Look& l = looks_[i];
        if (!l.queued) {
            ViewLacks lacks;  // a pick takes what stands
            if (!l.picture->words) lacks = lacks_from(i);
            else if (showing_stream()) stream_->lacks(i, lacks);
            // what an edit brings is asked for by the frame that draws it
            const bool asked = std::exchange(l.seen, true) || edits_drawn();
            if ((!asked || lacks.comes) && now < l.until_ns) continue;
            l.picture->lacks = std::move(lacks.names);
            renderer_->queue_picture(l.picture);
            l.queued = true;
            l.until_ns = 0;
        }
        if (l.queued && l.picture->ended && l.until_ns == 0) l.until_ns = now + kLookRestNs;
    }
    if (!showing_stream()) std::erase_if(looks_, [](const Look& l) { return l.queued; });  // no chunks to keep
}

bool SceneView::queue_picture(const Camera& camera, const std::shared_ptr<renderer::ViewPicture>& picture, std::string& error) {
    if (!ensure_renderer(error, false) || renderer_ == nullptr) {
        if (error.empty()) error = "the view still prepares its shaders: ask again";
        return false;
    }
    ecs::World* world = shown_world();
    if (world == nullptr) { error = "no world to draw"; return false; }
    constexpr std::uint64_t kPictureCamera = ~std::uint64_t{0};
    picture->camera.camera = viewport_camera(camera);
    apply_exposure(picture->camera.camera, *world, camera, s_.view_look);
    picture->camera.world = camera_world(camera);
    picture->camera.valid = true;
    picture->camera.entity = kPictureCamera;
    if (picture->words) {
        std::erase_if(gizmo_cameras_, [](const auto& entry) { return entry.picture.expired(); });
        gizmo_cameras_.push_back({picture, camera, {}});
    }
    if (picture->words && !showing_stream()) { renderer_->queue_picture(picture); return true; }
    // the next picture from the same place takes the last one's chunks over
    const auto from_there = [&](const Look& l) { return l.picture->ended && std::fabs(l.camera.x - camera.x) < 1 && std::fabs(l.camera.y - camera.y) < 1 && std::fabs(l.camera.z - camera.z) < 1; };
    auto look = std::ranges::find_if(looks_, from_there);
    if (look == looks_.end()) look = looks_.insert(looks_.end(), Look{});
    *look = Look{camera, picture, platform::monotonic_ns() + ShaderWait::kPictureNs};
    return true;
}

void SceneView::draw_pictures() {
    if (renderer_ == nullptr || !pictures_waiting()) return;
    std::string error;
    if (render_now(error, false, false)) picture_error_.clear();
    else if (!error.empty()) {
        fail_pictures(error);
        if (std::exchange(picture_error_, error) != error) core::emit(core::Severity::Warning, "viewport", error);
    }
}

void SceneView::take_pictures() {
    picture_awaited_ = false;
    if (renderer_ != nullptr) renderer_->take_pictures();
}

// Only its client's looks draw the picture of a view the window does not show: with the client gone it keeps no loop awake.
bool SceneView::pictures_come() const noexcept { return renderer_ != nullptr && (renderer_->pictures_come() || ((wanted() || picture_awaited_) && pictures_waiting())); }

void SceneView::step_pictures() {
    take_pictures();
    if (!wanted()) draw_pictures();
    picture_awaited_ = true;
}

bool SceneView::render_now(std::string& error, bool settle, bool wait) {
    const StateMarksScope as_caller(shown_for(s_));
    // whoever asks in an open window: its view is drawn with the window's own scene, selection and camera
    std::optional<WindowScope> window;
    if (s_.frame_loop && jobs::started()) window.emplace(s_);
    // a settled frame binds and scans as the view did before it awaited; in a window nothing waits, the frame is what is in
    const bool in_steps = !settle && in_window_ && renderer_ == nullptr, asked = settle;
    settle = settle && !s_.in_window();
    struct Settling { bool& on; bool was; ~Settling() { on = was; } } settling{settling_, settling_};
    settling_ = settle;
    if (!ensure_renderer(error, asked || renderer_ == nullptr || project_ != s_.project_folder())) return false;
    if (in_steps) return true;  // the renderer's start had this frame, the next one draws
    if (!stale() && !pictures_waiting() && display_.valid()) return true;
    if (!s_.in_window()) r::wait_for_pause(*device_);
    else if (!device_->takes_work()) { error = "the graphics card does not answer after a hang: the Scene view draws again within seconds"; return false; }
    if (s_.close_device_frame) s_.close_device_frame();  // the editor's frame a gate call opened ends first
    const auto frame = [&] {
        device_->begin_frame();
        finish_greybox_ = true;
        waited_for_ = wait;
        const bool drew = render_in_frame(error);
        finish_greybox_ = waited_for_ = false;
        device_->end_frame();
        if (wait) device_->wait_idle();
        return drew;
    };
    bool ok = frame();
    if (!settle) return ok;
    const std::int64_t until = platform::monotonic_ns() + kAwaitSettleNs;
    // a world that still streams changes its light with every chunk: there one metering is enough
    const auto dark = [this] { return renderer_->stats().exposure_unmetered || (renderer_->stats().exposure_waits && !arriving_); };
    // a changed asset is read again, or no frame drew it yet
    const auto replacing = [this] {
        if (awaits_ == nullptr) return false;
        const renderer::StreamedAssetCounters c = awaits_->counters();
        return c.replacing != 0 || c.replaced != replaced_drawn_;
    };
    while (ok && (loading_ > 0 || replacing() || documents_due() || !stencil_known_ || rendered_.impostors != impostor_work().bound || renderer_->reflection_probes_due() || dark() || (!s_.playing() && edit_tile_stats_.pending > 0)) && platform::monotonic_ns() < until) ok = frame();
    if (ok && loading_ > 0) s_.log(core::Severity::Warning, "viewport", std::to_string(loading_) + " assets still loading after " + std::to_string(kAwaitSettleNs / 1'000'000'000) + " s: the frame shows them missing");
    return ok;
}

// A frame that is drawn and not shown: its uploads and its histories go on.
bool SceneView::hold_frame(std::string& error) {
    rg::Graph& g = *graph_;
    renderer_->note_partial_picture();
    if (ids_id_.valid()) g.export_resource(ids_id_, r::ResourceState::CopySource);
    if (depth_.valid()) g.export_resource(depth_, r::ResourceState::CopySource);
    if (!g.compile()) { error = "the scene view's render graph did not compile"; g.release(); return false; }
    g.execute();
    if (showing_stream()) stream_->upload(upload_time());
    if (awaits_ != nullptr) {
        awaits_->register_graph_schemas();
        awaits_->upload(upload_time());
    }
    if (ids_id_.valid()) id_pass_->ids_state_ = g.final_state(ids_id_);
    if (depth_.valid()) id_pass_->depth_state_ = g.final_state(depth_);
    ids_partial_ = true;  // these ids are no picture's: the next frame draws them again
    (void)shader_wait_.frame(*renderer_, true);
    ++stats_.held_frames;
    return true;
}

// The ids of a client's pick, drawn with its picture into targets of their own.
void SceneView::record_picture_ids(renderer::FeatureFrame& f) {
    renderer::ViewPicture* picture = renderer_ != nullptr ? renderer_->drawing_picture() : nullptr;
    if (picture == nullptr || !picture->words || f.width != picture->width || f.height != picture->height) return;
    if (!picture_ids_) picture_ids_ = std::make_unique<IdPass>(*device_, *renderer_, std::shared_ptr<IdPrograms>(programs_, &programs_->ids));
    std::string error;
    if (!picture_ids_->resize(f.width, f.height, error)) { s_.log(core::Severity::Error, "viewport", error); return; }
    std::vector<std::uint64_t> locked = marked_entities(s_.edit_marks.locked);
    std::sort(locked.begin(), locked.end());
    const float scale[2] = {1, 1};
    ViewportStats own;
    const rg::TextureId ground = draws_terrain() || !renderer_->ground_patches().empty() ? f.linear_depth : rg::TextureId{};
    picture_ids_->record(f, {}, locked, false, false, ground, scale, own, error);
    if (!error.empty()) s_.log(core::Severity::Error, "viewport", error);
    if (!picture_ids_->ids_id_.valid()) return;
    for (auto& [weak, camera, entities] : gizmo_cameras_) if (weak.lock().get() == picture) {
        const auto& frame = collect_gizmos(s_, static_cast<float>(f.width)/scale_, static_cast<float>(f.height)/scale_, &camera);
        record_gizmos(f.graph, {}, frame, f.width, f.height, picture_ids_->depth_, ground, picture_ids_->ids_id_, scale, entities);
        break;
    }
    f.graph.export_resource(picture_ids_->ids_id_, r::ResourceState::CopySource);
    f.graph.export_resource(picture_ids_->depth_, r::ResourceState::CopySource);
    picture_ids_->ids_state_ = picture_ids_->depth_state_ = r::ResourceState::CopySource;
    picture->texture = picture_ids_->ids_;
    if (!picture->two) return;
    const bool cover = picture_ids_->record_cover(f.graph, ground, scale).valid();
    if (cover) picture_ids_->cover_state_ = r::ResourceState::CopySource;
    picture->second = cover ? picture_ids_->cover_tex_ : picture_ids_->depth_tex_;
}

bool SceneView::render_whole(std::string& error, bool settle) {
    struct Whole { bool& on; ~Whole() { on = false; } } whole{whole_};
    whole_ = true;
    return render_now(error, settle);
}

void SceneView::record_ids(renderer::FeatureFrame& f) {
    if (f.camera.entity != 0) { record_picture_ids(f); return; }
    if (!id_pass_ || &f.graph != graph_.get() || f.width != frame_width_ || f.height != frame_height_) return;
    linear_ = f.linear_depth;
    linear_width_ = f.width;
    linear_height_ = f.height;
    const bool observe = why_wants(s_, false);
    ids_partial_ = !observe && !ids_full_ && f.linear_depth.valid();
    ground_ = draws_terrain() || !renderer_->ground_patches().empty() || ids_partial_ ? f.linear_depth : rg::TextureId{};
    std::vector<std::uint64_t> locked;
    if (!ids_partial_) {
        locked = marked_entities(s_.edit_marks.locked);
        std::sort(locked.begin(), locked.end());
    }
    std::string error;
    id_pass_->record(f, outline_shown() ? outlined() : std::vector<std::uint64_t>{}, locked, ids_partial_, overlays_shown(), ground_, ground_scale_, stats_, error, observe ? &s_ : nullptr);
    if (!error.empty() && renderer_error_.empty()) s_.log(core::Severity::Error, "viewport", error);
    mask_ = id_pass_->mask_;
    depth_ = id_pass_->depth_;
    ids_id_ = id_pass_->ids_id_;
}

void IdPass::record(renderer::FeatureFrame& f, std::span<const std::uint64_t> outlined, std::span<const std::uint64_t> locked,
                    bool partial, bool overlays, rg::TextureId ground, const float* ground_scale, ViewportStats& stats, std::string& error, Session* why_session) {
    mask_ = depth_ = ids_id_ = {};
    waits_ = false;
    if (!ids_.valid() || !programs_->make(error)) return;
    renderer::Renderer& rr = f.renderer;
    rr.store_slots_of(outlined, id_slots_);
    if (partial && (id_slots_.empty() || !overlays)) return;
    // the camera's own lists and records in the store: nothing per instance on the CPU, the GPU stage's arguments as the frame draws them
    struct Draw {
        r::PipelineHandle pipe;
        r::BufferHandle vertices, indices, count_args;
        std::uint32_t index_count, first_index, count, base, arg;
        std::int32_t base_vertex;
        std::uint64_t vertex_offset, index_offset, count_args_offset;
        r::IndexType index_type;
        bool sprite;
        std::uint32_t texture, sampler, array, window;  // a sprite run's page
        float base_alpha;                               // its material's base colour alpha
        bool mask;                                      // a mask's push or pop: its cutoff decides, it writes the stencil only
        bool stencil;                                   // it tests or writes the sprite masks' stencil, with `ref`
        std::uint8_t ref;
        std::uint64_t store_offset;
        std::uint32_t first_slot;
    };
    // sprite masks: the pass replays the frame's pushes, pops and interactions on a stencil plane of its own, so a sprite picks only
    // where it shows
    const bool stencil = rr.stencil_active() && std::any_of(rr.buckets().begin(), rr.buckets().end(), [](const renderer::Bucket& b) { return b.sprite_stencil != 0; });
    std::vector<Draw> draws;
    std::uint32_t listed = 0;
    for (const renderer::Bucket& b : rr.buckets()) {
        const std::uint32_t program = b.stands_for != 0xFFFFFFFFu ? b.stands_for : b.program;
        if (b.outline || (b.id_skip && !stencil) || b.procedural || b.draw_buffer.valid() || program == renderer::Renderer::kImpostorProgram || program == renderer::Renderer::kHlodProgram) continue;
        // A water grid has no store owner and takes its position from its own shader. Its front depth supplies the hit.
        if (b.sort_class == 1 && renderer::Renderer::program_is_water(program)) continue;
        // what no pass draws yet hides nothing of the grid and takes no click
        if (b.undrawn && b.sprite_stencil != 1 && b.sprite_stencil != 2) continue;
        if (b.gpu_arg == 0xFFFFFFFFu && b.instance_count == 0) continue;
        const renderer::GpuMesh* mesh = rr.meshes().mesh(b.mesh);
        if (mesh == nullptr || b.lod >= mesh->lods.size()) continue;
        const renderer::GpuLod& lod = mesh->lods[b.lod];
        const bool events = b.sprite_stencil == 1 || b.sprite_stencil == 2;
        const bool sprite = b.program == renderer::Renderer::kSpriteProgram || events;
        const bool tested = stencil && b.sprite_stencil != 0;
        const r::PipelineHandle pipe = programs_->pipeline(&rr, b.layout, sprite, stencil, tested ? b.stencil_state : 0u, events, ground.valid() && !sprite, waits_);
        if (!pipe.valid() || !lod.vertices.valid() || !lod.indices.valid()) continue;
        const renderer::GpuMaterial* page = sprite ? rr.materials().record(b.material) : nullptr;
        // a procedural bucket draws its own count, or the arguments its source wrote: the buffer past them holds earlier frames' vertices
        draws.push_back(Draw{pipe, lod.vertices, lod.indices, b.count_args, b.index_count != 0 ? b.index_count : lod.index_count, b.index_count != 0 ? b.first_index : 0u, b.instance_count, rr.draw_list_base(b), b.gpu_arg,
                             b.index_count != 0 ? static_cast<std::int32_t>(b.base_vertex) : 0, lod.vertex_offset, lod.index_offset, b.count_args_offset, lod.index_type, sprite,
                             page != nullptr ? page->base_map : 0u, page != nullptr ? page->sampler : 0u,
                             page != nullptr && (page->features & renderer::GpuMaterial::kFeatureSpriteArray) != 0 ? 1u : 0u, b.window, page != nullptr ? page->base_color[3] : 1.0f,
                             events, tested, tested ? b.stencil_ref : std::uint8_t{0}, b.store_offset, b.store_first});
        if (!events) listed += b.instance_count;
    }
    std::vector<std::uint32_t> selected = id_slots_;
    if (selected.empty()) selected.push_back(0xFFFFFFFFu);
    const r::BufferHandle table = rr.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(selected.data()), selected.size() * 4), r::BufferUsage::Storage, "editor-viewport-selected");
    const r::BufferHandle store = rr.store_buffer(), args = rr.draw_arguments();
    stats.instances = listed;
    stats.id_draws = static_cast<std::uint32_t>(draws.size());
    stats.selected_slots = static_cast<std::uint32_t>(id_slots_.size());
    if (!store.valid()) draws.clear();
    rg::Graph& g = f.graph;
    ids_id_ = g.import_texture(ids_, ids_state_, "editor-viewport-ids");
    r::TextureDesc md;
    md.width = width_; md.height = height_;
    md.format = r::Format::R8Unorm;
    md.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    md.name = "editor-viewport-mask";
    mask_ = g.create_texture(md);
    depth_ = g.import_texture(depth_tex_, depth_state_, "editor-viewport-depth");
    r::TextureDesc zd = md;
    zd.format = stencil ? r::Format::D32FloatS8 : r::Format::D32Float;
    zd.usage = r::TextureUsage::DepthStencil;
    zd.name = "editor-viewport-z";
    const auto order = renderer::camera_depth(*device_);
    const auto id_depth = [&] {
        rg::PassDepth depth;
        depth.texture = g.create_texture(zd);
        depth.clear_depth = order.clear();
        depth.store = r::StoreOp::DontCare;
        return depth;
    };
    rg::PassDesc p;
    p.name = "editor-viewport-ids";
    rg::PassAttachment a;
    a.load = r::LoadOp::Clear;
    a.store = r::StoreOp::Store;
    a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 0;
    a.texture = ids_id_;
    rg::PassAttachment m = a;
    m.texture = mask_;
    rg::PassAttachment d = a;
    d.texture = depth_;
    p.colors = {a, m, d};
    p.depth = id_depth();
    if (ground.valid()) p.reads.push_back(rg::ResourceUse{ground, rg::Access::ShaderRead});
    p.side_effects = true;
    IdPush push{};
    const auto& lens = f.camera.camera;
    const scene::Mat4 vp = order.projection(rr.frame_projection(), lens.near_plane, lens.far_plane, lens.orthographic) * f.view;  // without the temporal method's jitter
    std::memcpy(push.view_projection, vp.m, sizeof push.view_projection);
    push.record_step = rr.store_record_step();
    push.selected = static_cast<std::uint32_t>(id_slots_.size());
    push.ground_scale[0] = ground_scale[0]; push.ground_scale[1] = ground_scale[1];
    push.ortho_near = lens.orthographic ? (order.reversed ? lens.far_plane : lens.near_plane) : 0.0f;
    push.ortho_span = lens.orthographic ? order.bias(lens.far_plane - lens.near_plane) : 0.0f;
    const std::uint32_t w = width_, h = height_;
    const std::array<std::array<std::uint32_t, 2>, 2> slots{programs_->slots(false), programs_->slots(true)};
    const auto shared = std::make_shared<const std::vector<Draw>>(std::move(draws));
    const auto record = [shared, store, args, w, h, slots, ground, dev = device_](rg::PassContext& ctx, IdPush push, r::BufferHandle table, std::uint32_t flag) {
        if (ground.valid()) push.ground = dev->bindless_index(ctx.texture(ground));
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        r::PipelineHandle bound;
        std::uint32_t window = 0;
        std::uint64_t bound_store = 0;
        for (const Draw& dr : *shared) {
            if (!(dr.pipe == bound) || bound_store != dr.store_offset) {
                bound_store = dr.store_offset;
                ctx.list.set_pipeline(dr.pipe);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slots[dr.sprite ? 1 : 0][0], store, dr.store_offset);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slots[dr.sprite ? 1 : 0][1], table, 0);
                bound = dr.pipe;
            }
            // a sprite's page index counts in its material's bindless window, as the frame drew it
            if (dr.sprite && dr.window != window && dr.window != rhi::kInvalidBindless) { ctx.list.set_bindless_window(dr.window, 0); window = dr.window; }
            push.base = dr.base;
            push.first_slot = dr.first_slot;
            push.texture = dr.texture;
            push.sampler = dr.sampler;
            push.array = dr.array;
            push.base_alpha = dr.base_alpha;
            push.mask = dr.mask ? 1u | (flag & ~4u) : flag;  // a mask's push or pop writes its stencil whatever is selected
            if (dr.stencil) ctx.list.set_stencil_reference(dr.ref);
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.set_vertex_buffer(0, dr.vertices, dr.vertex_offset);
            ctx.list.set_index_buffer(dr.indices, dr.index_type, dr.index_offset);
            if (dr.count_args.valid()) ctx.list.draw_indexed_indirect(dr.count_args, dr.count_args_offset, 1, 20);
            else if (dr.arg != 0xFFFFFFFFu) ctx.list.draw_indexed_indirect(args, static_cast<std::uint64_t>(dr.arg) * 20, 1, 20);
            else ctx.list.draw_indexed(dr.index_count, dr.count, dr.first_index, dr.base_vertex, 0);
        }
        if (window != 0) ctx.list.set_bindless_window(0, 0);
    };
    p.execute = [record, push, table, only = partial ? 4u : 0u](rg::PassContext& ctx) { record(ctx, push, table, only); };
    const std::vector<rg::PassAttachment> colors = p.colors;
    (void)g.add_pass(std::move(p));
    if (partial) return;
    if (why_session) {
        std::vector<std::uint32_t> wanted;
        observation_ = why_begin(*why_session, f, w, h, wanted, waits_, *device_);
        if (observation_ && !wanted.empty()) {
            const auto buffer = rr.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(wanted.data()), wanted.size() * 4),
                                                       r::BufferUsage::Storage, "editor-why-slots");
            r::TextureDesc single = md;
            single.name = "editor-why-id";
            single.format = r::Format::R32Uint;
            single.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
            const auto alone = g.create_texture(single);
            rg::PassDesc one;
            one.name = "editor-why-alone";
            one.colors = colors;
            one.colors[0].texture = alone;
            one.colors[1].texture = g.create_texture(md);
            single.format = r::Format::R32Float;
            one.colors[2].texture = g.create_texture(single);
            one.depth = id_depth();
            if (ground.valid()) one.reads.push_back(rg::ResourceUse{ground, rg::Access::ShaderRead});
            auto ask = push;
            ask.selected = static_cast<std::uint32_t>(wanted.size());
            one.execute = [record, ask, buffer](rg::PassContext& ctx) { record(ctx, ask, buffer, 4u); };
            (void)g.add_pass(std::move(one));
            why_copy(*observation_, g, ids_id_, alone);
        }
    }
    // with locked entities the ids once more without them, so a click takes what lies behind; the mask and the depth stay the frame's
    if (locked.empty()) return;
    std::vector<std::uint32_t> locked_slots;
    rr.store_slots_of(locked, locked_slots);
    if (locked_slots.empty()) return;
    const r::BufferHandle left_out = rr.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(locked_slots.data()), locked_slots.size() * 4), r::BufferUsage::Storage, "editor-viewport-locked");
    md.name = "editor-viewport-mask-unused";
    r::TextureDesc dd = md;
    dd.format = r::Format::R32Float;
    dd.name = "editor-viewport-depth-unused";
    zd.name = "editor-viewport-z-pick";
    rg::PassDesc q;
    q.name = "editor-viewport-pick";
    q.colors = colors;
    q.colors[1].texture = g.create_texture(md);
    q.colors[2].texture = g.create_texture(dd);
    q.depth = id_depth();
    if (ground.valid()) q.reads.push_back(rg::ResourceUse{ground, rg::Access::ShaderRead});
    q.side_effects = true;
    push.selected = static_cast<std::uint32_t>(locked_slots.size());
    q.execute = [record, push, left_out](rg::PassContext& ctx) { record(ctx, push, left_out, 2u); };
    (void)g.add_pass(std::move(q));
}

// The frame with its id pass whole: drawn again when the one shown skipped it.
bool SceneView::render_with_ids(std::string& error) {
    const StateMarksScope as_caller(shown_for(s_));
    // a window waits for no renderer here: before its first one the view shows nothing to hit, after a re-import the old one answers
    const bool window = s_.in_window();
    if (window && renderer_ == nullptr && !shaders_ready()) { error = "the view still prepares its shaders: ask again"; return false; }
    const bool newest = !window || renderer_ == nullptr;
    ids_asked_ = true;
    bool ok = render_now(error, newest);
    if (ok && id_pass_ != nullptr && id_pass_->waits_) {
        const core::LoadWait held("the id pass's pipelines, for a reader that takes the ids at once");
        programs_->ids.finish();
        ids_asked_ = true;
        ok = render_now(error, newest);
    }
    ids_asked_ = false;
    return ok && !ids_partial_;
}

std::string SceneView::frame_time_text() const {
    char buf[128];
    const int percent = jage::core::saturate_cast<int>(std::round(static_cast<double>(stats_.render_scale) * 100));
    if (platform::monotonic_ns() - rendered_ns_ > 1'000'000'000) std::snprintf(buf, sizeof buf, "%.1f ms GPU  %.1f ms CPU  at rest  %d%%", stats_.gpu_ms, stats_.cpu_ms, percent);
    else std::snprintf(buf, sizeof buf, "%.1f ms GPU  %.1f ms CPU  %.0f fps  %d%%", stats_.gpu_ms, stats_.cpu_ms, stats_.frames_per_second, percent);
    std::string text = buf;
    if (clock_rests()) text += "  clock rests, editor in the background";
    else if (animating()) { std::snprintf(buf, sizeof buf, "  clock %.1f ms", clock_.cpu_ms()); text += buf; }
    if (systems_ != nullptr && systems_->cpu_ms() > 0) { std::snprintf(buf, sizeof buf, "  systems %.1f ms", systems_->cpu_ms()); text += buf; }
    return text;
}

float SceneView::moving_scale() const noexcept {
    if (s_.view_scale != 0) return std::clamp(static_cast<float>(s_.view_scale) / 100.0f, renderer::kRenderScaleMin, 1.0f);
    const double pixels = static_cast<double>(width_) * height_;
    const float fit = pixels > kAutoScalePixels ? static_cast<float>(std::sqrt(kAutoScalePixels / pixels)) : 1.0f;
    return std::clamp(fit * auto_step_, renderer::kRenderScaleMin, 1.0f);
}

bool SceneView::resting() const noexcept {
    const Camera& c = s_.camera;
    const float cam[8] = {c.x, c.y, c.z, c.yaw, c.pitch, c.fov, c.orthographic ? 1.0f : 0.0f, c.ortho_size};
    const double scale = static_cast<double>(moving_scale());
    return s_.view_scale == 0 && has_rendered_ && !animating() && scale < 1 && moving_ms_ <= kSharpBoundMs * scale * scale && std::memcmp(cam, rendered_.camera, sizeof cam) == 0 &&
           content_sequence() == rendered_.sequence;
}

// A resting view draws 1:1 from kSharpAfterNs after the last frame that moved, and the first frame that moves again is at the moving scale.
float SceneView::frame_scale() const noexcept { return picture_ || (resting() && platform::monotonic_ns() - moved_ns_ >= kSharpAfterNs) ? 1.0f : moving_scale(); }

std::uint64_t SceneView::full_set_bytes() const noexcept {
    // per pixel: colour, depth and linear depth at the sample count (16 bytes a sample), and 48 bytes of resolved targets
    const std::uint64_t samples = settings_ != nullptr ? std::max<std::uint32_t>(1, settings_->msaa) : 1;
    return static_cast<std::uint64_t>(width_) * height_ * (16 * samples + 48);
}

bool SceneView::keeps_both_sets() const noexcept { return device_ != nullptr && full_set_bytes() <= device_->capabilities().device_memory / 4; }

double scene_gpu_ms(const rendergraph::FrameData& frame) noexcept { return static_cast<double>(frame.gpu_own_ns) / 1e6; }

void SceneView::reset_auto_scale() noexcept { auto_step_ = 1; slow_frames_ = fast_frames_ = 0; }

void SceneView::auto_scale_frame(double gpu_ms) noexcept {
    if (s_.view_scale != 0) { reset_auto_scale(); return; }
    moving_ms_ = gpu_ms;
    // the step above draws 1 / kAutoStep squared as many pixels: it comes back when that time would hold the bound with room
    const double above = gpu_ms / (static_cast<double>(kAutoStep) * static_cast<double>(kAutoStep));
    slow_frames_ = gpu_ms > kAutoBoundMs ? slow_frames_ + 1 : 0;
    fast_frames_ = auto_step_ < 1 && above < kAutoBoundMs * kAutoRoom ? fast_frames_ + 1 : 0;
    if (slow_frames_ >= kAutoSlowFrames && moving_scale() > renderer::kRenderScaleMin) { auto_step_ *= kAutoStep; slow_frames_ = 0; }
    else if (fast_frames_ >= kAutoFastFrames) { auto_step_ = std::min(1.0f, auto_step_ / kAutoStep); fast_frames_ = 0; }
}

bool SceneView::read_ids(std::uint32_t x, std::uint32_t y, std::uint32_t& w, std::uint32_t& h, std::vector<std::uint32_t>& ids, std::string& error) {
    ids.clear();
    if (!render_with_ids(error)) return false;
    return id_pass_ && id_pass_->read(x, y, w, h, ids, error);
}

bool IdPass::read(std::uint32_t x, std::uint32_t y, std::uint32_t& w, std::uint32_t& h, std::vector<std::uint32_t>& ids, std::string& error) {
    return read_words(ids_, ids_state_, x, y, w, h, ids, error);
}

namespace {
// A marker's distance against what is drawn at its pixel.
bool behind(float distance, float drawn) { return drawn != 0 && distance > std::abs(drawn) * 1.01f + 0.05f; }
std::uint32_t pixel_in(float v, std::uint32_t size) { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, static_cast<float>(size - 1))); }
struct PixelBox {
    std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // both ends inside
    void add(std::uint32_t x, std::uint32_t y) { x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y); }
};
}  // namespace

void SceneView::covered(std::span<const std::array<float, 3>> points, std::vector<bool>& out) {
    out.assign(points.size(), false);
    if (points.empty() || !available()) return;
    PixelBox box{width_, height_, 0, 0};
    for (const auto& p : points) box.add(pixel_in(p[0], width_), pixel_in(p[1], height_));
    std::uint32_t w = box.x1 - box.x0 + 1, h = box.y1 - box.y0 + 1;
    std::vector<std::uint32_t> words;
    std::string error;
    if (!render_with_ids(error) || !id_pass_ || !id_pass_->read_words(cover_drawn_ ? id_pass_->cover_tex_ : id_pass_->depth_tex_, cover_drawn_ ? id_pass_->cover_state_ : id_pass_->depth_state_, box.x0, box.y0, w, h, words, error)) return;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const float drawn = std::bit_cast<float>(words[static_cast<std::size_t>(pixel_in(points[i][1], height_) - box.y0) * w + (pixel_in(points[i][0], width_) - box.x0)]);
        out[i] = behind(points[i][2] + gizmo_depth_offset_, drawn);
    }
}

// A rect of one of the id pass's 32-bit targets.
bool IdPass::read_words(rhi::TextureHandle texture, rhi::ResourceState state, std::uint32_t x, std::uint32_t y, std::uint32_t& w, std::uint32_t& h, std::vector<std::uint32_t>& ids, std::string& error) {
    if (!texture.valid() || state != r::ResourceState::CopySource) { error = "the id pass did not run"; return false; }
    x = std::min(x, width_ - 1); y = std::min(y, height_ - 1);
    w = std::clamp<std::uint32_t>(w, 1, width_ - x); h = std::clamp<std::uint32_t>(h, 1, height_ - y);
    const std::uint32_t pitch = r::texture_copy_pitch(w * 4);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(pitch) * h;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    bd.name = "editor-viewport-pick";
    const r::BufferHandle readback = device_->create_buffer(bd);
    r::CommandList* cl = device_->create_command_list(r::QueueType::Graphics, "editor-viewport-pick");
    cl->begin();
    r::TextureRegion region;
    region.x = x; region.y = y; region.width = w; region.height = h;
    cl->copy_texture_to_buffer(texture, region, readback, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    device_->wait(r::QueueType::Graphics, device_->submit(r::QueueType::Graphics, lists));
    const std::string lost = device_->lost_reason();  // no ids then, which is not the same as no hit
    const auto* bytes = lost.empty() ? static_cast<const std::uint8_t*>(device_->map(readback)) : nullptr;
    if (bytes != nullptr) {
        ids.resize(static_cast<std::size_t>(w) * h);
        for (std::uint32_t row = 0; row < h; ++row) std::memcpy(ids.data() + static_cast<std::size_t>(row) * w, bytes + static_cast<std::size_t>(row) * pitch, static_cast<std::size_t>(w) * 4);
    }
    if (lost.empty()) device_->unmap(readback);
    device_->destroy_command_list(cl);
    device_->destroy(readback);
    if (bytes == nullptr) { error = lost.empty() ? "the id readback did not map" : "the graphics device was lost: " + lost; return false; }
    return true;
}

// The document entities of drawn ones. A streamed world's are those of the first hit's document only, which the first pick opens.
bool SceneView::hits_of(const std::vector<std::uint64_t>& entities, std::vector<scene::LocalId>& out, std::string& document, bool active_only, std::string* opening) {
    const bool use_stream = showing_stream();
    document = use_stream && active_only && s_.active() != nullptr ? s_.active()->name : std::string();
    for (const std::uint64_t entity : entities) {
        scene::LocalId hit;
        if ((entity >> 32) == UINT32_MAX) {
            const auto* active = s_.active();
            if (!active || (!document.empty() && active->name != document)) continue;
            hit = scene::LocalId{static_cast<std::uint32_t>(entity)};
            if (!active->doc->find(hit)) continue;
            document = active->name;
        } else if (use_stream) {
            std::string owner, waits;
            if (!stream_->resolve(*stream_world_, entity, owner, hit, document, opening != nullptr ? &waits : nullptr)) {
                if (waits.empty()) continue;
                *opening = waits;
                return false;
            }
            if (document.empty()) document = owner;
            if (owner != document) continue;
        } else {
            hit = owner_of(entity);
        }
        if (hit.valid() && std::find(out.begin(), out.end(), hit) == out.end()) out.push_back(hit);
    }
    if (!use_stream) document = s_.active() != nullptr ? s_.active()->name : std::string();
    return true;
}

bool SceneView::pick(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::vector<scene::LocalId>& out, std::string& error, bool activate, bool active_only,
                     std::string* document, std::string* opening) {
    out.clear();
    std::vector<std::uint32_t> ids;
    if (!read_ids(x, y, w, h, ids, error)) return false;
    std::vector<std::uint64_t> entities = drawn_entities(ids);
    if (cover_drawn_ && ids.size() == 1 && !(ids.front() & 0x80000000u) && (renderer_->water_frame().front_depth != 0 || !renderer_->ground_patches().empty())) {
        std::vector<std::uint32_t> words;
        if (!id_pass_->read_words(id_pass_->cover_tex_, id_pass_->cover_state_, x, y, w, h, words, error)) return false;
        pick_surface(s_.camera, width_, height_, x, y, std::bit_cast<float>(words.front()), entities);
    }
    std::string in_document;
    if (!resolve_ids(entities, out, active_only, in_document, opening)) {
        pick_hits_ = {std::move(entities), activate, active_only};
        return true;
    }
    if (showing_stream() && activate && !in_document.empty()) s_.set_active(in_document);
    if (document != nullptr) *document = in_document;
    return true;
}

std::vector<std::uint64_t> SceneView::drawn_entities(std::span<const std::uint32_t> ids, const renderer::ViewPicture* picture) const {
    std::span<const std::uint64_t> owners;
    if (!picture) owners = gizmo_entities_;
    else for (const auto& entry : gizmo_cameras_) if (entry.picture.lock().get() == picture) owners = entry.entities;
    std::vector<std::uint32_t> seen;
    for (const std::uint32_t id : ids) if (id != 0 && std::find(seen.begin(), seen.end(), id) == seen.end()) seen.push_back(id);
    std::vector<std::uint64_t> entities;
    for (const std::uint32_t id : seen) {
        if ((id >> 30) == 2) entities.push_back(0xffffffff00000000ull | (id & 0x3fffffffu));
        else if ((id >> 30) == 3) {
            const auto index = id & 0x1fffffffu;
            if (index < owners.size()) entities.push_back(owners[index]);
        } else if (const std::uint64_t entity = renderer_ != nullptr ? renderer_->store_entity(id - 1) : 0; entity != 0) entities.push_back(entity);
    }
    return entities;
}

bool SceneView::resolve_ids(const std::vector<std::uint64_t>& entities, std::vector<scene::LocalId>& out, bool active_only, std::string& document, std::string* opening) {
    out.clear();
    if (hits_of(entities, out, document, active_only, opening)) return true;
    out.clear();
    return false;
}

void SceneView::pick_when_open(Picked then) {
    if (picked_ == nullptr && then == nullptr) return;
    picked_ = std::move(then);
    picked_hits_ = std::exchange(pick_hits_, {});
    picked_over_ = s_.selection_mark();
    redraw_ = true;  // the outline
}

void SceneView::after_pick(std::function<void()> then) {
    if (picked_ == nullptr) { then(); return; }
    picked_ = [first = std::move(picked_), then = std::move(then)](const std::vector<scene::LocalId>& hits, const std::string& document) { first(hits, document); then(); };
}

void SceneView::finish_pick() {
    if (picked_ == nullptr) return;
    if (const SelectionMark now = s_.selection_mark(); now.document != picked_over_.document || now.ids != picked_over_.ids || now.primary != picked_over_.primary) { pick_when_open(nullptr); return; }  // selected meanwhile: that counts
    std::vector<scene::LocalId> hits;
    std::string in_document, opening;
    if (showing_stream() && !hits_of(picked_hits_.entities, hits, in_document, picked_hits_.active_only, &opening)) return;
    const Picked then = std::exchange(picked_, nullptr);
    redraw_ = true;
    if (!showing_stream()) return;
    if (picked_hits_.activates && !in_document.empty()) s_.set_active(in_document);
    then(hits, in_document);
}

bool SceneView::pick_through(std::uint32_t x, std::uint32_t y, std::vector<Under>& out, std::string& error, std::string* opening) {
    std::vector<scene::LocalId> front;
    std::string document;
    if (!pick(x, y, 1, 1, front, error, false, false, &document, opening)) return false;
    const Camera pick_cam = game_pixels_active(s_) ? game_pixels_camera(s_, width_, height_).view_camera : s_.camera;
    pass_through(pick_cam, width_, height_, x, y, front, document, out, opening);
    return true;
}

void SceneView::pass_through(const Camera& camera, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y, std::span<const scene::LocalId> front, const std::string& document,
                             std::vector<Under>& out, std::string* opening) {
    constexpr int kRays = 32;
    constexpr std::size_t kMost = 16;
    out.clear();
    const auto add = [&](const std::string& in, scene::LocalId id) {
        const OpenDocument* d = s_.document(in);
        if (d == nullptr || !id.valid() || mark_of(s_.edit_marks.locked, *d->doc, id) != Mark::None) return;
        if (std::none_of(out.begin(), out.end(), [&](const Under& u) { return u.id == id && u.document == in; })) out.push_back({in, id});
    };
    for (const scene::LocalId id : front) add(document, id);
    const bool use_stream = showing_stream();
    float eye[3], dir[3];
    view_ray(camera, static_cast<float>(width), static_cast<float>(height), static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, eye, dir);
    std::vector<std::uint64_t> passed;
    SurfaceHit hit;
    for (int i = 0; i < kRays && out.size() < kMost && surface_ray(s_, {eye[0], eye[1], eye[2]}, {dir[0], dir[1], dir[2]}, 100000, passed, hit, false, true) && hit.entity != 0; ++i) {
        std::vector<std::uint64_t> own{hit.entity};
        std::string in = s_.active() != nullptr ? s_.active()->name : std::string();
        scene::LocalId id;
        if (!use_stream) id = owner_of(hit.entity);
        else if (std::string waits; !stream_->resolve(*stream_world_, hit.entity, in, id, {}, opening != nullptr ? &waits : nullptr)) {
            id = {};
            if (!waits.empty()) *opening = waits;
        }
        add(in, id);
        if (id.valid() && s_.active() != nullptr && in == s_.active()->name) { const std::vector<std::uint64_t> parts = world_entities(std::span<const scene::LocalId>(&id, 1)); own.insert(own.end(), parts.begin(), parts.end()); }
        passed.insert(passed.end(), own.begin(), own.end());
        std::sort(passed.begin(), passed.end());
        passed.erase(std::unique(passed.begin(), passed.end()), passed.end());
    }
}

bool SceneView::pick_part(float u, float v, float aspect, player::annotate::Pick3D& out, std::string& error) {
    out = {};
    if (!render_with_ids(error) || width_ == 0 || height_ == 0 || aspect <= 0) return false;
    // the vertical field of view stays, so only the width's share changes with the shape
    const float w = static_cast<float>(width_), h = static_cast<float>(height_);
    const float x = (0.5f + (u - 0.5f) * aspect * h / w) * w, y = v * h;
    if (x < 0 || y < 0 || x > w || y > h) return false;
    return pick_detail(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), out, error);
}

bool SceneView::pick_detail(std::uint32_t x, std::uint32_t y, player::annotate::Pick3D& out, std::string& error) {
    out = {};
    if (!render_with_ids(error)) return false;
    if (width_ == 0 || height_ == 0 || !view_camera_) return false;
    x = std::min(x, width_ - 1);
    y = std::min(y, height_ - 1);

    ecs::World* world = shown_world();
    if (world != nullptr) {
        player::annotate::Pick3DContext pctx;
        pctx.world = world;
        pctx.renderer = renderer_.get();
        pctx.stream_index = showing_stream() ? &stream_->index : nullptr;
        pctx.stream_residency = showing_stream() ? &stream_->residency : nullptr;
        pctx.manifest = s_.assets() != nullptr ? &s_.assets()->manifest() : nullptr;
        pctx.assets_db = s_.assets();
        pctx.project_folder = s_.project_folder();
        pctx.active_scene_name = s_.active() != nullptr ? s_.active()->name : std::string{};
        pctx.ray = renderer::screen_point_to_ray(view_camera_->camera, view_camera_->world, width_, height_,
                                                 {static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f});
        pctx.far_plane = view_camera_->camera.far_plane;
        if (player::annotate::pick_3d(pctx, out) && out.hit) return true;
    }

    if (!id_pass_ || !id_pass_->ids_.valid() || !id_pass_->depth_tex_.valid() || device_ == nullptr) return false;
    const std::uint32_t pitch = r::texture_copy_pitch(4);
    r::BufferDesc bd;
    bd.size = pitch;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    bd.name = "editor-viewport-pick-detail";
    const r::BufferHandle rb_id = device_->create_buffer(bd);
    const r::BufferHandle rb_depth = device_->create_buffer(bd);
    r::CommandList* cl = device_->create_command_list(r::QueueType::Graphics, "editor-viewport-pick-detail");
    cl->begin();
    r::TextureRegion reg;
    reg.x = x; reg.y = y; reg.width = 1; reg.height = 1;
    cl->copy_texture_to_buffer(id_pass_->ids_, reg, rb_id, 0, pitch);
    cl->copy_texture_to_buffer(id_pass_->depth_tex_, reg, rb_depth, 0, pitch);
    cl->end();
    r::CommandList* lists[] = {cl};
    device_->wait(r::QueueType::Graphics, device_->submit(r::QueueType::Graphics, lists));
    std::uint32_t id = 0;
    float depth_val = 0.0f;
    if (const auto* b = static_cast<const std::uint8_t*>(device_->map(rb_id))) std::memcpy(&id, b, 4);
    device_->unmap(rb_id);
    if (const auto* b = static_cast<const std::uint8_t*>(device_->map(rb_depth))) std::memcpy(&depth_val, b, 4);
    device_->unmap(rb_depth);
    device_->destroy_command_list(cl);
    device_->destroy(rb_id);
    device_->destroy(rb_depth);
    if (id & 0x80000000u) {
        // Only a covered annotation fallback needs a second id pass without gizmos.
        std::uint32_t w = 1, h = 1;
        std::vector<std::uint32_t> surface;
        surface_ids_ = true;
        redraw();
        const bool ok = read_ids(x, y, w, h, surface, error);
        surface_ids_ = false;
        redraw();
        if (!ok || surface.empty()) return false;
        id = surface.front();
    }
    if (id == 0 || (id & 0x80000000u) != 0 || renderer_ == nullptr) return false;
    const std::uint64_t entity_id = renderer_->store_entity(id - 1);
    if (entity_id == 0) return false;
    out.hit = true;
    out.source = "editor_id";
    out.scene = s_.active() != nullptr ? s_.active()->name : std::string{};
    if (const scene::LocalId owner = owner_of(entity_id); owner.valid() && s_.active() != nullptr) {
        if (const scene::Entity* e = s_.active()->doc->find(owner)) {
            char hex[17];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(e->stable));
            out.entity_stable_id = hex;
            out.entity_name = e->name;
        }
    }
    const renderer::Ray ray = renderer::screen_point_to_ray(view_camera_->camera, view_camera_->world, width_, height_,
                                                             {static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f});
    const float dist = depth_val > 0.0f ? depth_val : 6.0f;
    out.distance = dist;
    out.world_pos = {ray.origin.x + ray.direction.x * dist, ray.origin.y + ray.direction.y * dist, ray.origin.z + ray.direction.z * dist};
    out.world_normal = {-ray.direction.x, -ray.direction.y, -ray.direction.z};
    return true;
}

bool SceneView::overlays_shown() const noexcept { return s_.overlays && !clean_; }

bool SceneView::picture(std::vector<std::uint8_t>* rgba, bool aids, bool settle, std::string& error) {
    struct Picture { bool &on, &clean; ~Picture() { on = clean = false; } } picture{picture_, clean_};
    picture_ = true;
    clean_ = !aids;
    if (!render_whole(error, settle)) return false;
    const std::uint32_t frames = renderer_ != nullptr ? renderer_->still_frames() : 1;
    for (std::uint32_t i = 1; i < frames && converging_ > 0; ++i) if (!render_whole(error, settle)) return false;
    if (!s_.in_window() && !end_fade(error)) return false;
    return rgba == nullptr || read_display(*rgba, error, false);
}

// Without a window no later frame takes a picture out of a fade: it ends here, and the histories converge on its end.
bool SceneView::end_fade(std::string& error) {
    std::uint32_t left = 0;
    for (std::uint32_t fading = 0; renderer_ != nullptr;) {
        left = renderer_->sky_light_fades() && fading++ < 4 * renderer::kClipmapFadeFrames ? renderer_->still_frames() : left > 0 ? left - 1 : 0;
        if (left == 0) break;
        if (!render_now(error)) return false;
    }
    return true;
}

bool SceneView::wait_for_sky_light(std::string& error) {
    if (s_.in_window()) return true;
    if (!render_now(error)) return false;
    const auto comes = [&] { return renderer_ != nullptr && renderer_->sky_light_comes(); };
    if (!comes()) return true;
    const core::LoadWait held("the scene clipmap's first level, for a report a command writes");
    for (const std::int64_t until = platform::monotonic_ns() + ShaderWait::kPictureNs; comes() && platform::monotonic_ns() < until;) if (!render_now(error)) return false;
    if (comes()) s_.log(core::Severity::Warning, "viewport", "the scene clipmap is still being built: the report may lack the indirect light");
    return true;
}

bool SceneView::read_whole(std::vector<std::uint8_t>& rgba, std::string& error) {
    struct Reading { bool& on; ~Reading() { on = false; } } reading{reads_back_};
    reads_back_ = true;
    if (!render_now(error)) return false;
    if (!s_.in_window() && shader_wait_.waiting()) {
        const core::LoadWait held("the Scene view's shaders, for a picture a command writes");
        const std::int64_t until = platform::monotonic_ns() + ShaderWait::kPictureNs;
        while (shader_wait_.waiting() && platform::monotonic_ns() < until) {
            platform::sleep_ns(1'000'000);
            if (!render_now(error)) return false;
        }
        if (shader_wait_.waiting()) s_.log(core::Severity::Warning, "viewport", "shaders are still being made: the picture may lack objects");
        for (std::uint32_t i = renderer_->still_frames(); i > 1 && converging_ > 0; --i) if (!render_now(error)) return false;
    }
    if (!s_.in_window() && !end_fade(error)) return false;
    return read_display(rgba, error, false);
}

bool SceneView::read_camera_preview(std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height, std::string& error) {
    width = height = 0;
    rgba.clear();
    if (!camera_preview_active(s_)) { error = "camera preview is not active"; return false; }
    if (!render_now(error)) return false;
    if (!cam_preview_ready_ || !cam_preview_.valid()) { error = "camera preview target was not rendered"; return false; }
    width = kCameraPreviewWidth; height = kCameraPreviewHeight;
    const std::uint32_t row = width * 4, pitch = r::texture_copy_pitch(row);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(pitch) * height;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    bd.name = "editor-camera-preview-readback";
    const r::BufferHandle readback = device_->create_buffer(bd);
    r::CommandList* cl = device_->create_command_list(r::QueueType::Graphics, "editor-camera-preview-readback");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{cam_preview_, cam_preview_state_, r::ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    r::TextureRegion all;
    cl->copy_texture_to_buffer(cam_preview_, all, readback, 0, pitch);
    const r::TextureBarrier back[] = {{cam_preview_, r::ResourceState::CopySource, cam_preview_state_}};
    cl->barrier(back, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    device_->wait(r::QueueType::Graphics, device_->submit(r::QueueType::Graphics, lists));
    const auto* bytes = static_cast<const std::uint8_t*>(device_->map(readback));
    rgba.assign(static_cast<std::size_t>(row) * height, 0);
    if (bytes != nullptr) for (std::uint32_t y = 0; y < height; ++y) std::memcpy(rgba.data() + static_cast<std::size_t>(y) * row, bytes + static_cast<std::size_t>(y) * pitch, row);
    device_->unmap(readback);
    device_->destroy(readback);
    return true;
}

bool SceneView::read_display(std::vector<std::uint8_t>& rgba, std::string& error, bool render) {
    if (render && !render_whole(error)) return false;
    if (!display_.valid() || display_state_ != r::ResourceState::ShaderRead) { error = "the scene view has drawn no frame"; return false; }
    if (const std::size_t left = impostors_left(); left > 0) s_.log(core::Severity::Warning, "viewport", impostors_left_text(left));
    const std::uint32_t row = width_ * 4, pitch = r::texture_copy_pitch(row);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(pitch) * height_;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    bd.name = "editor-viewport-readback";
    const r::BufferHandle readback = device_->create_buffer(bd);
    r::CommandList* cl = device_->create_command_list(r::QueueType::Graphics, "editor-viewport-readback");
    cl->begin();
    const r::TextureBarrier to_copy[] = {{display_, display_state_, r::ResourceState::CopySource}};
    cl->barrier(to_copy, {});
    r::TextureRegion all;
    cl->copy_texture_to_buffer(display_, all, readback, 0, pitch);
    const r::TextureBarrier back[] = {{display_, r::ResourceState::CopySource, display_state_}};
    cl->barrier(back, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    device_->wait(r::QueueType::Graphics, device_->submit(r::QueueType::Graphics, lists));
    const auto* bytes = static_cast<const std::uint8_t*>(device_->map(readback));
    rgba.assign(static_cast<std::size_t>(row) * height_, 0);
    if (bytes != nullptr) for (std::uint32_t y = 0; y < height_; ++y) std::memcpy(rgba.data() + static_cast<std::size_t>(y) * row, bytes + static_cast<std::size_t>(y) * pitch, row);
    device_->unmap(readback);
    device_->destroy_command_list(cl);
    device_->destroy(readback);
    if (bytes == nullptr) error = "the scene view's frame could not be read";
    return bytes != nullptr;
}

std::vector<std::uint64_t> SceneView::world_entities(std::span<const scene::LocalId> ids, const std::string* document) {
    std::vector<std::uint64_t> out;
    ecs::World* world = shown_world();
    const OpenDocument* d = document != nullptr ? s_.document(*document) : s_.active();
    if (world == nullptr || d == nullptr) return out;
    std::vector<ecs::Entity> walk;
    std::vector<std::uint64_t> stables, streamed;
    const bool from_stream = !s_.playing() && stream_ != nullptr;
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = d->doc->find(id);
        if (e == nullptr) continue;
        if (from_stream) stables.push_back(e->stable);
        else walk.push_back(s_.playing() ? s_.play_entity(id) : edit_mirror(s_).entity(id));
    }
    if (from_stream) stream_->drawn(*world, stables, streamed);
    for (const std::uint64_t id : streamed) walk.push_back(ecs::Entity::from_id(id));
    while (!walk.empty()) {
        const ecs::Entity e = walk.back();
        walk.pop_back();
        if (!e.valid() || !world->alive(e)) continue;
        out.push_back(e.id());
        for (const schema::EntityRef c : ecs::children_of(*world, e)) walk.push_back(ecs::Entity::from_id(c.id));
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool SceneView::selection_bounds(float lo[3], float hi[3], bool as_drawn) {
    mark_selected();
    return drawn_bounds(outlined(), lo, hi, as_drawn);
}

void SceneView::measure() {
    ecs::World* world = shown_world();
    if (std::exchange(measured_made_, true) || world == nullptr) return;
    JAGE_PROFILE_ZONE("editor.measure", "editor");
    const auto take = [&] { renderer_->measure_instances(*world, measured_); };
    if (systems_ != nullptr) systems_->while_edited(*world, take);
    else take();
    shifted_.clear();
    const auto& drawn = renderer_->instances();
    std::vector<std::pair<std::uint64_t, std::uint32_t>> slots;
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(drawn.size()); ++i) if (renderer_->store_entity(i) != 0) slots.emplace_back(renderer_->store_entity(i), i);
    std::sort(slots.begin(), slots.end());
    const auto same = [](const float* a, const float* b) {
        for (int k = 0; k < 16; ++k) if (std::fabs(a[k] - b[k]) > 1e-4f + std::fabs(a[k]) * 1e-6f) return false;
        return true;
    };
    for (const renderer::MeasuredInstance& m : measured_) {
        bool there = false;
        for (auto it = std::lower_bound(slots.begin(), slots.end(), std::pair{m.entity, 0u}); !there && it != slots.end() && it->first == m.entity; ++it)
            there = drawn[it->second].layers == m.layers && same(drawn[it->second].world, m.world);
        if (!there) shifted_.push_back(m.entity);
    }
    std::sort(shifted_.begin(), shifted_.end());
}

PlacedInstances SceneView::placed(bool as_drawn) {
    if (as_drawn || !systems_drawn_ || s_.playing()) return {*renderer_, nullptr};
    measure();
    return {*renderer_, &measured_};
}

bool SceneView::drawn_elsewhere(std::uint64_t entity) {
    if (renderer_ == nullptr || !systems_drawn_ || s_.playing()) return false;
    measure();
    return std::binary_search(shifted_.begin(), shifted_.end(), entity);
}

bool SceneView::drawn_bounds(std::span<const std::uint64_t> entities, float lo[3], float hi[3], bool as_drawn) {
    bool any = false;
    for (int c = 0; c < 3; ++c) { lo[c] = 1e30f; hi[c] = -1e30f; }
    if (renderer_ == nullptr) return false;
    for (const auto& sign : scripting::bindings::ui_scene_signs(*renderer_)) {
        if (!std::binary_search(entities.begin(), entities.end(), sign.entity)) continue;
        for (const auto& corner : sign.corners) {
            const float p[] = {corner.x, corner.y, corner.z};
            for (int i = 0; i < 3; ++i) { lo[i] = std::min(lo[i], p[i]); hi[i] = std::max(hi[i], p[i]); }
        }
        any = true;
    }
    if (auto* world = shown_world(); world && view_camera_) for (auto id : entities) {
        const auto entity = ecs::Entity::from_id(id);
        const auto* panel = world->get_read<ui::WorldPanel>(entity);
        if (!panel) continue;
        ui::PanelSurface surface{entity, *panel, scene::world_of(*world, entity)};
        if (!ui::place_panel(surface, *view_camera_)) continue;
        for (float x : {0.0f, 1.0f}) for (float y : {0.0f, 1.0f}) {
            const auto point = surface.pose.transform_point({(x - panel->pivot.x)*panel->size.x, (panel->pivot.y - y)*panel->size.y, 0});
            const float p[] = {point.x, point.y, point.z};
            for (int i = 0; i < 3; ++i) { lo[i] = std::min(lo[i], p[i]); hi[i] = std::max(hi[i], p[i]); }
        }
        any = true;
    }
    if (!as_drawn && systems_drawn_ && !s_.playing()) {
        measure();
        const schema::Vec3 at = renderer_->render_origin();
        const float from[3] = {at.x, at.y, at.z};
        for (const renderer::MeasuredInstance& m : measured_) {
            if (!m.camera || !(m.bounds_min[0] <= m.bounds_max[0]) || !std::binary_search(entities.begin(), entities.end(), m.entity)) continue;
            any = true;
            for (int c = 0; c < 3; ++c) { lo[c] = std::min(lo[c], m.bounds_min[c] + from[c]); hi[c] = std::max(hi[c], m.bounds_max[c] + from[c]); }
        }
        return any;
    }
    // the store's records: world bounds relative to the render origin
    std::vector<std::uint32_t> slots;
    renderer_->store_slots_of(entities, slots);
    const schema::Vec3 origin = renderer_->render_origin();
    const float o[3] = {origin.x, origin.y, origin.z};
    for (const std::uint32_t slot : slots) {
        const renderer::GpuInstance& gi = renderer_->instances()[slot];
        if (!(gi.bounds_min[0] <= gi.bounds_max[0])) continue;
        any = true;
        for (int c = 0; c < 3; ++c) { lo[c] = std::min(lo[c], gi.bounds_min[c] + o[c]); hi[c] = std::max(hi[c], gi.bounds_max[c] + o[c]); }
    }
    return any;
}

// ---- clip preview --------------------------------------------------------------------------

namespace {
std::vector<ShapePreview> shape_previews(std::span<const assets::MeshPrimitive> parts) {
    std::vector<ShapePreview> out;
    for (const auto& part : parts) for (const auto& frame : part.shapes) {
        if (out.empty() || out.back().name != frame.name) out.push_back({frame.name, frame.initial, {}});
        out.back().thresholds.push_back(frame.threshold);
    }
    return out;
}

// The model file below assets/ an asset id names (the model itself or one of its sub-assets), empty when none.
std::string model_path_of(Session& s, std::string_view id) {
    const assets::AssetId wanted = assets::AssetId::parse(id);
    if (s.assets() == nullptr || !wanted.valid()) return {};
    const auto lock = s.asset_lock();
    auto record = s.assets()->find(wanted);
    if (!record) record = s.assets()->find_subasset_owner(wanted);
    if (record) for (const char* ext : {".glb", ".gltf", ".fbx", ".FBX"}) if (record->path.ends_with(ext)) return record->path;
    return {};
}
}  // namespace

namespace {
// What the index says of a mesh: the record its files are read by, and its name in the model. False with the reason.
template <class T> bool mesh_record(Session& s, ModelReads<T>& reads, assets::AssetId mesh, assets::AssetRecord& record, std::string& sub_asset, std::string& error) {
    const auto lock = s.asset_lock();
    mesh = s.assets()->resolve_id(mesh);
    if (core::on_frame_thread() && reads.pending_or_failed(mesh, error)) return false;
    assets::detail::ImportWait imports;
    const assets::detail::ImportWait::Watch watch(imports);
    if (s.assets()->ensure_imported(mesh, record, &sub_asset, assets::AssetRequester::engine("editor", "clip preview")) && !record.intermediate_files.empty()) return true;
    if (imports.requested()) {
        reads.wait_for(s, mesh, std::move(imports));
        return false;
    }
    error = record.error.empty() ? "mesh asset missing: " + mesh.str() + " (expected " + s.assets()->expected_path(mesh) + ")" : record.error;
    return false;
}
// The blend shapes of a mesh; null with the reason, or without one while a window reads its model.
const ModelShapes* shapes_of(Session& s, ModelReads<ModelShapes>& held, assets::AssetId mesh, std::string& error) {
    assets::AssetRecord record;
    std::string sub_asset;
    error.clear();
    if (!mesh_record(s, held, mesh, record, sub_asset, error)) return nullptr;
    const std::string prefix = mesh.str() + "|", key = prefix + clips_key(record.path, &record);
    const ModelShapes* const read = held.now(s, key, [&] {
        return [record, sub_asset] {
            ModelShapes out;
            std::vector<assets::MeshPrimitive> parts;
            core::Sha256 hash{};
            if (assets::load_model_primitives(record, sub_asset, parts, hash, out.error)) out.all = shape_previews(parts);
            return out;
        };
    });
    if (read != nullptr) held.only(prefix, key);
    return read;
}
const ModelSkins* skins_of(Session& s, ModelReads<ModelSkins>& held, const assets::AssetRecord& record) {
    const std::string prefix = record.path + "|", key = prefix + record.intermediate_dir;
    const ModelSkins* const read = held.now(s, key, [&] {
        return [record] { ModelSkins out; std::string error; (void)assets::load_model_skins(record, out, error); return out; };
    });
    if (read != nullptr) held.only(prefix, key);
    return read;
}
}  // namespace

bool SceneView::reads_models() const { return preview_data_->motions.reading() || preview_data_->skins.reading() || preview_data_->targets.reading() || preview_data_->listed.reading(); }

void SceneView::models_read() {
    s_.touch("preview");
    redraw();
    if (!preview_data_->waits || reads_models()) return;
    const auto [clip, time] = *preview_data_->waits;
    const StateMarksScope as_caller(preview_data_->caller);
    std::string error;
    if (start_preview(preview_.entity, clip, error)) set_preview_time(time);
    else if (!reads_models()) stop_preview();
}

bool SceneView::model_clips(scene::LocalId entity, std::string& model, std::vector<std::pair<std::string, float>>& clips, std::string& error, std::vector<ShapePreview>* shapes, bool earlier) {
    model.clear();
    clips.clear();
    const bool models_change = earlier && renderer_ != nullptr && (s_.writing_assets() || assets_seen_ != s_.assets_written() || index_due() || (awaits_ != nullptr && awaits_->counters().replacing != 0) ||
                                                                   (showing_stream() && (stream_->assets_seen != s_.assets_written() || stream_->replacing != 0)));
    const auto key_of = [&](const std::string& path, bool* has_clips = nullptr) {
        if (s_.assets() == nullptr) return clips_key(path, nullptr);
        const auto lock = s_.asset_lock();
        const auto record = s_.assets()->find_path(path);
        if (record != nullptr && has_clips != nullptr) *has_clips = std::ranges::any_of(record->subassets, [](const assets::SubAsset& sub) { return sub.name.starts_with("clip:"); });
        return clips_key(path, record.get());
    };
    const auto watch = [&](const std::string& path) {
        const std::lock_guard lock(preview_data_->watch->mutex);
        preview_data_->watch->models.insert(path);
    };
    if (shapes) shapes->clear();
    const OpenDocument* d = s_.active();
    if (d == nullptr || d->doc->find(entity) == nullptr) { error = "no such entity"; return false; }
    // the entity or the first one below it whose MeshRenderer draws a model with clips; a prefab's parts in the expanded mirror
    std::vector<const scene::Document*> docs{d->doc.get()};
    std::string synced;
    EditMirror& mirror = edit_mirror(s_);
    if (!showing_stream() && mirror.sync(synced) && mirror.expanded() != nullptr) {
        const auto actor = mirror.entity(entity);
        const auto* world = mirror.world();
        if (world && actor.valid() && world->has<renderer::SpriteAnimator>(actor)) {
            renderer::Flipbook book;
            if (!actor_book(*world, actor, book, error)) {
                if (error.empty()) error = "the sprite animator needs a SpriteRenderer";
                return false;
            }
            model = "sprite-sheet";
            for (const auto& clip : book.clips)
                clips.emplace_back(schema::intern_text(clip.name), static_cast<float>(clip.duration) / static_cast<float>(std::max(1u, s_.sim_base_hz)));
            return true;
        }
        docs.push_back(mirror.expanded());
    }
    for (const scene::Document* doc : docs) {
        std::vector<scene::LocalId> pending{entity};
        while (!pending.empty()) {
            const scene::Entity* e = doc->find(pending.front());
            pending.erase(pending.begin());
            if (e == nullptr) continue;
            if (const auto mr = e->components.find("MeshRenderer"); mr != e->components.end()) {
                const Value* mesh = mr->second.find("mesh");
                const std::string path = mesh != nullptr && mesh->type() == core::json::Type::String ? model_path_of(s_, mesh->as_string()) : std::string();
                if (shapes && !path.empty() && mesh && s_.assets()) {
                    const auto id = assets::AssetId::parse(mesh->as_string());
                    const ModelShapes* targets = models_change ? preview_data_->targets.held(id.str() + "|" + key_of(path), id.str() + "|") : nullptr;
                    if (targets == nullptr) {
                        watch(path);
                        targets = shapes_of(s_, preview_data_->targets, id, error);
                    }
                    if (targets == nullptr) { if (error.empty()) continue; return false; }
                    if (!targets->error.empty()) { error = targets->error; return false; }
                    for (const auto& target : targets->all) {
                        if (model.empty()) model = path;
                        auto found = std::ranges::find(*shapes, target.name, &ShapePreview::name);
                        if (found == shapes->end()) shapes->push_back(target);
                        else found->thresholds.insert(found->thresholds.end(), target.thresholds.begin(), target.thresholds.end());
                    }
                } else if (!shapes && !path.empty()) {
                    if (!models_change && mesh && s_.assets()) {
                        assets::AssetRecord record;
                        std::string part;
                        if (!mesh_record(s_, preview_data_->listed, assets::AssetId::parse(mesh->as_string()), record, part, error)) return false;
                    }
                    // a model whose import lists no clip has none: its file is not read to find that out
                    bool has_clips = true;
                    const std::string key = key_of(path, &has_clips);
                    const auto* list = models_change ? preview_data_->listed.held(key, path + "|") : nullptr;
                    if (list == nullptr && has_clips) {
                        watch(path);
                        list = preview_data_->listed.now(s_, key, [&] {
                            return [project = s_.project_folder(), path] {
                                std::vector<animation::Clip> found;
                                std::string err;
                                std::vector<std::pair<std::string, float>> out;
                                if (animation::project_clips_of(project, path, found, nullptr, err)) for (const animation::Clip& c : found) out.emplace_back(c.name, c.duration);
                                return out;
                            };
                        });
                        if (list == nullptr) { error = path + " is still being read"; return false; }
                        preview_data_->listed.only(path + "|", key);
                    }
                    if (list != nullptr && !list->empty()) { model = path; clips = *list; return true; }
                }
            }
            pending.insert(pending.end(), e->children.begin(), e->children.end());
        }
    }
    if (shapes && preview_data_->targets.reading()) { error = "the models are still being read"; return false; }
    if (shapes && !shapes->empty()) {
        for (auto& target : *shapes) {
            auto& t = target.thresholds;
            std::ranges::sort(t);
            t.erase(std::unique(t.begin(), t.end()), t.end());
        }
        return true;
    }
    error = shapes ? "the entity draws no model with shapes" : "the entity draws no model with animation clips";
    return false;
}

bool SceneView::start_preview(scene::LocalId entity, std::string_view clip, std::string& error) {
    std::string model;
    std::vector<std::pair<std::string, float>> list;
    if (!model_clips(entity, model, list, error)) return false;
    PreviewData& p = *preview_data_;
    if (model == "sprite-sheet") {
        const auto it = std::find_if(list.begin(), list.end(), [clip](const auto& entry) { return clip.empty() || entry.first == clip; });
        if (it == list.end()) { error = "no sprite clip " + std::string(clip); return false; }
        p.clip = -1;
        if (preview_.entity != entity || preview_.clip != it->first || preview_.model != model) stop_preview();
        preview_.entity = entity;
        preview_.model = model;
        preview_.clips = list;
        preview_.clip = it->first;
        preview_.duration = it->second;
        ++preview_.revision;
        return true;
    }
    // keyed by the import too: a changed import setting re-reads the clips
    std::shared_ptr<const assets::AssetRecord> record;
    if (s_.assets() != nullptr) {
        const auto lock = s_.asset_lock();
        record = s_.assets()->find_path(model);
    }
    const std::string file = s_.project_folder() + "|" + clips_key(model, record.get());
    if (p.file != file) {
        const ModelMotion* const read = p.motions.now(s_, file, [&] {
            return [project = s_.project_folder(), model] {
                ModelMotion m;
                if (!animation::project_clips_of(project, model, m.clips, &m.rig, m.error) && m.error.empty()) m.error = "cannot read " + model;
                return m;
            };
        });
        // the meshes of the same model take the pose with the first frame
        const bool skinned = record == nullptr || !record->imported || record->intermediate_files.empty() || skins_of(s_, p.skins, *record) != nullptr;
        if (read == nullptr || !skinned) { error = model + " is still being read"; return false; }
        ModelMotion taken = *read;
        p.motions.clear();
        p.clips.clear();
        p.rig = animation::Skeleton{};
        p.joints.clear();
        p.clip = -1;
        p.posed = ~std::uint64_t{0};
        p.file.clear();
        if (!taken.error.empty()) { error = std::move(taken.error); return false; }
        if (!plays(taken.clips, taken.rig)) { error = model + " has no skeleton to pose"; return false; }
        p.clips = std::move(taken.clips);
        p.rig = std::move(taken.rig);
        p.file = file;
    }
    int index = clip.empty() ? 0 : -1;
    for (std::size_t i = 0; i < p.clips.size() && index < 0; ++i) if (p.clips[i].name == clip) index = static_cast<int>(i);
    if (index < 0 || static_cast<std::size_t>(index) >= p.clips.size()) { error = "no clip " + std::string(clip) + " in " + model; return false; }
    if (p.clip != index) { p.clip = index; p.binding = animation::bind_clip(p.clips[static_cast<std::size_t>(index)], p.rig); }
    const bool same = preview_.entity == entity && preview_.clip == p.clips[static_cast<std::size_t>(index)].name;
    p.caller = CallerMarks::current();
    p.waits.reset();
    preview_.entity = entity;
    preview_.model = model;
    preview_.clips = list;
    preview_.clip = p.clips[static_cast<std::size_t>(index)].name;
    preview_.duration = p.clips[static_cast<std::size_t>(index)].duration;
    if (!same) {
        // the take plays as play mode plays it: its loop and its speed
        preview_.time = 0;
        preview_.playing = false;
        preview_.loop = p.clips[static_cast<std::size_t>(index)].settings.loop;
        preview_.speed = p.clips[static_cast<std::size_t>(index)].settings.speed;
    }
    ++preview_.revision;
    return true;
}

void SceneView::watch_models(renderer::StreamedAssets& assets) {
    assets.set_model_reader([this, watch = preview_data_->watch](const renderer::StreamedAssets::ReloadedMesh& changed) -> std::function<void()> {
        const assets::AssetRecord& model = changed.model;
        const std::function<void()> animators = animation::read_model_reload(changed.folder, model, changed.mesh, changed.joints);
        const std::string key = clips_key(model.path, &model);
        std::shared_ptr<const PreviewData::Takes> takes;
        {
            const std::lock_guard lock(watch->mutex);
            if (!watch->models.contains(model.path)) return animators;
            takes = watch->next.lock();
        }
        if (takes == nullptr || takes->file != std::string(changed.folder) + "|" + key) {
            auto read = std::make_shared<PreviewData::Takes>();
            read->file = std::string(changed.folder) + "|" + key;
            if (std::string error; !animation::project_clips_of(changed.folder, model.path, read->clips, &read->rig, error)) read->clips.clear();
            takes = std::move(read);
            const std::lock_guard lock(watch->mutex);
            watch->next = takes;
        }
        return [this, takes, key, path = model.path, mesh = changed.mesh, joints = changed.joints, shapes = shape_previews(changed.parts), animators] {
            if (animators) animators();
            PreviewData& p = *preview_data_;
            std::vector<std::pair<std::string, float>> list;
            for (const animation::Clip& c : takes->clips) list.emplace_back(c.name, c.duration);
            p.listed.put(path + "|", key, list);
            const std::string id = assets::AssetId{mesh}.str() + "|";
            p.targets.put(id, id + key, ModelShapes{shapes, {}});
            s_.touch("preview");
            if (!preview_.entity.valid() || preview_.model != path) return;
            if (p.file != takes->file) {
                const auto clip = std::ranges::find(takes->clips, preview_.clip, &animation::Clip::name);
                if (clip == takes->clips.end() || !plays(takes->clips, takes->rig)) { stop_preview(); return; }
                p.waits.reset();
                p.file = takes->file;
                p.clip = static_cast<int>(clip - takes->clips.begin());
                p.clips = takes->clips;
                p.rig = takes->rig;
                p.binding = animation::bind_clip(*clip, p.rig);
                // a mesh whose new import has not come yet keeps its joints on the new rig
                for (auto& [other, held] : p.joints) held.bones = animation::bind_names(p.rig, held.names);
                preview_.clips = list;
                preview_.duration = clip->duration;
            }
            p.joints[mesh] = {joints, animation::bind_names(p.rig, joints)};
            set_preview_time(preview_.time);
        };
    });
}

void SceneView::stop_preview() {
    const std::uint64_t revision = preview_.revision + 1;
    preview_ = ClipPreview{};
    preview_.revision = revision;
    preview_data_->waits.reset();
}

void SceneView::set_preview_time(float seconds) {
    if (!preview_.entity.valid()) return;
    preview_.time = std::clamp(std::isfinite(seconds) ? seconds : 0.0f, 0.0f, preview_.duration);
    ++preview_.revision;
}
void SceneView::set_preview_playing(bool playing) { if (preview_.entity.valid() && preview_.playing != playing) { preview_.playing = playing; ++preview_.revision; } }
void SceneView::set_preview_loop(bool loop) { if (preview_.entity.valid() && preview_.loop != loop) { preview_.loop = loop; ++preview_.revision; } }
void SceneView::set_preview_speed(float speed) { if (preview_.entity.valid() && std::isfinite(speed)) { preview_.speed = speed; ++preview_.revision; } }

// The renderer's listed features follow the project's list: a removed or changed entry leaves, a new or changed one is added.
void SceneView::follow_features(bool made_with_them) {
    features_applied_ = s_.renderer_features_revision();
    std::vector<std::pair<std::string, std::string>> next;
    std::vector<std::unique_ptr<renderer::RendererFeature>> made;
    const Value project = renderer::project_renderer_json(s_.project()->settings(), nullptr);
    if (!made_with_them) {
        std::vector<std::string> issues;
        *settings_ = renderer::RenderSettings{};
        renderer::apply_renderer_settings(*renderer_, project, *settings_, issues);
        settings_->environment_amortised = false;
        if (awaits_ != nullptr) awaits_->set_impostor_grid(*settings_);
        for (const std::string& issue : issues) s_.log(core::Severity::Warning, "viewport", issue);
    }
    if (const Value* list = project.find("features"); list != nullptr && list->type() == core::json::Type::Array)
        for (const Value& d : list->as_array()) {
            std::string error;
            std::unique_ptr<renderer::RendererFeature> f = renderer::make_feature(d, project_, error);
            if (f == nullptr) continue;
            next.emplace_back(std::string(f->name()), core::json::write(d));
            made.push_back(std::move(f));
        }
    if (!made_with_them) {
        const auto entries = [](const std::vector<std::pair<std::string, std::string>>& of, std::string_view name) { std::string out; for (const auto& [n, d] : of) if (n == name) out += d; return out; };
        const auto differs = [&](std::string_view name) { return entries(listed_features_, name) != entries(next, name); };
        for (const auto& held : listed_features_) if (differs(held.first)) (void)renderer_->remove_feature(held.first);
        for (std::size_t i = 0; i < next.size(); ++i) if (differs(next[i].first)) renderer_->add_feature(std::move(made[i]));
    }
    listed_features_ = std::move(next);
}

// The shader globals of this view's own renderer: the project's file while editing, what the running game holds while it plays.
void SceneView::apply_shader_globals() {
    const bool playing = s_.playing();
    const std::uint64_t revision = playing ? scripting::bindings::globals_revision() : s_.shader_globals_revision() + 1;
    const std::uint64_t assets = s_.assets_revision() * 1099511628211ull ^ s_.asset_change_serial();
    const bool look_again = !globals_open_.empty() && globals_assets_ != assets;
    // Edit Mode systems that ended took their values with them, the project's of the same name too
    const std::uint64_t systems_seen = std::exchange(globals_systems_, systems().revision());
    const bool other_run = globals_of_play_ != playing || systems_seen != globals_systems_;
    if (globals_seen_ == revision && !other_run && !look_again) return;
    globals_assets_ = assets;
    globals_seen_ = revision;
    globals_of_play_ = playing;
    renderer::ShaderGlobals next = playing ? scripting::bindings::shader_globals() : s_.shader_globals();
    for (const auto& [name, value] : globals_applied_) if (!next.contains(name)) renderer_->clear_global(name);
    const auto lock = s_.asset_lock();
    const auto bind = [&](renderer::Renderer& r, std::string_view name, std::uint64_t id) {
        if (id == 0) { r.set_global_texture(name, 0, 1, 1); return true; }
        if (playing) if (const auto t = scripting::bindings::global_texture(id, r.device()); t[0] != 0) { r.set_global_texture(name, t[0], t[1], t[2]); return true; }
        const auto open = globals_open_.find(name);
        const bool told = open != globals_open_.end() && open->second == id;
        if (told && !look_again) return false;
        std::string error;
        const std::string key = s_.assets() != nullptr ? renderer::bind_texture_asset(r, *s_.assets(), id, error) : std::string();
        const std::uint32_t index = key.empty() ? 0 : r.textures().find(key);
        if (index == 0) {
            if (!told) s_.log(core::Severity::Warning, "viewport", "shader global " + std::string(name) + ": " + (error.empty() ? "its texture is not there" : error));
            globals_open_.insert_or_assign(std::string(name), id);
            r.clear_global(name);  // the texture it had before is not the project's any more
            return false;
        }
        if (open != globals_open_.end()) globals_open_.erase(open);
        const auto size = r.textures().size(key);
        r.set_global_texture(name, index, size[0], size[1]);
        return true;
    };
    for (const auto& [name, value] : next) {
        const auto had = globals_applied_.find(name);
        if (other_run || had == globals_applied_.end() || had->second != value || value.kind == renderer::ShaderGlobalKind::Texture) (void)renderer::apply_shader_global(*renderer_, name, value, bind);
    }
    std::erase_if(globals_open_, [&](const auto& o) { const auto at = next.find(o.first); return at == next.end() || at->second.texture != o.second; });
    globals_applied_ = std::move(next);
}

bool SceneView::animating() const noexcept { return clock_.animate() && !s_.playing(); }

void SceneView::advance_clock(float seconds) {
    clock_.set_animate(s_.view_animate);
    if (!s_.playing() && wanted() && in_front_) clock_.advance(static_cast<double>(seconds));
    given_seconds_ = std::max(0.0, given_seconds_) + static_cast<double>(seconds);
}

bool SceneView::advance_preview(float seconds) {
    const bool cloth = cloth_playing_ && seconds > 0 && std::isfinite(seconds);
    if (cloth) cloth_time_ += static_cast<double>(seconds);
    if (!preview_.entity.valid() || !preview_.playing || seconds == 0 || !std::isfinite(seconds)) return cloth;
    const float d = preview_.duration;
    float t = preview_.time + seconds * preview_.speed;
    if (d <= 0) t = 0;
    else if (preview_.loop) { t = std::fmod(t, d); if (t < 0) t += d; }
    else if (t >= d || t <= 0) { t = std::clamp(t, 0.0f, d); preview_.playing = false; }
    preview_.time = t;
    ++preview_.revision;
    return true;
}

namespace {
void pose_at(animation::Skeleton& rig, const animation::Clip& clip, const animation::ClipBinding& binding, float time, animation::Pose& model) {
    animation::Pose local = rig.rest;
    animation::sample(clip, binding, animation::state_sample_time(clip, clip.duration > 0 ? time / clip.duration : 0.0f, 0), local);
    rig.to_model(local, model);
}
}  // namespace

// `owner_` maps no row of an open streamed world: the stable id finds the previewed one there, asked for again once its rows changed.
ecs::Entity SceneView::preview_root(const ecs::World& w) {
    const OpenDocument* d = s_.active();
    if (!preview_.entity.valid() || d == nullptr) return {};
    if (showing_stream()) {
        PreviewData& p = *preview_data_;
        const scene::Entity* of = d->doc->find(preview_.entity);
        if (of == nullptr) return {};
        const auto* held = w.alive(p.root) ? w.get_read<ecs::StableId>(p.root) : nullptr;
        if (held != nullptr && held->value == of->stable) return p.root;
        if (p.sought == std::pair{of->stable, stream_->revision}) return {};
        p.root = ecs::find_stable(w, of->stable);
        p.sought = {of->stable, stream_->revision};
        return p.root;
    }
    const auto doc_of = [&](ecs::Entity e) { const auto it = owner_.find(e.id()); return it != owner_.end() ? it->second : scene::LocalId{}; };
    for (const auto& [id, local] : owner_) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (local != preview_.entity || !w.alive(e)) continue;
        const ecs::Entity parent = ecs::parent_of(w, e);
        if (!parent.valid() || doc_of(parent) != preview_.entity) return e;
    }
    return {};
}

bool SceneView::previewed(const ecs::World& w, ecs::Entity entity) {
    const OpenDocument* d = s_.active();
    if (!preview_.entity.valid() || d == nullptr) return false;
    if (showing_stream()) {
        const ecs::Entity root = preview_root(w);
        for (int hops = 0; root.valid() && entity.valid() && hops < 64; ++hops, entity = ecs::parent_of(w, entity)) if (entity == root) return true;
        return false;
    }
    const auto own = owner_.find(entity.id());
    if (own == owner_.end()) return false;
    for (const scene::Entity* e = d->doc->find(own->second); e != nullptr; e = e->parent.valid() ? d->doc->find(e->parent) : nullptr) if (e->id == preview_.entity) return true;
    return false;
}

bool SceneView::preview_bones(const ecs::World& w, ecs::Entity skinned, std::uint64_t mesh, std::span<scene::Mat4> bones) {
    PreviewData& p = *preview_data_;
    if (!preview_.entity.valid() || s_.playing() || p.clip < 0 || static_cast<std::size_t>(p.clip) >= p.clips.size()) return false;
    if (!previewed(w, skinned)) return false;
    auto joints = p.joints.find(mesh);
    if (joints == p.joints.end()) {
        std::string error, sub_asset;
        PreviewData::Joints bound;
        assets::AssetRecord record;
        if (s_.assets() != nullptr && mesh_record(s_, p.skins, assets::AssetId{mesh}, record, sub_asset, error)) {
            const ModelSkins* const skins = skins_of(s_, p.skins, record);
            if (skins == nullptr) return false;
            if (const auto skin = skins->find(sub_asset); skin != skins->end()) bound = {skin->second.joints, animation::bind_names(p.rig, skin->second.joints)};
        }
        if (p.skins.importing(s_.assets() ? s_.assets()->resolve_id(assets::AssetId{mesh}) : assets::AssetId{mesh})) return false;
        joints = p.joints.emplace(mesh, std::move(bound)).first;
    }
    const std::vector<int>& joint_bones = joints->second.bones;
    if (joint_bones.empty()) return false;
    if (p.posed != preview_.revision) {
        animation::Pose model;
        pose_at(p.rig, p.clips[static_cast<std::size_t>(p.clip)], p.binding, preview_.time, model);
        p.model.resize(model.size());
        for (std::size_t b = 0; b < model.size(); ++b) p.model[b] = animation::matrix(model[b]);
        p.posed = preview_.revision;
    }
    for (std::size_t j = 0; j < bones.size(); ++j) {
        const int b = j < joint_bones.size() ? joint_bones[j] : -1;
        bones[j] = b >= 0 && static_cast<std::size_t>(b) < p.model.size() ? p.model[static_cast<std::size_t>(b)] : scene::Mat4{};
    }
    return true;
}

const std::unordered_map<std::uint64_t, scene::Mat4>* SceneView::preview_worlds(const ecs::World& w) {
    PreviewData& p = *preview_data_;
    const OpenDocument* d = s_.active();
    if (!preview_.entity.valid() || s_.playing() || d == nullptr || p.clip < 0 || static_cast<std::size_t>(p.clip) >= p.clips.size()) return nullptr;
    const ecs::Entity root = preview_root(w);
    if (!root.valid()) return nullptr;
    // the rig and the pose as play builds them: entities named as the expanded scene names them, the take at its clip time
    std::unordered_map<std::uint64_t, std::string> names;
    const EditMirror& mirror = edit_mirror(s_);
    if (showing_stream()) p.name_chunk(s_, *d);
    else if (const scene::Document* expanded = mirror.expanded())
        for (const scene::LocalId id : expanded->all()) if (const ecs::Entity e = mirror.entity(id); e.valid()) names[e.id()] = expanded->find(id)->name;
    const auto name = [&, streamed = showing_stream()](const ecs::World&, ecs::Entity e) {
        const auto& known = streamed ? p.chunk_names : names;
        const ecs::StableId* const stable = streamed ? w.get_read<ecs::StableId>(e) : nullptr;
        const auto it = known.find(!streamed ? e.id() : stable != nullptr ? stable->value : 0);
        return it != known.end() ? it->second : std::string();
    };
    animation::Skeleton rig;
    std::vector<ecs::Entity> bones;
    animation::collect_entity_rig(w, root, name, rig, bones);
    animation::present_take(w, root, rig, bones, p.clips[static_cast<std::size_t>(p.clip)], preview_.time, preview_worlds_);
    return preview_worlds_.empty() ? nullptr : &preview_worlds_;
}

bool SceneView::preview_pose(std::vector<std::pair<std::string, std::array<float, 3>>>& bones, std::string& error) {
    PreviewData& p = *preview_data_;
    bones.clear();
    if (!preview_.entity.valid() || p.clip < 0) { error = "no clip preview"; return false; }
    animation::Pose model;
    pose_at(p.rig, p.clips[static_cast<std::size_t>(p.clip)], p.binding, preview_.time, model);
    for (std::size_t b = 0; b < model.size(); ++b) bones.emplace_back(p.rig.names[b], std::array<float, 3>{model[b].t.x, model[b].t.y, model[b].t.z});
    return true;
}

SceneView& scene_view(Session& s) {
    std::unique_ptr<CommandState>& state = s.command_state(kStateKey);
    if (state == nullptr) state = std::make_unique<SceneView>(s);
    return static_cast<SceneView&>(*state);
}

EditSystemsRun* find_edit_systems(Session& s) {
    const std::unique_ptr<CommandState>& state = s.command_state(kStateKey);
    return state != nullptr ? &static_cast<SceneView&>(*state).systems() : nullptr;
}

void release_scene_view(Session& s, std::shared_ptr<std::atomic<bool>> ended) {
    release_graph_preview(s);
    std::unique_ptr<CommandState>& view = s.command_state(kStateKey);
    if (view != nullptr && ended != nullptr) static_cast<SceneView&>(*view).end_beside();
    view.reset();
    if (ended != nullptr) tell_when_closed(ended);
    release_edit_mirror(s);
}

// ---- markers ---------------------------------------------------------------------------------

scene::Mat4 SceneView::world_matrix(const scene::Document& doc, scene::LocalId id) {
    // a document that is not the active scene (the play document, another open scene) is asked each time
    const OpenDocument* active = s_.active();
    if (active == nullptr || active->doc.get() != &doc) return prefab_world_matrix(s_, doc, id);
    if (matrices_ == nullptr) matrices_ = std::make_unique<Matrices>();
    Matrices& kept = *matrices_;
    if (kept.doc != &doc || kept.revision != active->revision || kept.project != s_.project_revision() || kept.prefabs != s_.prefab_revision()) {
        kept.world.clear();
        kept.doc = &doc; kept.revision = active->revision; kept.project = s_.project_revision(); kept.prefabs = s_.prefab_revision();
    }
    const auto found = kept.world.find(id.value);
    if (found != kept.world.end()) return found->second;
    return kept.world.emplace(id.value, prefab_world_matrix(s_, doc, id)).first->second;
}

scene::Mat4 document_matrix(Session& s, const scene::Document& doc, scene::LocalId id) { return scene_view(s).world_matrix(doc, id); }

void entity_position(Session& s, const scene::Document& doc, scene::LocalId id, float out[3]) {
    const ecs::Entity e = s.playing() ? s.play_entity(id) : ecs::kNullEntity;
    const scene::Mat4 m = e.valid() && s.world() != nullptr ? scene::world_of(*s.world(), e) : document_matrix(s, doc, id);
    out[0] = m.at(0, 3); out[1] = m.at(1, 3); out[2] = m.at(2, 3);
}

bool marked_entity(const scene::Entity& e) {
    static constexpr const char* kDrawing[] = {"MeshRenderer", "SpriteRenderer", "SpriteFrame2D", "CsgBrush", "CsgCombine", "SplineSweep", "SplineArray", "TileLayer2D", "TileChunk2D", "GroundPatch", "Water", "Ocean"};
    return std::none_of(std::begin(kDrawing), std::end(kDrawing), [&e](const char* type) { return e.components.contains(type); });
}

namespace {
struct ShownKept final : CommandState {
    ShownEntities now;
    const scene::Document* doc = nullptr;
    std::uint64_t revision = 0, project = 0, prefabs = 0;
    bool waits = false;                                // a prefab it names is still being read
    std::map<std::string, bool, std::less<>> drawing;  // whether a prefab draws, until one changes
};

// Whether an entity of the prefab draws; one a window's job still reads counts as drawing and is asked again.
bool prefab_draws(Session& s, const PrefabsNow& prefabs, const std::string& path, ShownKept& kept) {
    if (const auto found = kept.drawing.find(path); found != kept.drawing.end()) return found->second;
    const scene::DocumentEntry* entry = s.project() != nullptr ? s.project()->document_by_path(path) : nullptr;
    if (s.in_window() && !prefabs.cache.knows(path) && (entry == nullptr || s.document(entry->name) == nullptr)) { kept.waits = true; return true; }
    kept.drawing.emplace(path, false);  // what a prefab that names itself finds
    const scene::Document* const doc = prefabs.load(path);
    if (doc == nullptr) return false;
    for (const scene::LocalId id : doc->all()) {
        const scene::Entity* e = doc->find(id);
        if (e == nullptr || (marked_entity(*e) && (e->prefab == nullptr || !prefab_draws(s, prefabs, e->prefab->path, kept)))) continue;
        return kept.drawing[path] = true;
    }
    return false;
}
}  // namespace

const ShownEntities& shown_entities(Session& s, const scene::Document& doc) {
    std::unique_ptr<CommandState>& state = s.command_state("viewport.shown");
    if (state == nullptr) state = std::make_unique<ShownKept>();
    auto& kept = static_cast<ShownKept&>(*state);
    const OpenDocument* active = s.active();
    const bool keeps = !s.playing() && active != nullptr && active->doc.get() == &doc;  // a document in play changes without a revision
    const bool prefabs_stand = kept.prefabs == s.prefab_revision() && kept.project == s.project_revision();
    if (keeps && prefabs_stand && !kept.waits && kept.doc == &doc && kept.revision == active->revision) return kept.now;
    if (!prefabs_stand || kept.waits) kept.drawing.clear();
    kept.doc = keeps ? &doc : nullptr;
    kept.revision = keeps ? active->revision : 0;
    kept.project = s.project_revision(); kept.prefabs = s.prefab_revision();
    kept.waits = false;
    kept.now.ids.clear();
    ++kept.now.serial;
    const PrefabsNow prefabs(s);
    const std::vector<scene::LocalId> all = doc.all();
    for (auto it = all.rbegin(); it != all.rend(); ++it) {  // an entity comes after everything below it
        const scene::Entity* e = doc.find(*it);
        if (e == nullptr) continue;
        if (!kept.now.ids.contains(it->value) && marked_entity(*e) && (e->prefab == nullptr || !prefab_draws(s, prefabs, e->prefab->path, kept))) continue;
        kept.now.ids.insert(it->value);
        if (e->parent.valid()) kept.now.ids.insert(e->parent.value);
    }
    return kept.now;
}

namespace {
// The markers a rect of a picture reaches, with where each stands in it: x and y in pixels, z its distance.
struct Reached { float from_middle = 0; scene::LocalId id; std::array<float, 3> at{}; bool selected = false; };
std::vector<Reached> reached_markers(Session& s, float width, float height, float x, float y, float w, float h, float tolerance,
                                     float scale = 1, const Camera* from = nullptr) {
    std::vector<Reached> out;
    if (!scene_gizmo_icons_visible(s) || !s.active()) return out;
    const auto& frame = collect_gizmos(s, width / scale, height / scale, from);
    for (const auto* batch : frame.drawn) for (const auto& primitive : batch->primitives) {
        const bool has_icon = primitive.kind == GizmoKind::Icon;
        if (!has_icon && (primitive.kind != GizmoKind::Marker || primitive.b.z != 0)) continue;
        const auto& row = batch->instances[primitive.row];
        const auto id = row.id;
        if (!id.valid() || !row.visible || !primitive.pickable || (row.flags & GizmoLocked)) continue;
        const auto position = row.world.transform_point(primitive.a);
        const float p[] = {position.x, position.y, position.z};
        float sx, sy, depth;
        if (!world_to_view(frame.camera, width, height, p, sx, sy, depth)) continue;
        const float tol = has_icon ? std::max(tolerance, 12.0f * scale) : tolerance;
        const float dx = std::max({x - tol - sx, sx - (x + w + tol), 0.0f}), dy = std::max({y - tol - sy, sy - (y + h + tol), 0.0f});
        if (dx > 0 || dy > 0) continue;
        const float cx = x + w / 2, cy = y + h / 2;
        out.push_back({(sx - cx) * (sx - cx) + (sy - cy) * (sy - cy), id, {sx, sy, depth}, (row.flags & GizmoSelected) != 0});
    }
    return out;
}

// A marker behind what the picture drew shows nothing to click, a selected one stays in front; the nearest to the middle comes first.
std::vector<scene::LocalId> shown_markers(const Session&, std::vector<Reached> reached, const std::vector<bool>& hidden) {
    std::size_t i = 0;
    std::erase_if(reached, [&](const Reached& m) { return hidden[i++] && !m.selected; });
    std::stable_sort(reached.begin(), reached.end(), [](const Reached& a, const Reached& b) {
        if (a.selected != b.selected) return a.selected;
        if (a.from_middle != b.from_middle) return a.from_middle < b.from_middle;
        return a.at[2] < b.at[2];
    });
    std::vector<scene::LocalId> out;
    for (const Reached& m : reached) out.push_back(m.id);
    return out;
}
}  // namespace

std::vector<scene::LocalId> pick_markers(Session& s, float width, float height, float x, float y, float w, float h, float tolerance) {
    std::vector<Reached> reached = reached_markers(s, width, height, x, y, w, h, tolerance);
    SceneView& view = scene_view(s);
    const float k = static_cast<float>(view.width()) / std::max(1.0f, width);
    std::vector<std::array<float, 3>> points;
    for (const Reached& m : reached) points.push_back({m.at[0] * k, m.at[1] * k, m.at[2]});
    std::vector<bool> hidden;
    view.covered(points, hidden);
    return shown_markers(s, std::move(reached), hidden);
}

// ---- commands --------------------------------------------------------------------------------

namespace {
Value camera_value(const Camera& c) {
    static constexpr const char* kPlanes[] = {"xz", "xy", "yz"};
    return obj({{"x", num(c.x)}, {"y", num(c.y)}, {"z", num(c.z)}, {"yaw", num(c.yaw)}, {"pitch", num(c.pitch)}, {"fov", num(c.fov)}, {"focus", num(c.focus)},
                {"orthographic", Value(c.orthographic)}, {"ortho_size", num(c.ortho_size)}, {"mode_2d", Value(c.mode_2d)},
                {"axis", Value(std::string(kViewAxisNames[static_cast<std::size_t>(camera_axis(c))]))},
                {"grid_plane", Value(std::string(kPlanes[camera_grid_plane(c)]))}});
}
Value ids_value(const std::vector<scene::LocalId>& ids) { Array a; for (const scene::LocalId id : ids) a.emplace_back(id.str()); return Value(std::move(a)); }

}  // namespace

// A pick's hits applied as the pointer does: replace, add (shift), toggle (command), or none (a query).
CommandResult apply_pick(Session& s, const std::vector<scene::LocalId>& hits, std::string_view mode, const SelectionMark* before, const std::string& document) {
    if (mode != "none") {
        std::vector<scene::LocalId> next = mode == "replace" ? std::vector<scene::LocalId>{} : s.selection();
        scene::LocalId primary = s.primary();
        for (const scene::LocalId id : hits) {
            const auto at = std::find(next.begin(), next.end(), id);
            if (mode == "toggle" && at != next.end()) { next.erase(at); if (primary == id) primary = {}; continue; }
            if (at == next.end()) next.push_back(id);
            primary = id;
            if (mode == "replace" && hits.size() == 1) break;
        }
        if (!hits.empty() && mode == "replace") primary = hits.front();
        s.select_undoable(next, primary, before);
    }
    Value r = obj({{"hits", ids_value(hits)}, {"selection", ids_value(s.selection())}, {"primary", Value(s.primary().valid() ? s.primary().str() : std::string())}});
    if (!document.empty()) r.set("document", Value(document));
    return CommandResult::success(std::move(r));
}

namespace {
bool size_args(SceneView& v, const CommandArgs& a, std::string& error) {
    std::uint64_t w = v.width(), h = v.height();
    if (!a.whole("width", w, 8, 8192, w, error) || !a.whole("height", h, 8, 8192, h, error)) return false;
    v.set_size(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
    return true;
}

struct PickArgs {
    std::uint64_t width = 0, height = 0, x = 0, y = 0, rect_width = 1, rect_height = 1;
    std::string mode;
    bool through = false;
    [[nodiscard]] bool adding() const { return mode == "add" || mode == "toggle"; }
};
bool pick_args(const CommandArgs& a, PickArgs& p, std::string& error) {
    if (!a.whole("x", 0, 0, p.width - 1, p.x, error) || !a.whole("y", 0, 0, p.height - 1, p.y, error)) return false;
    if (!a.whole("rect_width", 1, 1, p.width, p.rect_width, error) || !a.whole("rect_height", 1, 1, p.height, p.rect_height, error)) return false;
    if (a.get("x") == nullptr || a.get("y") == nullptr) { error = "x and y name the pixel"; return false; }
    p.mode = a.str("mode", "replace");
    if (p.mode != "replace" && !p.adding() && p.mode != "none") { error = "mode is replace, add, toggle or none"; return false; }
    p.through = a.flag("through");
    return true;
}
std::vector<scene::LocalId> picked_markers(Session& s, const PickArgs& p) {
    const float scale = scene_view(s).scale();
    return pick_markers(s, static_cast<float>(p.width) / scale, static_cast<float>(p.height) / scale, static_cast<float>(p.x) / scale,
                        static_cast<float>(p.y) / scale, static_cast<float>(p.rect_width) / scale, static_cast<float>(p.rect_height) / scale, 10);
}
CommandResult end_pick(Session& s, const PickArgs& p, std::vector<scene::LocalId> hits, const std::vector<scene::LocalId>& drawn, const SelectionMark& before, std::string document,
                       std::vector<SceneView::Under> through) {
    // markers are the active document's: their ids name nothing in the hits' document when that is another
    if (!document.empty() && document != before.document) hits.clear();
    if (document.empty()) document = before.document;
    if (p.rect_width == 1 && p.rect_height == 1 && !drawn.empty()) {
        const auto top = std::find(hits.begin(), hits.end(), drawn.front());
        if (top != hits.end()) {
            std::rotate(hits.begin(), top, top + 1);
            if (!p.through) hits.resize(1);
        }
    }
    for (const scene::LocalId id : drawn) if (std::find(hits.begin(), hits.end(), id) == hits.end()) hits.push_back(id);
    if (p.through) for (std::size_t i = hits.size(); i-- > 0;) {
        std::erase_if(through, [&](const SceneView::Under& u) { return u.id == hits[i] && u.document == document; });
        through.insert(through.begin(), {document, hits[i]});
    }
    CommandResult out = apply_pick(s, hits, p.mode, &before, scene_view(s).streamed() != nullptr ? document : std::string());
    if (!p.through || !out.ok) return out;
    Array under;
    for (const SceneView::Under& u : through) {
        const OpenDocument* d = s.document(u.document);
        const scene::Entity* e = d != nullptr ? d->doc->find(u.id) : nullptr;
        if (e != nullptr) under.emplace_back(obj({{"id", Value(u.id.str())}, {"name", Value(e->name)}, {"document", Value(u.document)}}));
    }
    out.value.set("under", Value(std::move(under)));
    return out;
}

// A client's pick in an open window: the ids its own camera sees, drawn beside the person's frame; a hit's chunk document is read beside it too.
CommandResult pick_beside(Session& s, const PickArgs& p, std::optional<CommandResult> gizmo_miss = {}) {
    const auto picture = std::make_shared<renderer::ViewPicture>();
    picture->words = true;
    picture->width = static_cast<std::uint32_t>(p.width);
    picture->height = static_cast<std::uint32_t>(p.height);
    const float scale = scene_view(s).scale();
    const Camera camera = game_pixels_active(s) ? game_pixels_camera(s, picture->width, picture->height).view_camera : s.camera;
    // the markers near the asked rect are looked for in this picture too: drawing the person's view from here would take its frame and picture
    const PixelBox asked{static_cast<std::uint32_t>(p.x), static_cast<std::uint32_t>(p.y), static_cast<std::uint32_t>(std::min(p.x + p.rect_width, p.width) - 1),
                         static_cast<std::uint32_t>(std::min(p.y + p.rect_height, p.height) - 1)};
    std::vector<Reached> reached = reached_markers(s, static_cast<float>(p.width), static_cast<float>(p.height), static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.rect_width),
                                                   static_cast<float>(p.rect_height), 10 * scale, scale, &camera);
    PixelBox box = asked;
    for (const Reached& m : reached) box.add(pixel_in(m.at[0], picture->width), pixel_in(m.at[1], picture->height));
    picture->two = !reached.empty() || (p.rect_width == 1 && p.rect_height == 1);
    picture->x = box.x0;
    picture->y = box.y0;
    picture->rect_width = box.x1 - box.x0 + 1;
    picture->rect_height = box.y1 - box.y0 + 1;
    std::string error;
    if (!scene_view(s).queue_picture(camera, picture, error)) return CommandResult::fail(error);
    CommandResult r = CommandResult::success(Value(Object{{"picking", Value(true)}}));
    r.later = [picture, p, asked, box, gizmo_miss = std::move(gizmo_miss), reached = std::move(reached), project = s.resolved_root(), camera](Session& to, CommandResult& out) {
        if (to.resolved_root() != project) { out = CommandResult::fail("viewport.pick: the project was closed"); return true; }
        SceneView& v = scene_view(to);
        v.step_pictures();
        if (!picture->ended) return false;
        if (!picture->error.empty()) { out = CommandResult::fail(picture->error); return true; }
        const SelectionMark before = to.selection_mark();
        std::vector<scene::LocalId> drawn;
        std::vector<SceneView::Under> through;
        std::string document, opening;
        const std::size_t row = picture->rect_width;
        std::vector<std::uint32_t> ids;
        for (std::uint32_t y = asked.y0; y <= asked.y1; ++y) {
            const auto from = picture->read.begin() + static_cast<std::ptrdiff_t>((y - box.y0) * row + (asked.x0 - box.x0));
            ids.insert(ids.end(), from, from + static_cast<std::ptrdiff_t>(asked.x1 - asked.x0 + 1));
        }
        std::vector<bool> hidden;
        for (const Reached& m : reached) {
            const std::size_t at = (pixel_in(m.at[1], picture->height) - box.y0) * row + (pixel_in(m.at[0], picture->width) - box.x0);
            hidden.push_back(behind(m.at[2], std::bit_cast<float>(picture->read_second[at])));
        }
        if (gizmo_miss && (ids.empty() || !(ids.front() & 0x80000000u))) {
            const auto markers = shown_markers(to, reached, hidden);
            out = markers.empty() ? *gizmo_miss : CommandResult::success(obj({{"handle", Value("none")}, {"entity", Value(markers.front().str())}, {"document", Value(before.document)}}));
            return true;
        }
        auto entities = v.drawn_entities(ids, picture.get());
        if (ids.size() == 1 && picture->two && !(ids.front() & 0x80000000u)) {
            const std::size_t at = (asked.y0 - box.y0) * row + (asked.x0 - box.x0);
            v.pick_surface(camera, picture->width, picture->height, asked.x0, asked.y0, std::bit_cast<float>(picture->read_second[at]), entities);
        }
        if (!v.resolve_ids(entities, drawn, p.adding(), document, &opening)) return false;
        if (gizmo_miss) {
            out = drawn.empty() ? *gizmo_miss : CommandResult::success(obj({{"handle", Value("none")}, {"entity", Value(drawn.front().str())}, {"document", Value(document)}}));
            return true;
        }
        if (p.through) v.pass_through(camera, picture->width, picture->height, asked.x0, asked.y0, drawn, document, through, &opening);
        if (!opening.empty()) return false;
        if (v.streamed() != nullptr && p.mode == "replace" && !document.empty()) to.set_active(document);
        out = end_pick(to, p, shown_markers(to, reached, hidden), drawn, before, std::move(document), std::move(through));
        return true;
    };
    return r;
}

CommandResult viewport_pick(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    std::string error;
    PickArgs p;
    const bool beside = s.client_beside();
    if (!beside && !size_args(v, a, error)) return CommandResult::fail(error);
    if (!a.whole("width", v.width(), 8, 8192, p.width, error) || !a.whole("height", v.height(), 8, 8192, p.height, error) || !pick_args(a, p, error)) return CommandResult::fail(error);
    if (beside) return pick_beside(s, p);
    std::vector<scene::LocalId> hits = picked_markers(s, p), drawn;
    // only a replacing pick moves to another chunk's document; adding and toggling stay in the active one; `none` reports any
    const SelectionMark before = s.selection_mark();
    std::string document, opening;
    if (p.mode != "none") v.pick_when_open(nullptr);  // the newest pick counts
    if (!v.pick(static_cast<std::uint32_t>(p.x), static_cast<std::uint32_t>(p.y), static_cast<std::uint32_t>(p.rect_width), static_cast<std::uint32_t>(p.rect_height), drawn, error,
                p.mode == "replace", p.adding(), &document, &opening)) return CommandResult::fail(error);
    if (!opening.empty() && p.mode != "none") {
        if (p.mode == "replace") s.select({});  // what was selected is not what the next command means
        v.pick_when_open([&s, mode = p.mode, before](const std::vector<scene::LocalId>& found, const std::string& in) { (void)apply_pick(s, found, mode, &before, in); });
        return CommandResult::success(obj({{"hits", Value(Array{})}, {"opening", Value(opening)}}));
    }
    std::vector<SceneView::Under> through;
    if (opening.empty() && p.through && !v.pick_through(static_cast<std::uint32_t>(p.x), static_cast<std::uint32_t>(p.y), through, error, &opening)) return CommandResult::fail(error);
    if (!opening.empty()) return CommandResult::success(obj({{"hits", Value(Array{})}, {"opening", Value(opening)}}));
    return end_pick(s, p, std::move(hits), drawn, before, std::move(document), std::move(through));
}

const char* exposure_mode_name(renderer::ExposureMode m) { return m == renderer::ExposureMode::Auto ? "auto" : m == renderer::ExposureMode::Physical ? "physical" : "fixed"; }

// What the last rendered frame was drawn at.
void add_exposure(Object& o, float ev100, const renderer::Camera& camera) {
    o.emplace_back("ev100", Value(static_cast<double>(ev100)));
    o.emplace_back("exposure_mode", Value(exposure_mode_name(camera.exposure_mode)));
    o.emplace_back("post_processing", Value(camera.post_processing));
}

void add_exposure_report(Object& o, const SceneView& v) {
    const renderer::RenderStats* st = v.render_stats();
    const renderer::ExtractedCamera* fc = v.frame_camera();
    if (st != nullptr && fc != nullptr) add_exposure(o, st->exposure_ev100, fc->camera);
}

// A client's render in an open window: pictures from its own camera beside the person's frames, encoded and written by a job.
struct ClientRender {
    std::shared_ptr<const platform::ResolvedRoot> project;
    Camera camera;
    std::uint32_t width = 0, height = 0;
    std::uint64_t frames = 1, drawn = 0;
    std::size_t impostors_left = 0;  // when the last picture was asked for or ended, the larger
    std::shared_ptr<renderer::ViewPicture> picture;
    std::vector<double> times;
    std::function<bool(std::span<const std::uint8_t>, std::string&, std::string&)> write;
    std::string file, error;
    std::atomic<bool> written{false};
    bool writing = false;
    Object report;
};

bool step_client_render(const std::shared_ptr<ClientRender>& c, Session& s, CommandResult& out) {
    if (s.resolved_root() != c->project) { out = CommandResult::fail("viewport.render: the project was closed"); return true; }
    if (c->writing) {
        if (!c->written.load(std::memory_order_acquire)) return false;
        if (!c->error.empty()) { out = CommandResult::fail(c->error); return true; }
        c->report.emplace_back("out", Value(c->file));
        out = CommandResult::success(Value(std::move(c->report)));
        return true;
    }
    SceneView& v = scene_view(s);
    std::string error;
    const auto ask = [&] {
        c->picture = std::make_shared<renderer::ViewPicture>();
        c->picture->width = c->width;
        c->picture->height = c->height;
        // every picture after the first turns the camera a little, as an orbiting user does
        Camera camera = c->camera;
        camera.yaw += 0.0015f * static_cast<float>(c->drawn);
        c->impostors_left = v.impostors_left();
        if (!v.queue_picture(camera, c->picture, error)) return false;
        v.step_pictures();  // a view the window does not show begins with it at once
        return true;
    };
    if (c->picture != nullptr) v.step_pictures();
    else if (s.script_types_loading()) return false;  // the picture has the project's components and systems
    else if (!ask()) { out = CommandResult::fail(error); return true; }
    if (!c->picture->ended) return false;
    if (!c->picture->error.empty()) { out = CommandResult::fail(c->picture->error); return true; }
    c->impostors_left = std::max(c->impostors_left, v.impostors_left());
    c->times.push_back(c->picture->cpu_ms);
    if (++c->drawn < c->frames) {
        c->picture = nullptr;
        if (s.script_types_loading() || ask()) return false;
        out = CommandResult::fail(error);
        return true;
    }
    double total = 0;
    for (const double ms : c->times) total += ms;
    std::sort(c->times.begin(), c->times.end());
    Object& o = c->report;
    o.emplace_back("width", Value(static_cast<std::int64_t>(c->width)));
    o.emplace_back("height", Value(static_cast<std::int64_t>(c->height)));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(c->frames)));
    o.emplace_back("beside", Value(true));  // drawn beside the window's frames: the times are what the pictures added to them on the CPU
    o.emplace_back("frame_ms_mean", num(total / static_cast<double>(c->frames)));
    o.emplace_back("frame_ms_median", num(c->times[c->times.size() / 2]));
    o.emplace_back("frame_ms_p95", num(c->times[std::min(c->times.size() - 1, c->times.size() * 95 / 100)]));
    o.emplace_back("assets_loading", Value(static_cast<std::int64_t>(v.assets_loading())));
    o.emplace_back("complete", Value(v.assets_loading() == 0 && c->picture->lacks.empty() && s.opening_world().empty()));
    if (const std::string& lacks = c->picture->lacks; !lacks.empty()) {
        s.log(core::Severity::Warning, "viewport", "the picture lacks " + lacks);
        o.emplace_back("lacks", Value(lacks));
    }
    o.emplace_back("impostors_left", Value(static_cast<std::int64_t>(c->impostors_left)));
    if (c->impostors_left > 0) s.log(core::Severity::Warning, "viewport", impostors_left_text(c->impostors_left));
    add_exposure(o, c->picture->ev100, c->picture->camera.camera);
    if (!c->write) { out = CommandResult::success(Value(std::move(o))); return true; }
    c->writing = true;
    jobs::JobDesc job;
    job.name = "viewport-picture";
    job.subsystem = "editor";
    job.background = true;
    job.fn = [c] {
        c->picture->encode();
        assets::Image img;
        img.width = c->width; img.height = c->height; img.pixels = std::move(c->picture->rgba);
        if (!c->write(assets::encode_png(img), c->file, c->error) && c->error.empty()) c->error = "cannot write the picture";
        c->written.store(true, std::memory_order_release);
        platform::wake_events();  // a waiting editor loop answers in the next tick
    };
    jobs::run(std::move(job));
    return false;
}

CommandResult viewport_render(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    std::string error;
    if (s.client_beside()) {
        const auto c = std::make_shared<ClientRender>();
        std::uint64_t w = v.width(), h = v.height();
        if (!a.whole("width", w, 8, 8192, w, error) || !a.whole("height", h, 8, 8192, h, error) || !a.whole("frames", 1, 1, 100000, c->frames, error)) return CommandResult::fail(error);
        c->width = static_cast<std::uint32_t>(w);
        c->height = static_cast<std::uint32_t>(h);
        c->camera = game_pixels_active(s) ? game_pixels_camera(s, c->width, c->height).view_camera : s.camera;
        c->project = s.resolved_root();
        if (const std::string out = a.str("out"); !out.empty() && !(c->write = project_output_writer(s, out, error))) return CommandResult::fail(error);
        CommandResult r = CommandResult::success(Value(Object{{"rendering", Value(true)}}));
        r.later = [c](Session& to, CommandResult& out) { return step_client_render(c, to, out); };
        return r;
    }
    if (!size_args(v, a, error)) return CommandResult::fail(error);
    edit_systems(s).wait_checked();  // the first picture after a script load has the project's systems too
    std::uint64_t frames = 1;
    if (!a.whole("frames", 1, 1, 100000, frames, error)) return CommandResult::fail(error);
    const Camera kept = s.camera;
    std::vector<double> times;
    const std::int64_t start = platform::monotonic_ns();
    double cpu = 0, gpu = 0;
    std::int64_t last = start;
    for (std::uint64_t i = 0; i < frames; ++i) {
        // every frame after the first turns the camera a little, so each one renders what an orbiting user sees
        if (i > 0) { s.camera.yaw = kept.yaw + 0.0015f * static_cast<float>(i); s.camera_moved(); }
        if (!v.render_now(error)) { s.camera = kept; s.camera_moved(); return CommandResult::fail(error); }
        const std::int64_t now = platform::monotonic_ns();
        times.push_back(static_cast<double>(now - last) / 1e6);
        last = now;
        cpu += v.stats().cpu_ms;
        gpu += v.stats().gpu_ms;
    }
    s.camera = kept;
    s.camera_moved();
    const double total = static_cast<double>(platform::monotonic_ns() - start) / 1e6;
    if (!v.render_now(error)) return CommandResult::fail(error);
    const std::string out = a.str("out");
    std::vector<std::uint8_t> rgba;
    if (!out.empty()) {
        if (std::optional<CommandResult> later = picture_later(s, "scene", a, &viewport_render)) return std::move(*later);
        if (!v.read_whole(rgba, error)) return CommandResult::fail(error);
    }
    ViewLacks lacks = v.picture_lacks();
    if (const std::string_view world = s.opening_world(); !world.empty() && lacks.names.find(world) == std::string::npos) lacks.add("the world " + std::string(world) + ", which opens");
    std::vector<double> sorted = times;
    std::sort(sorted.begin(), sorted.end());
    Object o;
    o.emplace_back("width", Value(static_cast<std::int64_t>(v.width())));
    o.emplace_back("height", Value(static_cast<std::int64_t>(v.height())));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(frames)));
    o.emplace_back("frame_ms_mean", num(total / static_cast<double>(frames)));
    o.emplace_back("frame_ms_median", num(sorted[sorted.size() / 2]));
    o.emplace_back("frame_ms_p95", num(sorted[std::min(sorted.size() - 1, sorted.size() * 95 / 100)]));
    o.emplace_back("cpu_ms_mean", num(cpu / static_cast<double>(frames)));
    o.emplace_back("gpu_ms_mean", num(gpu / static_cast<double>(frames)));
    o.emplace_back("instances", Value(static_cast<std::int64_t>(v.stats().instances)));
    o.emplace_back("assets_loading", Value(static_cast<std::int64_t>(v.assets_loading())));
    o.emplace_back("complete", Value(lacks.names.empty()));
    if (!lacks.names.empty()) o.emplace_back("lacks", Value(lacks.names));
    o.emplace_back("id_draws", Value(static_cast<std::int64_t>(v.stats().id_draws)));
    o.emplace_back("impostors_left", Value(static_cast<std::int64_t>(v.impostors_left())));
    add_exposure_report(o, v);
    // the picture lacks the project's systems: this call does not hold the window for them
    if (const std::string systems = edit_systems(s).state(); s.game_code_leaves() && systems != "none" && systems != "off") o.emplace_back("edit_systems", Value(systems));
    if (!out.empty()) {
        if (!lacks.names.empty()) s.log(core::Severity::Warning, "viewport", "the picture lacks " + lacks.names);
        assets::Image img;
        img.width = v.width(); img.height = v.height(); img.pixels = std::move(rgba);
        std::string file;
        if (!write_project_output(s, out, assets::encode_png(img), file, error)) return CommandResult::fail(error);
        o.emplace_back("out", Value(file));
    }
    return CommandResult::success(Value(std::move(o)));
}

// The view's cull stage and frozen culling (manual 15, "Frozen culling"), and the renderer's store and cull counters of its last frame.
CommandResult viewport_culling(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    renderer::CullStage stage = v.cull_stage_pinned() ? v.cull_stage() : renderer::CullStage::Auto;
    if (const std::string text = a.str("stage"); !text.empty()) {
        if (text == "auto") stage = renderer::CullStage::Auto;
        else if (text == "cpu") stage = renderer::CullStage::Cpu;
        else if (text == "gpu") stage = renderer::CullStage::Gpu;
        else return CommandResult::fail("stage is auto, cpu or gpu");
    }
    const bool freeze = a.flag("freeze", v.culling_frozen());
    int draw_count = v.draw_count_pinned() ? (v.draw_count() ? 1 : 0) : -1;
    if (const std::string text = a.str("draw_count"); !text.empty()) {
        if (text == "auto") draw_count = -1;
        else if (text == "on") draw_count = 1;
        else if (text == "off") draw_count = 0;
        else return CommandResult::fail("draw_count is auto, on or off");
    }
    // an occlusion switch: project, auto, on or off; false where the text is none of them
    const auto occlusion_arg = [&a](const char* name, int& pinned) {
        const std::string text = a.str(name);
        if (text.empty()) return true;
        if (text == "project") pinned = -1;
        else if (text == "auto") pinned = static_cast<int>(renderer::Occlusion::Auto);
        else if (text == "on") pinned = static_cast<int>(renderer::Occlusion::On);
        else if (text == "off") pinned = static_cast<int>(renderer::Occlusion::Off);
        else return false;
        return true;
    };
    int occlusion = v.occlusion_pinned() ? static_cast<int>(v.occlusion()) : -1;
    int occlusion_shadows = v.occlusion_shadows_pinned() ? static_cast<int>(v.occlusion_shadows()) : -1;
    int occlusion_depth_normals = v.occlusion_depth_normals_pinned() ? static_cast<int>(v.occlusion_depth_normals()) : -1;
    if (!occlusion_arg("occlusion", occlusion)) return CommandResult::fail("occlusion is project, auto, on or off");
    if (!occlusion_arg("occlusion_shadows", occlusion_shadows)) return CommandResult::fail("occlusion_shadows is project, auto, on or off");
    if (!occlusion_arg("occlusion_depth_normals", occlusion_depth_normals)) return CommandResult::fail("occlusion_depth_normals is project, auto, on or off");
    int portals = v.portals_pinned() ? static_cast<int>(v.portals()) : -1;
    if (const std::string text = a.str("portals"); !text.empty()) {
        if (text == "project") portals = -1;
        else if (text == "on") portals = static_cast<int>(renderer::Portals::On);
        else if (text == "off") portals = static_cast<int>(renderer::Portals::Off);
        else return CommandResult::fail("portals is project, on or off");
    }
    v.set_culling(stage, freeze);
    v.set_draw_count(draw_count);
    v.set_occlusion(occlusion);
    v.set_portals(portals);
    v.set_occlusion_shadows(occlusion_shadows);
    v.set_occlusion_depth_normals(occlusion_depth_normals);
    std::string error;
    if (!v.render_now(error)) return CommandResult::fail(error);
    Object o;
    const renderer::CullStage now = v.cull_stage();  // auto follows the project's stage
    o.emplace_back("stage", Value(now == renderer::CullStage::Gpu ? "gpu" : now == renderer::CullStage::Cpu ? "cpu" : "auto"));
    o.emplace_back("freeze", Value(freeze));
    o.emplace_back("draw_count", Value(v.draw_count_pinned() ? (v.draw_count() ? "on" : "off") : "auto"));
    const renderer::Occlusion occ = v.occlusion();
    const auto occlusion_text = [](bool pinned, renderer::Occlusion value) { return Value(std::string(pinned ? "" : "project ") + (value == renderer::Occlusion::On ? "on" : value == renderer::Occlusion::Off ? "off" : "auto")); };
    o.emplace_back("occlusion", occlusion_text(v.occlusion_pinned(), occ));
    o.emplace_back("occlusion_shadows", occlusion_text(v.occlusion_shadows_pinned(), v.occlusion_shadows()));
    o.emplace_back("occlusion_depth_normals", occlusion_text(v.occlusion_depth_normals_pinned(), v.occlusion_depth_normals()));
    const renderer::Portals por = v.portals();
    o.emplace_back("portals", Value(std::string(v.portals_pinned() ? "" : "project ") + (por == renderer::Portals::Off ? "off" : "on")));
    if (const renderer::RenderStats* st = v.render_stats()) {
        o.emplace_back("stats", renderer::store_stats_json(*st));
        o.emplace_back("occlusion_stats", renderer::occlusion_stats_json(*st));
        o.emplace_back("portal_stats", renderer::portal_stats_json(*st));
    }
    return CommandResult::success(Value(std::move(o)));
}

// The sun's shadow levels of the view's frame (manual 15, "Shadow levels"), rendered first.
CommandResult viewport_shadow_levels(Session& s, const CommandArgs&) {
    SceneView& v = scene_view(s);
    std::string error;
    if (!v.render_now(error)) return CommandResult::fail(error);
    const renderer::Renderer* r = v.renderer();
    if (r == nullptr) return CommandResult::fail("the viewport has no renderer");
    return CommandResult::success(renderer::shadow_levels_json(*r));
}

// The exposure and post-processing the Scene view draws with: the scene's frame camera (scene), or the view's own choice.
CommandResult view_scale(Session& s, const CommandArgs& a) {
    if (const Value* v = a.get("scale")) {
        int percent = -1;
        if (v->type() == core::json::Type::String && v->as_string() == "auto") percent = 0;
        else if (v->is_number()) for (const int known : {50, 75, 100}) if (v->as_double() == known) percent = known;
        if (percent < 0) return CommandResult::fail("scale is auto, 100, 75 or 50");
        if (percent != s.view_scale) { s.view_scale = percent; scene_view(s).reset_auto_scale(); s.touch("tool"); }
    }
    SceneView& v = scene_view(s);
    const float drawn = v.moving_scale();
    renderer::RenderSettings scaled;
    scaled.render_scale = drawn;
    const std::array<std::uint32_t, 2> size = renderer::render_scale_size(scaled, v.width(), v.height());
    return CommandResult::success(obj({{"scale", s.view_scale == 0 ? Value("auto") : Value(static_cast<std::int64_t>(s.view_scale))}, {"drawn", num(drawn)},
                                       {"width", Value(static_cast<std::int64_t>(size[0]))}, {"height", Value(static_cast<std::int64_t>(size[1]))}}));
}

CommandResult view_frame_time(Session& s, const CommandArgs& a) {
    const bool was = s.view_frame_time;
    if (std::string error; !asked_state(a, "show", was, s.view_frame_time, error)) return CommandResult::fail(error);
    if (was != s.view_frame_time) s.touch("tool");
    const ViewportStats& st = scene_view(s).stats();
    return CommandResult::success(obj({{"show", Value(s.view_frame_time)}, {"gpu_ms", num(st.gpu_ms)}, {"cpu_ms", num(st.cpu_ms)}, {"frames_per_second", num(st.frames_per_second)}, {"scale", num(st.render_scale)}, {"passes", Value(static_cast<std::int64_t>(st.passes))}}));
}

// What Animate and the clock commands answer: the clock and what the last frame cost with it.
CommandResult clock_report(Session& s) {
    const SceneView& v = scene_view(s);
    const ViewportStats& st = v.stats();
    return CommandResult::success(obj({{"animate", Value(s.view_animate)}, {"time", num(v.clock().seconds())}, {"particles", Value(static_cast<std::int64_t>(v.clock().particles()))},
                                       {"rests", core::json::Value(v.clock_rests())}, {"clock_ms", num(v.clock().cpu_ms())}, {"cpu_ms", num(st.cpu_ms)}, {"gpu_ms", num(st.gpu_ms)}, {"frames_per_second", num(st.frames_per_second)}}));
}

CommandResult view_animate(Session& s, const CommandArgs& a) {
    bool on = s.view_animate;
    if (std::string error; !asked_state(a, "on", on, on, error)) return CommandResult::fail(error);
    if (on != s.view_animate) {
        s.view_animate = on;
        scene_view(s).clock().set_animate(on);
        s.touch("tool");
    }
    return clock_report(s);
}

static_assert(NeutralLight{}.turn == renderer::RenderSettings{}.neutral_turn && NeutralLight{}.height == renderer::kNeutralHeight);

CommandResult view_light(Session& s, const CommandArgs& a) {
    const std::string light = a.str("light");
    if (a.get("light") != nullptr && light != "game" && light != "neutral") return CommandResult::fail("light is game or neutral");
    const bool neutral = light.empty() ? s.view_neutral != a.flag("toggle") : light == "neutral";
    NeutralLight stands = s.view_neutral_light;
    const Value *turn = a.get("turn"), *height = a.get("height");
    if ((turn != nullptr || height != nullptr) && !neutral) return CommandResult::fail("turn and height move the neutral light and the scene's own is chosen: light=neutral chooses it");
    if (turn != nullptr) {
        if (!turn->is_number() || !std::isfinite(turn->as_double())) return CommandResult::fail("turn is a number of degrees around the up axis");
        stands.turn = whole_turn(turn->as_double());
    }
    if (height != nullptr) {
        if (!height->is_number() || !neutral_height_ok(height->as_double())) return CommandResult::fail("height is -90 to 90 degrees over the horizon");
        stands.height = static_cast<float>(height->as_double());
    }
    s.view_neutral_light = stands;  // the view sees it move and draws again; no panel shows it
    if (neutral != s.view_neutral) {
        s.view_neutral = neutral;
        s.touch("tool");
    }
    const DrawModeInfo* mode = find_scene_draw_mode(scene_view(s).draw_mode());
    return CommandResult::success(obj({{"light", Value(neutral ? "neutral" : "game")}, {"turn", num(stands.turn)}, {"height", num(stands.height)}, {"lit", Value(mode == nullptr || mode->post)}}));
}

CommandResult view_clock(Session& s, const CommandArgs& a) {
    if (const Value* t = a.get("time")) {
        if (!t->is_number() || !(t->as_double() >= 0) || t->as_double() > ViewClock::kMaxSeconds) return CommandResult::fail("time is 0 to 86400 seconds");
        scene_view(s).clock().set_seconds(t->as_double());
        s.touch("tool");
    }
    return clock_report(s);
}

CommandResult view_exposure(Session& s, const CommandArgs& a) {
    Camera& c = s.camera;
    const auto pick = [&](const char* key, std::span<const std::string_view> names, std::size_t& index, std::string& error) {
        const std::string given = a.str(key);
        if (a.get(key) == nullptr) return true;
        for (std::size_t i = 0; i < names.size(); ++i) if (given == names[i]) { index = i; return true; }
        error = std::string(key) + " is one of scene, " + std::string(names[1]) + (names.size() > 2 ? ", " + std::string(names[2]) : std::string());
        return false;
    };
    std::size_t mode = static_cast<std::size_t>(c.exposure), post = static_cast<std::size_t>(c.post);
    std::string error;
    if (!pick("mode", kExposureChoiceNames, mode, error) || !pick("post", kPostChoiceNames, post, error)) return CommandResult::fail(error);
    SceneView& v = scene_view(s);
    if (!s.client_beside() && !size_args(v, a, error)) return CommandResult::fail(error);
    float ev100 = c.ev100;
    if (const Value* x = a.get("ev100")) { if (!x->is_number() || !std::isfinite(x->as_double())) return CommandResult::fail("ev100 is a number"); ev100 = std::clamp(static_cast<float>(x->as_double()), -10.0f, 30.0f); }
    const bool changed = mode != static_cast<std::size_t>(c.exposure) || post != static_cast<std::size_t>(c.post) || ev100 != c.ev100;
    c.exposure = static_cast<ExposureChoice>(mode); c.post = static_cast<PostChoice>(post); c.ev100 = ev100;
    if (changed) { s.camera_moved(); if (!s.client_beside()) v.redraw(); }
    Object o;
    o.emplace_back("mode", Value(std::string(kExposureChoiceNames[mode])));
    o.emplace_back("fixed_ev100", Value(static_cast<double>(ev100)));
    o.emplace_back("post", Value(std::string(kPostChoiceNames[post])));
    std::string frame_error;
    // a client's choice belongs to its own camera: no frame of the window's view shows it, its next viewport.render does
    if (s.active() != nullptr && !s.client_beside() && v.render_now(frame_error)) add_exposure_report(o, v);
    return CommandResult::success(Value(std::move(o)));
}

constexpr std::string_view kFlatViewRefusal = "the Scene view is flat: turn 2D off first (view.2d)";

CommandResult view_camera(Session& s, const CommandArgs& a) {
    Camera& c = s.camera;
    if (c.mode_2d) {
        if (const Value* v = a.get("yaw"); v != nullptr && (!v->is_number() || !std::isfinite(v->as_double()) || std::fabs(v->as_double()) > 1e-6))
            return CommandResult::fail(std::string(kFlatViewRefusal));
        if (const Value* v = a.get("pitch"); v != nullptr && (!v->is_number() || !std::isfinite(v->as_double()) || std::fabs(v->as_double()) > 1e-6))
            return CommandResult::fail(std::string(kFlatViewRefusal));
        if (const Value* o = a.get("orthographic"); o != nullptr && (o->type() != core::json::Type::Bool || !o->as_bool()))
            return CommandResult::fail(std::string(kFlatViewRefusal));
    }
    const std::string was = core::json::write(camera_value(c));
    for (const auto& [key, field] : {std::pair<const char*, float*>{"x", &c.x}, {"y", &c.y}, {"z", &c.z}, {"yaw", &c.yaw}, {"pitch", &c.pitch}, {"fov", &c.fov}, {"focus", &c.focus}, {"ortho_size", &c.ortho_size}})
        if (const Value* v = a.get(key)) { if (!v->is_number() || !std::isfinite(v->as_double())) return CommandResult::fail(std::string(key) + " is a number"); *field = static_cast<float>(v->as_double()); }
    if (const Value* o = a.get("orthographic")) {
        if (o->type() != core::json::Type::Bool) return CommandResult::fail("orthographic is a bool");
        if (a.get("ortho_size") == nullptr) set_camera_orthographic(c, o->as_bool());
        else c.orthographic = o->as_bool();
    }
    if (c.mode_2d) { c.yaw = 0.0f; c.pitch = 0.0f; c.orthographic = true; }
    c.pitch = std::clamp(c.pitch, -kHalfPi, kHalfPi);
    c.fov = std::clamp(c.fov, 5.0f, 150.0f);
    c.focus = std::max(0.05f, c.focus);
    c.ortho_size = std::clamp(c.ortho_size, kOrthoMin, kOrthoMax);
    if (core::json::write(camera_value(c)) != was) s.camera_moved();
    return CommandResult::success(camera_value(c));
}

// Frames the selection: the bounds the last frame drew it with, else 1 m boxes at the entities; the camera keeps its angles.
CommandResult view_focus(Session& s, const CommandArgs& a) {
    OpenDocument* d = s.active();
    const bool terrain = s.terrain_selected();
    if (d == nullptr || (!terrain && s.selection().empty())) return CommandResult::fail("nothing selected");
    float lo[3], hi[3];
    SceneView& v = scene_view(s);
    if (terrain) {
        const auto& g = d->doc->grid();
        const auto& t = d->doc->terrain();
        lo[0] = static_cast<float>(g.origin_x);
        lo[1] = static_cast<float>(t.base);
        lo[2] = static_cast<float>(g.origin_z);
        hi[0] = static_cast<float>(g.origin_x + g.cell * g.count_x);
        hi[1] = static_cast<float>(t.base + t.quantum * 65535.0);
        hi[2] = static_cast<float>(g.origin_z + g.cell * g.count_z);
    } else if (!v.selection_bounds(lo, hi, true) && !v.selection_bounds(lo, hi)) {  // one a system hides stands where it was placed
        for (int c = 0; c < 3; ++c) { lo[c] = 1e30f; hi[c] = -1e30f; }
        for (const scene::LocalId id : s.selection()) {
            if (d->doc->find(id) == nullptr) continue;
            float p[3];
            entity_position(s, *d->doc, id, p);
            for (int c = 0; c < 3; ++c) { lo[c] = std::min(lo[c], p[c] - 0.5f); hi[c] = std::max(hi[c], p[c] + 0.5f); }
        }
        if (lo[0] > hi[0]) return CommandResult::fail("nothing selected");
    }
    const float centre[3] = {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2};
    const float radius = 0.5f * std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) + (hi[2] - lo[2]) * (hi[2] - lo[2]));
    const float fitted = std::max(0.5f, radius / std::sin(s.camera.fov * kPi / 360) * 1.1f);
    const Value* given = a.get("distance");
    if (given != nullptr && (!given->is_number() || !(given->as_double() > 0))) return CommandResult::fail("distance is a positive number");
    float dist = given != nullptr ? static_cast<float>(given->as_double()) : fitted;
    float rt[3], up[3], fw[3];
    camera_axes(s.camera, rt, up, fw);
    if (s.camera.orthographic || (terrain && !given)) {
        SceneView& view = scene_view(s);
        const float aspect = static_cast<float>(std::max<std::uint32_t>(1, view.width())) / static_cast<float>(std::max<std::uint32_t>(1, view.height()));
        float hx = 0.0f, hy = 0.0f;
        float perspective = 0.5f;
        for (int k = 0; k < 8; ++k) {
            const float dx = ((k & 1) != 0 ? hi[0] : lo[0]) - centre[0];
            const float dy = ((k & 2) != 0 ? hi[1] : lo[1]) - centre[1];
            const float dz = ((k & 4) != 0 ? hi[2] : lo[2]) - centre[2];
            const float x = std::fabs(dx * rt[0] + dy * rt[1] + dz * rt[2]);
            const float y = std::fabs(dx * up[0] + dy * up[1] + dz * up[2]);
            hx = std::max(hx, x);
            hy = std::max(hy, y);
            const float z = dx * fw[0] + dy * fw[1] + dz * fw[2];
            perspective = std::max(perspective, 1.06f * std::max(y, x / aspect) / std::tan(s.camera.fov * kPi / 360.0f) - z);
        }
        const float fit_half = std::max({hy, hx / std::max(0.1f, aspect), 0.25f}) * 1.15f;
        if (s.camera.orthographic) {
            const float target_ortho = std::clamp(given != nullptr ? dist * std::tan(s.camera.fov * kPi / 360.0f) : fit_half, kOrthoMin, kOrthoMax);
            s.camera.ortho_size = target_ortho;
            if (game_pixels_active(s)) {
                const Scene2DCameraInfo info = scene_2d_camera_info(s);
                if (info.has_camera) {
                    const double vh = static_cast<double>(std::max<std::uint32_t>(1, view.height()));
                    const double raw_scale = vh / std::max(1e-4, 2.0 * static_cast<double>(target_ortho) * static_cast<double>(info.ppu));
                    s.view_game_pixels_zoom = std::clamp(core::saturate_cast<int>(std::floor(raw_scale)), 1, 16);
                }
            }
        } else dist = perspective;
    }
    s.camera.x = centre[0] - fw[0] * dist;
    s.camera.y = centre[1] - fw[1] * dist;
    s.camera.z = centre[2] - fw[2] * dist;
    s.camera.focus = dist;
    s.camera_moved();
    return CommandResult::success(camera_value(s.camera));
}

CommandResult view_orbit(Session& s, const CommandArgs& a) {
    Camera& c = s.camera;
    if (c.mode_2d) return CommandResult::fail(std::string(kFlatViewRefusal));
    float rt[3], up[3], fw[3];
    camera_axes(c, rt, up, fw);
    const float pivot[3] = {c.x + fw[0] * c.focus, c.y + fw[1] * c.focus, c.z + fw[2] * c.focus};
    c.yaw += static_cast<float>(a.num("yaw"));
    c.pitch = std::clamp(c.pitch + static_cast<float>(a.num("pitch")), -1.55f, 1.55f);
    camera_axes(c, rt, up, fw);
    c.x = pivot[0] - fw[0] * c.focus; c.y = pivot[1] - fw[1] * c.focus; c.z = pivot[2] - fw[2] * c.focus;
    s.camera_flew();
    return CommandResult::success(camera_value(c));
}

CommandResult view_fly_speed(Session& s, const CommandArgs& a) {
    if (const Value* v = a.get("speed")) {
        if (!v->is_number() || !(v->as_double() >= static_cast<double>(kFlyMin)) || !(v->as_double() <= static_cast<double>(kFlyMax))) return CommandResult::fail("speed is 0.1 to 1000 metres per second");
        s.fly_speed = static_cast<float>(v->as_double());
        s.fly_speed_set = true;
    } else if (a.flag("fit")) s.fly_speed_set = false;
    fit_fly_speed(s);
    return CommandResult::success(obj({{"speed", num(s.fly_speed)}, {"fast", num(s.fly_speed * user_preferences(s).fly_fast_multiplier)}, {"fitted", Value(!s.fly_speed_set)}}));
}

CommandResult view_fly(Session& s, const CommandArgs& a) {
    Camera& c = s.camera;
    float rt[3], up[3], fw[3];
    camera_axes(c, rt, up, fw);
    const float f = static_cast<float>(a.num("forward")), r = static_cast<float>(a.num("right")), u = static_cast<float>(a.num("up"));
    if (!std::isfinite(f) || !std::isfinite(r) || !std::isfinite(u)) return CommandResult::fail("forward, right and up are numbers");
    if (c.mode_2d) {
        if (const Value* look = a.get("yaw"); look != nullptr && look->is_number() && std::fabs(look->as_double()) > 1e-6)
            return CommandResult::fail(std::string(kFlatViewRefusal));
        if (const Value* look = a.get("pitch"); look != nullptr && look->is_number() && std::fabs(look->as_double()) > 1e-6)
            return CommandResult::fail(std::string(kFlatViewRefusal));
        c.x += r;
        c.y += u;
        s.camera_flew();
        return CommandResult::success(camera_value(c));
    }
    c.x += fw[0] * f + rt[0] * r; c.y += fw[1] * f + rt[1] * r + u; c.z += fw[2] * f + rt[2] * r;
    if (const Value* look = a.get("yaw")) c.yaw += static_cast<float>(look->as_double());
    if (const Value* look = a.get("pitch")) c.pitch = std::clamp(c.pitch + static_cast<float>(look->as_double()), -1.55f, 1.55f);
    s.camera_flew();
    return CommandResult::success(camera_value(c));
}

CommandResult view_2d(Session& s, const CommandArgs& a) {
    bool target = s.camera.mode_2d;
    if (a.get("on") != nullptr || a.get("toggle") != nullptr) {
        if (std::string error; !asked_state(a, "on", s.camera.mode_2d, target, error)) return CommandResult::fail(error);
    }
    set_camera_2d(s, target);
    Value out = camera_value(s.camera);
    out.set("tool", Value(s.tool));
    return CommandResult::success(std::move(out));
}

CommandResult view_game_pixels(Session& s, const CommandArgs& a) {
    bool target = s.view_game_pixels;
    const bool asked_on = a.get("on") != nullptr || a.get("toggle") != nullptr;
    if (asked_on) {
        if (std::string error; !asked_state(a, "on", s.view_game_pixels, target, error)) return CommandResult::fail(error);
    }
    const std::vector<GamePreset> presets = game_view(s).presets();
    std::string chosen = s.view_game_pixels_preset;
    if (const Value* pv = a.get("preset")) {
        if (pv->type() != core::json::Type::String || pv->as_string().empty()) return CommandResult::fail("preset is a name from game.presets");
        const bool known = std::ranges::any_of(presets, [&](const GamePreset& p) { return p.name == pv->as_string(); });
        if (!known) return CommandResult::fail("no preset named " + pv->as_string() + ": game.presets lists them");
        chosen = pv->as_string();
    }
    int zoom = s.view_game_pixels_zoom;
    const bool asked_zoom = a.get("zoom") != nullptr;
    if (asked_zoom) {
        const Value* zv = a.get("zoom");
        if (!zv->is_number() || !std::isfinite(zv->as_double())) return CommandResult::fail("zoom is a whole number from 0 (preset) to 16");
        const double zd = zv->as_double();
        const int zi = core::saturate_cast<int>(std::round(zd));
        if (std::fabs(zd - static_cast<double>(zi)) > 1e-6 || zi < 0 || zi > 16) return CommandResult::fail("zoom is a whole number from 0 (preset) to 16");
        zoom = zi;
    }
    const Scene2DCameraInfo info = scene_2d_camera_info(s);
    if (asked_on && target && !info.has_camera) {
        return CommandResult::fail("the scene has no 2D camera: create one with Entity > Create > 2D > 2D Camera");
    }
    const bool toggled_or_preset = target != s.view_game_pixels || chosen != s.view_game_pixels_preset;
    const int next_zoom = asked_zoom ? zoom : (toggled_or_preset ? 0 : s.view_game_pixels_zoom);
    const bool changed = toggled_or_preset || next_zoom != s.view_game_pixels_zoom;
    s.view_game_pixels = target;
    s.view_game_pixels_preset = chosen;
    s.view_game_pixels_zoom = next_zoom;
    SceneView& sv = scene_view(s);
    std::uint32_t pw = std::max(8u, sv.width()), ph = std::max(8u, sv.height());
    (void)resolve_game_pixels_preset_size(s, pw, ph, pw, ph);
    const double fit = std::min(static_cast<double>(pw) / static_cast<double>(info.ref_w), static_cast<double>(ph) / static_cast<double>(info.ref_h));
    const double base_scale = info.integer_scale && fit >= 1.0 ? std::floor(fit) : fit;
    const double scale = s.view_game_pixels_zoom > 0 ? static_cast<double>(s.view_game_pixels_zoom) : base_scale;
    if (changed) {
        if (game_pixels_active(s) && info.has_camera) {
            if (toggled_or_preset) {
                s.camera.x = info.pixel_snap ? std::round(info.pos[0] * info.ppu) / info.ppu : info.pos[0];
                s.camera.y = info.pixel_snap ? std::round(info.pos[1] * info.ppu) / info.ppu : info.pos[1];
            }
            const float vh = static_cast<float>(std::max(1u, sv.height()));
            s.camera.ortho_size = std::clamp(static_cast<float>(static_cast<double>(vh) * 0.5 / (scale * static_cast<double>(info.ppu))), kOrthoMin, kOrthoMax);
            if (OpenDocument* d = s.active()) d->camera = s.camera;
        }
        s.camera_moved();
        s.touch("tool");
    }
    Array names;
    for (const GamePreset& p : presets) names.emplace_back(p.name);
    Object o;
    o.emplace_back("on", Value(s.view_game_pixels));
    o.emplace_back("active", Value(game_pixels_active(s) && info.has_camera));
    o.emplace_back("preset", Value(s.view_game_pixels_preset));
    o.emplace_back("zoom", Value(static_cast<std::int64_t>(s.view_game_pixels_zoom)));
    o.emplace_back("has_camera", Value(info.has_camera));
    o.emplace_back("reference_width", Value(static_cast<std::int64_t>(info.ref_w)));
    o.emplace_back("reference_height", Value(static_cast<std::int64_t>(info.ref_h)));
    o.emplace_back("pixels_per_unit", num(info.ppu));
    o.emplace_back("preset_width", Value(static_cast<std::int64_t>(pw)));
    o.emplace_back("preset_height", Value(static_cast<std::int64_t>(ph)));
    o.emplace_back("scale", num(scale));
    o.emplace_back("presets", Value(std::move(names)));
    return CommandResult::success(Value(std::move(o)));
}

bool parse_view_axis(std::string_view name, ViewAxis& out) noexcept {
    if (name == "front") { out = ViewAxis::Front; return true; }
    if (name == "back") { out = ViewAxis::Back; return true; }
    if (name == "right") { out = ViewAxis::Right; return true; }
    if (name == "left") { out = ViewAxis::Left; return true; }
    if (name == "top") { out = ViewAxis::Top; return true; }
    if (name == "bottom") { out = ViewAxis::Bottom; return true; }
    return false;
}

CommandResult view_projection(Session& s, const CommandArgs& a) {
    if (s.camera.mode_2d) {
        if (a.get("orthographic") == nullptr && a.get("mode") == nullptr && !a.flag("toggle"))
            return CommandResult::success(camera_value(s.camera));
        return CommandResult::fail(std::string(kFlatViewRefusal));
    }
    bool target = s.camera.orthographic != a.flag("toggle");
    if (const Value* v = a.get("orthographic"); v != nullptr && v->type() == core::json::Type::Bool) {
        target = v->as_bool();
    } else if (const std::string mode = a.str("mode"); !mode.empty()) {
        if (mode == "orthographic" || mode == "ortho" || mode == "iso") target = true;
        else if (mode == "perspective" || mode == "persp") target = false;
        else if (mode == "toggle") target = !s.camera.orthographic;
        else return CommandResult::fail("mode must be perspective, orthographic or toggle");
    }
    if (target != s.camera.orthographic) {
        set_camera_orthographic(s.camera, target);
        s.camera_moved();
    }
    return CommandResult::success(camera_value(s.camera));
}

CommandResult view_axis(Session& s, const CommandArgs& a) {
    if (s.camera.mode_2d) return CommandResult::fail(std::string(kFlatViewRefusal));
    const std::string name = a.str("axis");
    ViewAxis axis = ViewAxis::Free;
    if (!parse_view_axis(name, axis)) return CommandResult::fail("axis must be front, back, right, left, top or bottom");
    if (const Value* v = a.get("orthographic"); v != nullptr && v->type() == core::json::Type::Bool) {
        set_camera_orthographic(s.camera, v->as_bool());
    }
    set_camera_axis(s.camera, axis, false);
    s.camera_moved();
    return CommandResult::success(camera_value(s.camera));
}

CommandResult view_axis_ortho(Session& s, ViewAxis axis) {
    if (s.camera.mode_2d) return CommandResult::fail(std::string(kFlatViewRefusal));
    set_camera_axis(s.camera, axis, true);
    s.camera_moved();
    return CommandResult::success(camera_value(s.camera));
}

CommandResult view_front(Session& s, const CommandArgs&) { return view_axis_ortho(s, ViewAxis::Front); }
CommandResult view_back(Session& s, const CommandArgs&) { return view_axis_ortho(s, ViewAxis::Back); }
CommandResult view_right(Session& s, const CommandArgs&) { return view_axis_ortho(s, ViewAxis::Right); }
CommandResult view_left(Session& s, const CommandArgs&) { return view_axis_ortho(s, ViewAxis::Left); }
CommandResult view_top(Session& s, const CommandArgs&) { return view_axis_ortho(s, ViewAxis::Top); }
CommandResult view_bottom(Session& s, const CommandArgs&) { return view_axis_ortho(s, ViewAxis::Bottom); }

Value preview_value(const SceneView& v) {
    const ClipPreview& p = v.preview();
    Array clips;
    for (const auto& [name, seconds] : p.clips) clips.emplace_back(obj({{"name", Value(name)}, {"duration", num(seconds)}}));
    return obj({{"entity", Value(p.entity.valid() ? p.entity.str() : std::string())}, {"model", Value(p.model)}, {"clip", Value(p.clip)}, {"clips", Value(std::move(clips))},
                {"time", num(p.time)}, {"duration", num(p.duration)}, {"playing", Value(p.playing)}, {"loop", Value(p.loop)}, {"speed", num(p.speed)}});
}

scene::LocalId entity_arg(Session& s, const CommandArgs& a) { const std::string id = a.str("id"); return id.empty() ? s.primary() : scene::LocalId::parse(id); }

// The command again, of the same entity, once the models it asked about are read.
CommandResult when_read(Session& s, const CommandArgs& a, scene::LocalId id) {
    CommandArgs again = a;
    again.params.set("id", Value(id.str()));
    return run_when(s, a.command, again, [](Session& to) { return !scene_view(to).reads_models(); });
}

CommandResult preview_clip(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    if (s.playing()) return CommandResult::fail("the clip preview is for editing: stop play mode");
    const scene::LocalId id = entity_arg(s, a);
    const std::string clip = a.str("clip");
    std::string error;
    if (!id.valid()) return CommandResult::fail("select an entity or pass id");
    if (v.preview().entity != id || (!clip.empty() && clip != v.preview().clip)) if (!v.start_preview(id, clip, error)) return v.reads_models() ? when_read(s, a, id) : CommandResult::fail(error);
    if (const Value* t = a.get("time")) { if (!t->is_number()) return CommandResult::fail("time is seconds"); v.set_preview_time(static_cast<float>(t->as_double())); }
    if (const Value* l = a.get("loop")) v.set_preview_loop(l->type() == core::json::Type::Bool && l->as_bool());
    if (const Value* sp = a.get("speed")) { if (!sp->is_number()) return CommandResult::fail("speed is a number"); v.set_preview_speed(static_cast<float>(sp->as_double())); }
    if (const Value* pl = a.get("play")) v.set_preview_playing(pl->type() == core::json::Type::Bool && pl->as_bool());
    s.touch("preview");
    return CommandResult::success(preview_value(v));
}

CommandResult preview_step(Session& s, const CommandArgs& a) {
    SceneView& v = scene_view(s);
    if (!v.preview().entity.valid()) return CommandResult::fail("no clip preview: preview.clip starts one");
    const Value* sec = a.get("seconds");
    if (sec == nullptr || !sec->is_number()) return CommandResult::fail("seconds is the step");
    const bool was = v.preview().playing;
    v.set_preview_playing(true);
    (void)v.advance_preview(static_cast<float>(sec->as_double()));
    if (!was) v.set_preview_playing(false);
    s.touch("preview");
    return CommandResult::success(preview_value(v));
}

CommandResult preview_stop(Session& s, const CommandArgs&) { scene_view(s).stop_preview(); s.touch("preview"); return CommandResult::success(preview_value(scene_view(s))); }

CommandResult preview_pose(Session& s, const CommandArgs&) {
    std::vector<std::pair<std::string, std::array<float, 3>>> bones;
    std::string error;
    SceneView& v = scene_view(s);
    if (!v.preview_pose(bones, error)) return CommandResult::fail(error);
    Array out;
    for (const auto& [name, p] : bones) out.emplace_back(obj({{"name", Value(name)}, {"position", Value(Array{num(p[0]), num(p[1]), num(p[2])})}}));
    Value r = preview_value(v);
    r.set("bones", Value(std::move(out)));
    return CommandResult::success(std::move(r));
}

CommandResult preview_shapes(Session& s, const CommandArgs& a) {
    std::string model, error;
    std::vector<std::pair<std::string, float>> clips;
    std::vector<ShapePreview> targets;
    const scene::LocalId id = entity_arg(s, a);
    if (!scene_view(s).model_clips(id, model, clips, error, &targets)) return scene_view(s).reads_models() ? when_read(s, a, id) : CommandResult::fail(error);
    Array list;
    for (const auto& [name, initial, thresholds] : targets) {
        Array frames;
        for (float t : thresholds) frames.push_back(num(t));
        list.emplace_back(obj({{"name", Value(name)}, {"initial", num(initial)}, {"thresholds", Value(std::move(frames))}}));
    }
    return CommandResult::success(obj({{"model", Value(model)}, {"shapes", Value(std::move(list))}}));
}

CommandResult shape_set(Session& s, const CommandArgs& a) {
    const auto id = entity_arg(s, a);
    const auto name = a.str("name");
    const auto* doc = s.active();
    const auto* node = doc ? doc->doc->find(id) : nullptr;
    if (!node || name.empty() || s.playing()) return CommandResult::fail("select an entity and name a shape in edit mode");
    const auto it = node->components.find("BlendShapes");
    const auto* old = it == node->components.end() ? nullptr : it->second.find("weights");
    Array weights;
    if (old) for (const Value& v : old->as_array()) {
        const auto* key = v.find("name");
        if (!key || key->as_string() != name) weights.push_back(v);
    }
    if (const auto* weight = a.get("weight")) {
        if (!weight->is_number() || !std::isfinite(weight->as_double())) return CommandResult::fail("weight must be a number");
        weights.emplace_back(obj({{"name", Value(name)}, {"weight", *weight}}));
    }
    if (it == node->components.end()) {
        if (weights.empty()) return CommandResult::success();
        return s.run("component.add", obj({{"id", Value(id.str())}, {"type", Value("BlendShapes")}, {"value", obj({{"weights", Value(std::move(weights))}})}}));
    }
    return s.run("property.set", obj({{"id", Value(id.str())}, {"type", Value("BlendShapes")}, {"field", Value("weights")}, {"value", Value(std::move(weights))}, {"merge", Value(a.flag("merge"))}}));
}

constexpr CommandParam kShape[] = {{"id", "string", "the entity (default: the primary)", false}, {"name", "string", "channel name", true},
    {"weight", "number", "override, omit to clear", false}, {"merge", "bool", "continue the same slider drag", false}};

CommandResult preview_clips(Session& s, const CommandArgs& a) {
    std::string model, error;
    std::vector<std::pair<std::string, float>> clips;
    const scene::LocalId id = entity_arg(s, a);
    if (!scene_view(s).model_clips(id, model, clips, error)) return scene_view(s).reads_models() ? when_read(s, a, id) : CommandResult::fail(error);
    Array list;
    for (const auto& [name, seconds] : clips) list.emplace_back(obj({{"name", Value(name)}, {"duration", num(seconds)}}));
    return CommandResult::success(obj({{"model", Value(model)}, {"clips", Value(std::move(list))}}));
}

constexpr CommandParam kNoParams[] = {{"", "", "", false}};
constexpr CommandParam kPreview[] = {{"id", "string", "the entity (default: the primary)", false}, {"clip", "string", "the clip by name (default: the current, or the first)", false},
    {"time", "number", "seconds into the clip", false}, {"play", "bool", "plays or pauses", false}, {"loop", "bool", "loops at the end (true)", false}, {"speed", "number", "playback rate (1)", false}};
constexpr CommandParam kPreviewStep[] = {{"seconds", "number", "how far the preview moves, at its speed, looping or stopping at the end", true}};
constexpr CommandParam kPreviewEntity[] = {{"id", "string", "the entity (default: the primary)", false}};
constexpr CommandParam kPick[] = {{"x", "number", "pixel column in the viewport's target, from the left", true}, {"y", "number", "pixel row, from the top", true},
    {"rect_width", "number", "a marquee's width in pixels (1)", false}, {"rect_height", "number", "a marquee's height in pixels (1)", false},
    {"mode", "string", "replace (a click), add (shift), toggle (command) or none (only report)", false},
    {"through", "bool", "also report `under`: every entity on the ray through the pixel as far as the ground, nearest first, at most 16 (in the window `opening` instead while a chunk's document is read)", false},
    {"width", "number", "the viewport's target width in pixels (the panel's, else 1280)", false}, {"height", "number", "the target height in pixels (the panel's, else 720)", false}};
constexpr CommandParam kRender[] = {{"width", "number", "target width in pixels (the panel's, else 1280)", false}, {"height", "number", "target height in pixels", false},
    {"frames", "number", "frames rendered back to back, the camera turning 0.0015 rad a frame (1)", false}, {"out", "string", "a PNG of the frame, relative to the project", false}};
constexpr CommandParam kCulling[] = {{"stage", "string", "the cull stage: cpu or gpu, or auto to follow the project's again", false},
    {"freeze", "bool", "true keeps the culls and LOD picks of the camera where it stands now while it moves on; false follows it again", false},
    {"draw_count", "string", "the GPU stage's draw runs: on or off, or auto to follow the project's again", false},
    {"occlusion", "string", "occlusion culling: auto, on or off, or project to follow the project's again", false},
    {"occlusion_shadows", "string", "the shadow views' occlusion test: auto, on or off, or project to follow the project's again", false},
    {"occlusion_depth_normals", "string", "the depth-normals prepass's occlusion lists: auto, on or off, or project to follow the project's again", false},
    {"portals", "string", "cells and portals: on or off, or project to follow the project's again", false}};
constexpr CommandParam kCamera[] = {{"x", "number", "", false}, {"y", "number", "", false}, {"z", "number", "", false}, {"yaw", "number", "radians about world up", false},
    {"pitch", "number", "radians, -pi/2 to pi/2", false}, {"fov", "number", "vertical degrees", false}, {"focus", "number", "metres to the orbit pivot in front", false},
    {"orthographic", "bool", "orthographic projection when true, perspective when false", false}, {"ortho_size", "number", "orthographic half-height in metres (0.05 to 5000)", false}};
constexpr CommandParam kProjection[] = {{"mode", "string", "perspective, orthographic or toggle", false}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false},
    {"orthographic", "bool", "set orthographic directly when present", false}};
constexpr CommandParam kView2D[] = {{"on", "bool", "true turns the flat 2D view on, false restores the earlier 3D view", false}, {"toggle", "bool", "true flips the 2D view; a call that sets nothing only reads", false}};
constexpr CommandParam kGamePixels[] = {{"on", "bool", "true draws the Scene view at the 2D camera's reference resolution scaled by whole numbers with parallax following that camera", false}, {"toggle", "bool", "true flips Game Pixels; a call that sets nothing only reads", false}, {"preset", "string", "resolution preset name from the Game tab's list (game.presets)", false}, {"zoom", "number", "whole-number enlargement while Game Pixels is on (0 for the preset fit, 1 to 16)", false}};
constexpr CommandParam kAxis[] = {{"axis", "string", "front, back, right, left, top or bottom", true},
    {"orthographic", "bool", "set orthographic when present, else keep the current projection", false}};
constexpr CommandParam kExposure[] = {{"mode", "string", "scene (the scene's frame camera), fixed or auto", false}, {"ev100", "number", "the EV100 of mode fixed (15)", false},
    {"post", "string", "scene (the frame camera's), on or off", false}, {"width", "number", "target width in pixels (the panel's, else 1280)", false}, {"height", "number", "target height in pixels", false}};
constexpr CommandParam kFocus[] = {{"distance", "number", "metres from the selection's centre (fitted to its bounds when absent)", false}};
constexpr CommandParam kOrbit[] = {{"yaw", "number", "radians about world up through the pivot", false}, {"pitch", "number", "radians", false}};
constexpr CommandParam kFrameTime[] = {{"show", "bool", "the display on or off", false}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false}};
constexpr CommandParam kAnimate[] = {{"on", "bool", "the clock runs or stands at 0", false}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false}};
constexpr CommandParam kLight[] = {{"light", "string", "game (the scene's own lights, ambient and reflections) or neutral", false}, {"toggle", "bool", "true turns the state over; a call that sets nothing only reads", false},
                                   {"turn", "number", "degrees the neutral light is turned around the up axis, counter-clockwise from above (0)", false},
                                   {"height", "number", "degrees its key light stands over the horizon, -90 to 90 (50); the fill goes along", false}};
constexpr CommandParam kClock[] = {{"time", "number", "the seconds the view stands at, or goes on from while Animate is on: 0 to 86400; without it the command answers the clock", false}};
constexpr CommandParam kViewScale[] = {{"scale", "string", "auto, or 100, 75 or 50 percent of the view's pixels; without it the command answers what is set and drawn", false}};
constexpr CommandParam kFlySpeed[] = {{"speed", "number", "metres per second, 0.1 to 1000; stays until it is set again", false}, {"fit", "bool", "back to the speed that fits the open scene", false}};
constexpr CommandParam kFly[] = {{"forward", "number", "metres along the view", false}, {"right", "number", "metres to the right", false}, {"up", "number", "metres along world up", false},
    {"yaw", "number", "radians the view turns", false}, {"pitch", "number", "radians the view tilts", false}};
}  // namespace

CommandResult pick_gizmo_beside(Session& s, float width, float height, float x, float y, CommandResult miss) {
    const float scale = scene_view(s).scale();
    if (!(width*scale >= 8 && width*scale <= 8192 && height*scale >= 8 && height*scale <= 8192))
        return CommandResult::fail("Use a view between 8 and 8192 pixels on each side.");
    PickArgs p;
    p.width = static_cast<std::uint64_t>(width*scale);
    p.height = static_cast<std::uint64_t>(height*scale);
    p.x = std::min(p.width-1, static_cast<std::uint64_t>(x*scale));
    p.y = std::min(p.height-1, static_cast<std::uint64_t>(y*scale));
    p.mode = "none";
    return pick_beside(s, p, std::move(miss));
}

JAGE_EDITOR_COMMAND("preview.clip", "Preview Clip", "Animation", "", "plays a model or sprite clip in the viewport without play mode: choose, scrub, play, pause, loop; never writes the scene", kPreview, &preview_clip, true, true, false, None);
JAGE_EDITOR_COMMAND("preview.step", "Step Clip Preview", "Animation", "", "moves the clip preview by seconds", kPreviewStep, &preview_step, true, true, false, None);
JAGE_EDITOR_COMMAND("preview.stop", "Stop Clip Preview", "Animation", "", "ends the clip preview: the model shows its rest pose again", kNoParams, &preview_stop, true, false, false, None);
JAGE_EDITOR_COMMAND("preview.pose", "Clip Preview Pose", "Animation", "", "the previewed pose: each bone's model-space position at the preview time", kNoParams, &preview_pose, true, false, false, None);
JAGE_EDITOR_COMMAND("preview.shapes", "Model Shapes", "Animation", "", "the named channels, default weights and frame thresholds on the selection and its children", kPreviewEntity, &preview_shapes, true, true, false, None);
JAGE_EDITOR_COMMAND("anim.shape.set", "Set Shape Weight", "Animation", "", "changes or clears a named shape override on an entity", kShape, &shape_set, true, true, true, None);
JAGE_EDITOR_COMMAND("preview.clips", "Model Clips", "Animation", "", "the model or sprite clips an entity draws, with their durations (the inspector's list)", kPreviewEntity, &preview_clips, true, true, false, None);
JAGE_EDITOR_COMMAND("viewport.pick", "Pick in Viewport", "View", "", "selects what the viewport draws at a pixel or inside a marquee (light, camera and empty markers first, then the id pass)", kPick, &viewport_pick, true, true, false, None);
JAGE_EDITOR_COMMAND("viewport.render", "Render Viewport", "View", "", "renders the viewport offscreen through the engine's renderer: frame times, the id pass's draws and an optional PNG", kRender, &viewport_render, true, false, false, None);
JAGE_EDITOR_COMMAND("viewport.culling", "Viewport Culling", "View", "", "the viewport's cull stage, draw runs, occlusion culling, cells and portals and frozen culling (the camera moves, its culls stay), with the instance store's, occlusion's and the portal walk's counters of the frame", kCulling, &viewport_culling, true, false, false, None);
JAGE_EDITOR_COMMAND("viewport.shadow_levels", "Viewport Shadow Levels", "View", "", "the sun's shadow levels of the viewport's frame: each level's centre, radius, texel, tile, atlas share and record, the records and the texel by distance from the camera", kNoParams, &viewport_shadow_levels, true, false, false, None);
JAGE_EDITOR_COMMAND("view.exposure", "Exposure", "View", "", "sets or reads the exposure and post-processing choice of the viewport and reports what the frame was rendered at", kExposure, &view_exposure, true, false, false, None);
JAGE_EDITOR_COMMAND("view.camera", "Camera", "View", "", "sets or reads the viewport camera of the active scene", kCamera, &view_camera, true, false, false, None);
JAGE_EDITOR_COMMAND("view.focus", "Frame Selected", "View", "F", "frames the selection: the camera keeps its angles and moves to fit its bounds, or to `distance` from their centre", kFocus, &view_focus, true, true, false, None);
JAGE_EDITOR_COMMAND("view.orbit", "Orbit Camera", "View", "", "turns the camera about the pivot `focus` metres in front of it (Alt and a left drag)", kOrbit, &view_orbit, true, false, false, None);
JAGE_EDITOR_COMMAND("view.frame_time", "Frame Time", "View", "", "shows in a corner of the Scene view what its last frame took on the GPU and the CPU, the frames a second while it draws and the scale of its scene; answers the same numbers", kFrameTime, &view_frame_time, true, false, false, None);
JAGE_EDITOR_COMMAND("view.animate", "Animate Scene View", "View", "", "lets the Scene view's clock run while editing: water, waterfalls, wind, particles and materials that read the time move; off, the view stands at time 0 and draws only on a change", kAnimate, &view_animate, true, false, false, None);
JAGE_EDITOR_COMMAND("view.light", "Neutral Light", "View", "", "the light of the Scene view's lit draw modes: the scene's own, or a key and fill light of its own for working, which `turn` and `height` move; sky, effects (view.effects) and brightness (view.brightness) stay as they are set; kept per project and user, never in the scene", kLight, &view_light, true, false, false, None);
JAGE_EDITOR_COMMAND("view.clock", "Scene View Clock", "View", "", "sets or reads the time the Scene view draws at while editing, with what the last frame took; the particles play the last 10 seconds up to a set time", kClock, &view_clock, true, false, false, None);
JAGE_EDITOR_COMMAND("view.scale", "Render Scale", "View", "", "the share of its pixels the Scene view's scene draws at: auto keeps it within 3840 x 2160 pixels and goes lower while frames stay over 33 ms; the outline, the grid, gizmos and picking stay at the view's size", kViewScale, &view_scale, true, false, false, None);
JAGE_EDITOR_COMMAND("view.fly_speed", "Fly Speed", "View", "", "sets or reads the fly camera's speed in metres per second (the wheel while the right button is held; Shift uses the fast multiplier in Preferences, three by default)", kFlySpeed, &view_fly_speed, true, false, false, None);
JAGE_EDITOR_COMMAND("view.fly", "Fly Camera", "View", "", "moves the camera in its own frame and turns it (the right button with W A S D Q E)", kFly, &view_fly, true, false, false, None);
JAGE_EDITOR_COMMAND("view.projection", "Toggle Perspective / Orthographic", "View", "Numpad5", "toggles the scene view between perspective and orthographic projection, keeping the framing at the orbit pivot", kProjection, &view_projection, true, false, false, None);
JAGE_EDITOR_COMMAND("view.2d", "2D View", "View", "", "switches the scene view between a flat orthographic XY view (with Rect tool, sky and ground grid off) and the earlier 3D view restored to the bit", kView2D, &view_2d, true, false, false, None);
JAGE_EDITOR_COMMAND("view.game_pixels", "Game Pixels", "View", "", "draws the Scene view at the 2D camera's reference resolution enlarged by whole numbers using the Game tab's resolution presets, with Parallax2D layers following that camera", kGamePixels, &view_game_pixels, true, false, false, None);
JAGE_EDITOR_COMMAND("view.axis", "Align Camera to Axis", "View", "", "orients the scene view onto front, back, right, left, top or bottom around the orbit pivot", kAxis, &view_axis, true, false, false, None);
JAGE_EDITOR_COMMAND("view.front", "Front View", "View", "Numpad1", "aligns the scene view to the orthographic front (+Z toward -Z) plane", kNoParams, &view_front, true, false, false, None);
JAGE_EDITOR_COMMAND("view.back", "Back View", "View", "Ctrl+Numpad1", "aligns the scene view to the orthographic back (-Z toward +Z) plane", kNoParams, &view_back, true, false, false, None);
JAGE_EDITOR_COMMAND("view.right", "Right View", "View", "Numpad3", "aligns the scene view to the orthographic right (+X toward -X) plane", kNoParams, &view_right, true, false, false, None);
JAGE_EDITOR_COMMAND("view.left", "Left View", "View", "Ctrl+Numpad3", "aligns the scene view to the orthographic left (-X toward +X) plane", kNoParams, &view_left, true, false, false, None);
JAGE_EDITOR_COMMAND("view.top", "Top View", "View", "Numpad7", "aligns the scene view to the orthographic top (+Y looking down) plane", kNoParams, &view_top, true, false, false, None);
JAGE_EDITOR_COMMAND("view.bottom", "Bottom View", "View", "Ctrl+Numpad7", "aligns the scene view to the orthographic bottom (-Y looking up) plane", kNoParams, &view_bottom, true, false, false, None);

}  // namespace jage::editor
