// source: own, manual 15 "Camera math"
#include "jage/core/saturate.hpp"
#include "jage/core/detmath.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/runtime_texture.hpp"

#include <algorithm>
#include <cmath>

#include "jage/renderer/extract.hpp"
#include "jage/renderer/camera_fade.hpp"

using jage::renderer::CameraFade;
JAGE_COMPONENT_IMPL(CameraFade, 1) {
    b.doc("near-camera dissolve on a renderer whose material enables _UserValueFade");
    JAGE_FIELD(height).min(0).doc("metres along world up from the renderer origin, zero for a point");
    JAGE_FIELD(hidden).min(0).doc("invisible within this many metres of the vertical segment");
    JAGE_FIELD(visible).min(0).doc("fully visible at this distance");
}

namespace jage::renderer {

void camera_fades(ecs::World& world, schema::Vec3 eye, std::span<ExtractedInstance> instances,
                  std::span<const std::uint32_t> indices, std::vector<std::uint32_t>& changed) {
    for (const auto i : indices) {
        if (i >= instances.size()) continue;
        auto& item = instances[i];
        if (item.sprite_entry || !item.entity.valid()) continue;
        const auto* fade = world.get_read<CameraFade>(item.entity);
        if (!fade || !(fade->visible > fade->hidden && fade->hidden >= 0)) continue;
        const auto* pos = item.world.m + 12;
        const float y = eye.y - pos[1];
        const float distance = scene::length({eye.x - pos[0], y - std::clamp(y, 0.0f, std::max(0.0f, fade->height)), eye.z - pos[2]});
        if (!(distance < fade->visible)) continue;
        const float t = std::clamp((distance - fade->hidden) / (fade->visible - fade->hidden), 0.0f, 1.0f);
        const auto share = static_cast<std::uint32_t>(255 * t * t * (3 - 2 * t) + 0.5f);
        item.user_value = (item.user_value & 0x7fffff00u) | 0x80000000u | share;
        changed.push_back(i);
    }
}

void apply_view(ExtractedCamera& camera, const ViewOverride& view) noexcept {
    if (!view.active) return;
    camera.valid = true;
    camera.world = Mat4::rotation(view.rotation);
    if (view.roll != 0) camera.world = camera.world * Mat4::rotation(quat_from_euler_degrees(0, 0, view.roll));
    camera.world.m[12] = static_cast<float>(view.position.x);
    camera.world.m[13] = static_cast<float>(view.position.y);
    camera.world.m[14] = static_cast<float>(view.position.z);
    camera.camera.fov = view.fov;
    camera.camera.near_plane = view.near_plane;
    camera.camera.far_plane = view.far_plane;
}

// source: own, manual 15 "Depth of field"
float blended_focus(const ViewOverride& view, float volume) noexcept {
    if (!view.active || !(view.focus_distance > 0) || !(view.focus_weight > 0)) return volume;
    if (view.focus_weight >= 1) return view.focus_distance;
    return 1 / (view.focus_weight / view.focus_distance + (1 - view.focus_weight) / std::max(volume, 0.001f));
}

std::uint32_t letterbox_height(const ViewOverride& view, std::uint32_t width, std::uint32_t height) noexcept {
    if (!(view.aspect > 0) || !(view.letterbox > 0) || !width || height < 3) return 0;
    const double gap = static_cast<double>(height) - static_cast<double>(width) / static_cast<double>(view.aspect);
    if (gap <= 0) return 0;
    return std::min((height - 1) / 2, core::saturate_cast<std::uint32_t>(std::round(gap * 0.5 * static_cast<double>(std::min(1.0f, view.letterbox)))));
}

PixelRect camera_pixel_rect(const Camera& camera, std::uint32_t width, std::uint32_t height) noexcept {
    const float x0 = std::clamp(camera.viewport.x, 0.0f, 1.0f), y0 = std::clamp(camera.viewport.y, 0.0f, 1.0f);
    const float x1 = std::clamp(camera.viewport.x + camera.viewport.z, 0.0f, 1.0f), y1 = std::clamp(camera.viewport.y + camera.viewport.w, 0.0f, 1.0f);
    PixelRect r;
    r.x = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(x0 * static_cast<float>(width))));
    r.y = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(y0 * static_cast<float>(height))));
    const auto right = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(x1 * static_cast<float>(width)))), bottom = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(y1 * static_cast<float>(height))));
    r.width = right > r.x ? right - r.x : 0;
    r.height = bottom > r.y ? bottom - r.y : 0;
    return r;
}

