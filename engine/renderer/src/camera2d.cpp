// source: own, manual 15 "Pixel cameras"
#include "jage/renderer/renderer.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"

namespace jage::renderer {
namespace {
float density(const scene::Camera2D& grid) noexcept {
    return std::isfinite(grid.pixels_per_unit) ? std::clamp(grid.pixels_per_unit, 0.01f, 65536.0f) : 16.0f;
}

float snap(float coord, float ppu, float phase) noexcept {
    return static_cast<float>((std::round(static_cast<double>(coord) * static_cast<double>(ppu) - static_cast<double>(phase)) + static_cast<double>(phase)) / static_cast<double>(ppu));
}

void snap_eye(const scene::Camera2D& grid, Mat4& world) noexcept {
    if (!grid.pixel_snap) return;
    world.m[12] = snap(world.m[12], density(grid), 0);
    world.m[13] = snap(world.m[13], density(grid), 0);
}
}  // namespace

bool fit_camera_2d(const scene::Camera2D& grid, std::uint32_t width, std::uint32_t height, Camera& camera, Mat4& world) noexcept {
    const PixelRect box = camera_pixel_rect(camera, width, height);
    if (!box.width || !box.height) return false;
    const auto w = std::clamp(grid.reference_width, 1u, 16384u), h = std::clamp(grid.reference_height, 1u, 16384u);
    const double fit = std::min(static_cast<double>(box.width) / w, static_cast<double>(box.height) / h);
    const double scale = grid.integer_scale && fit >= 1 ? std::floor(fit) : fit;
    const auto rw = std::max(1u, core::saturate_cast<std::uint32_t>(std::round(w * scale)));
    const auto rh = std::max(1u, core::saturate_cast<std::uint32_t>(std::round(h * scale)));
    const float fw = static_cast<float>(width), fh = static_cast<float>(height);
    camera.viewport = {static_cast<float>(box.x + (box.width - rw) / 2) / fw, static_cast<float>(box.y + (box.height - rh) / 2) / fh,
                       static_cast<float>(rw) / fw, static_cast<float>(rh) / fh};
    camera.orthographic = true;
    camera.aspect = static_cast<float>(w) / static_cast<float>(h);
    camera.ortho_size = static_cast<float>(h) * 0.5f / density(grid);
    camera.msaa = 1;
    camera.dithering = false;
    camera.post_processing = false;
    snap_eye(grid, world);
    return true;
}

void apply_view_2d(ecs::World& world, ExtractedCamera& camera, const ViewOverride& view) noexcept {
    apply_view(camera, view);
    if (!view.active) return;
    if (const auto* grid = world.get_read<scene::Camera2D>(ecs::Entity::from_id(camera.entity))) snap_eye(*grid, camera.world);
}

schema::Vec2 sprite_position_2d(const scene::Camera2D& grid, const scene::Parallax2D& layer, schema::Vec2 eye, schema::Vec2 corner) noexcept {
    const auto axis = [&](float p, float c, float factor, float origin, std::uint32_t extent) {
        const float shift = (c - origin) * (1 - factor);
        const float v = std::isfinite(shift) ? p + shift : p;
        if (!grid.pixel_snap) return v;
        const float phase = std::clamp(extent, 1u, 16384u) % 2 == 0 ? 0.0f : 0.5f;
        return snap(v, density(grid), phase);
    };
    return {axis(corner.x, eye.x, layer.factor.x, layer.origin.x, grid.reference_width),
            axis(corner.y, eye.y, layer.factor.y, layer.origin.y, grid.reference_height)};
}

void Renderer::fit_views_2d(ecs::World& world, const RenderSettings& settings) {
    grids_2d_.clear();
    for (ExtractedCamera& view : extractor_.cameras) {
        const auto* grid = world.get_read<scene::Camera2D>(ecs::Entity::from_id(view.entity));
        if (grid == nullptr) continue;
        auto w = settings.width, h = settings.height;
        if (view.camera.target_texture.id != 0) {
            const auto it = render_textures_.find(view.camera.target_texture.id);
            if (it == render_textures_.end()) continue;
            w = it->second.width; h = it->second.height;
        }
        if (!fit_camera_2d(*grid, w, h, view.camera, view.world)) continue;
        grids_2d_.emplace(view.entity, *grid);
        if (camera_.entity == view.entity) camera_ = view;
    }
}

void Renderer::gather_sprites_2d(ecs::World& world) {
    poses_2d_.clear();
    if (grids_2d_.empty()) return;
    JAGE_PROFILE_ZONE("sprite-layers-2d", "renderer");
    for (std::uint32_t i = 0; i < extracted_.size(); ++i) {
        const auto& sprite = extracted_[i];
        if (!sprite.sprite_entry) continue;
        scene::Parallax2D layer;
        auto e = sprite.entity;
        for (std::size_t depth = 0; e.valid() && depth < 100000; ++depth, e = ecs::parent_of(world, e)) {
            if (const auto* p = world.get_read<scene::Parallax2D>(e)) { layer = *p; break; }
        }
        poses_2d_.push_back({i, {sprite.world.m[12], sprite.world.m[13]}, layer});
        presented_index_.push_back(i);
    }
    place_sprites_2d(true);
}

void Renderer::place_sprites_2d(bool initial) {
    const std::uint64_t cam_id = camera_.entity != 0 ? camera_.entity : parallax_camera_2d_;
    if (poses_2d_.empty() || (!initial && pose_camera_2d_ == cam_id)) return;
    JAGE_PROFILE_ZONE("sprite-placement-2d", "renderer");
    pose_camera_2d_ = cam_id;
    const auto view = grids_2d_.find(cam_id);
    schema::Vec2 eye{camera_.world.m[12] + render_origin_.x, camera_.world.m[13] + render_origin_.y};
    if (camera_.entity == 0 && parallax_camera_2d_ != 0) {
        for (const ExtractedCamera& ec : extractor_.cameras) {
            if (ec.entity == parallax_camera_2d_) {
                eye = {ec.world.m[12] + render_origin_.x, ec.world.m[13] + render_origin_.y};
                break;
            }
        }
    }
    for (const auto& pose : poses_2d_) {
        auto& sprite = extracted_[pose.index];
        auto position = pose.corner;
        if (view != grids_2d_.end()) {
            const auto xy = sprite_position_2d(view->second, pose.layer, eye, {position.x + render_origin_.x, position.y + render_origin_.y});
            position = {xy.x - render_origin_.x, xy.y - render_origin_.y};
        }
        sprite.world.m[12] = position.x;
        sprite.world.m[13] = position.y;
        if (!initial) {
            const auto slot = slot_of_[pose.index];
            store_put(slot, store_record(sprite, nullptr, store_box_[slot].mesh));
        }
    }
    if (!initial) store_written_all_ = true;
}
}  // namespace jage::renderer