float camera_aspect(const Camera& camera, std::uint32_t width, std::uint32_t height) noexcept {
    if (camera.aspect > 0) return camera.aspect;
    const PixelRect r = camera_pixel_rect(camera, width, height);
    if (r.width == 0 || r.height == 0) return static_cast<float>(std::max(1u, width)) / static_cast<float>(std::max(1u, height));
    return static_cast<float>(r.width) / static_cast<float>(r.height);
}

Mat4 camera_view(const Mat4& camera_world) noexcept { return camera_world.inverse_rigid(); }

Mat4 camera_projection(const Camera& c, float aspect) noexcept {
    if (c.orthographic) return Mat4::orthographic(c.ortho_size * aspect, c.ortho_size, c.near_plane, c.far_plane);
    Mat4 m = Mat4::perspective(c.fov * 3.14159265f / 180, aspect, c.near_plane, c.far_plane);
    m.m[8] = c.lens_offset.x;
    m.m[9] = c.lens_offset.y;
    return m;
}

schema::Vec3 world_to_viewport_point(const Camera& camera, const Mat4& camera_world, float aspect, const schema::Vec3& world) noexcept {
    const schema::Vec3 v = camera_view(camera_world).transform_point(world);
    const schema::Vec4 clip = camera_projection(camera, aspect).transform({v.x, v.y, v.z, 1});
    const float w = std::fabs(clip.w) > 1e-20f ? clip.w : 1e-20f;
    return {(clip.x / w + 1) * 0.5f, (1 - clip.y / w) * 0.5f, -v.z};
}

schema::Vec3 viewport_to_world_point(const Camera& camera, const Mat4& camera_world, float aspect, const schema::Vec3& viewport) noexcept {
    const float nx = viewport.x * 2 - 1, ny = 1 - viewport.y * 2, d = viewport.z;
    const float half_h = camera.orthographic ? camera.ortho_size : d * static_cast<float>(core::detmath::tan(static_cast<double>(camera.fov * 3.14159265f / 360)));
    const float ox = camera.orthographic ? 0.0f : camera.lens_offset.x, oy = camera.orthographic ? 0.0f : camera.lens_offset.y;
    const schema::Vec3 view_point{(nx + ox) * half_h * aspect, (ny + oy) * half_h, -d};
    return camera_view(camera_world).inverse().transform_point(view_point);
}

Ray viewport_point_to_ray(const Camera& camera, const Mat4& camera_world, float aspect, const schema::Vec2& viewport) noexcept {
    // rays start on the near plane
    const schema::Vec3 a = viewport_to_world_point(camera, camera_world, aspect, {viewport.x, viewport.y, camera.near_plane});
    const schema::Vec3 b = viewport_to_world_point(camera, camera_world, aspect, {viewport.x, viewport.y, camera.near_plane + 1});
    return Ray{a, normalize({b.x - a.x, b.y - a.y, b.z - a.z})};
}

schema::Vec3 screen_to_viewport_point(const Camera& camera, std::uint32_t width, std::uint32_t height, const schema::Vec3& screen) noexcept {
    const PixelRect r = camera_pixel_rect(camera, width, height);
    const float w = static_cast<float>(std::max(1u, r.width)), h = static_cast<float>(std::max(1u, r.height));
    return {(screen.x - static_cast<float>(r.x)) / w, (screen.y - static_cast<float>(r.y)) / h, screen.z};
}

schema::Vec3 viewport_to_screen_point(const Camera& camera, std::uint32_t width, std::uint32_t height, const schema::Vec3& viewport) noexcept {
    const PixelRect r = camera_pixel_rect(camera, width, height);
    return {static_cast<float>(r.x) + viewport.x * static_cast<float>(r.width), static_cast<float>(r.y) + viewport.y * static_cast<float>(r.height), viewport.z};
}

Ray screen_point_to_ray(const Camera& camera, const Mat4& camera_world, std::uint32_t width, std::uint32_t height, const schema::Vec2& screen) noexcept {
    const schema::Vec3 v = screen_to_viewport_point(camera, width, height, {screen.x, screen.y, 0});
    return viewport_point_to_ray(camera, camera_world, camera_aspect(camera, width, height), {v.x, v.y});
}

schema::Vec3 world_to_screen_point(const Camera& camera, const Mat4& camera_world, std::uint32_t width, std::uint32_t height, const schema::Vec3& world) noexcept {
    return viewport_to_screen_point(camera, width, height, world_to_viewport_point(camera, camera_world, camera_aspect(camera, width, height), world));
}

schema::Vec3 screen_to_world_point(const Camera& camera, const Mat4& camera_world, std::uint32_t width, std::uint32_t height, const schema::Vec3& screen) noexcept {
    return viewport_to_world_point(camera, camera_world, camera_aspect(camera, width, height), screen_to_viewport_point(camera, width, height, screen));
}

bool parse_render_texture_asset(const core::json::Value& v, std::uint32_t& width, std::uint32_t& height, std::string& error, TextureFormat* format) {
    if (v.type() != core::json::Type::Object || v.find("jage-render-texture") == nullptr) { error = "not a render texture asset (no \"jage-render-texture\" key)"; return false; }
    const core::json::Value* w = v.find("width");
    const core::json::Value* h = v.find("height");
    if (w == nullptr || h == nullptr || !w->is_number() || !h->is_number()) { error = "width and height are numbers"; return false; }
    const double wd = w->as_double(), hd = h->as_double();
    if (wd < 1 || hd < 1 || wd > 16384 || hd > 16384 || wd != std::floor(wd) || hd != std::floor(hd)) { error = "width and height are whole numbers from 1 to 16384"; return false; }
    TextureFormat requested = TextureFormat::RGBAFloat;
    if (const auto* f = v.find("format")) {
        const auto it = std::find_if(std::begin(texture_layouts), std::end(texture_layouts), [f](const TextureLayout& layout) {
            return f->type() == core::json::Type::String && f->as_string() == layout.name;
        });
        if (it == std::end(texture_layouts)) { error = "unknown render texture format"; return false; }
        requested = static_cast<TextureFormat>(it - texture_layouts);
    }
    if (format != nullptr) *format = requested;
    width = static_cast<std::uint32_t>(wd);
    height = static_cast<std::uint32_t>(hd);
    return true;
}

std::vector<CameraEntry> cameras_in_render_order(ecs::World& world) {
    std::vector<CameraEntry> out;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Camera>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const Camera> cams = v.get_read<Camera>();
        for (std::uint32_t row = 0; row < v.count; ++row) if (v.enabled(row)) out.push_back(CameraEntry{ents[row], cams[row], Extractor::world_matrix(world, ents[row])});
    }
    std::sort(out.begin(), out.end(), [](const CameraEntry& a, const CameraEntry& b) {
        const bool ta = a.camera.target_texture.id != 0, tb = b.camera.target_texture.id != 0;
        if (ta != tb) return ta;
        if (a.camera.priority != b.camera.priority) return a.camera.priority < b.camera.priority;
        return a.entity.id() < b.entity.id();
    });
    return out;
}

std::size_t screen_cameras(ecs::World& world) {
    std::size_t n = 0;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Camera>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const Camera> cams = v.get_read<Camera>();
        for (std::uint32_t row = 0; row < v.count; ++row) if (v.enabled(row) && cams[row].target_texture.id == 0) ++n;
    }
    return n;
}

std::string no_screen_camera_message(std::string_view where) {
    return std::string(where) + " has no camera that renders to the screen, so the 3D frame stays black: add an entity with a Camera and a Transform (jage edit entity.create, component.add type=Camera; scene.new adds one)";
}

std::string zero_visible_instances_message(std::uint32_t instances) {
    return "frame drew 0 of " + std::to_string(instances) +
           " instances: cameras look down -Z in a right-handed world; check camera position, rotation, clip planes and layers (manual 11)";
}

ecs::Entity main_camera(ecs::World& world) {
    ecs::Entity best{};
    std::int32_t best_priority = 0;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Camera>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const Camera> cams = v.get_read<Camera>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row) || !cams[row].main) continue;
            const bool better = !best.valid() || cams[row].priority > best_priority || (cams[row].priority == best_priority && ents[row].id() < best.id());
            if (better) { best = ents[row]; best_priority = cams[row].priority; }
        }
    }
    return best;
}

}  // namespace jage::renderer
