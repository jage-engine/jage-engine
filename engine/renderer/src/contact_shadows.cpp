// source: w3c2026, own, manual 15 "Contact shadows"

#include "jage/renderer/contact_shadows.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
const char* const kShader = "contact_shadows.slang";
constexpr float kTemporalBlend = 0.2f;
constexpr float kDepthTolerance = 0.03f;
constexpr float kEdgeFadeMargin = 0.05f;
constexpr float kPi = 3.14159265f;
constexpr std::uint32_t kStillSamples = 16;  // a still run's samples, one per phase
constexpr float kPhaseTable[16] = {0.0f, 0.5f, 0.25f, 0.75f, 0.125f, 0.625f, 0.375f, 0.875f, 0.0625f, 0.5625f, 0.3125f, 0.8125f, 0.1875f, 0.6875f, 0.4375f, 0.9375f};

void put4(float (&dst)[4], float x, float y, float z, float w) noexcept { dst[0] = x; dst[1] = y; dst[2] = z; dst[3] = w; }

bool contact_shadow_formats_render(const r::Device& device) {
    const std::uint32_t usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    return device.supports_format(r::Format::RG16Float, usage) && device.supports_format(kContactShadowStillFormat, usage) &&
           device.supports_format(kContactShadowLocalStillFormat, usage);
}

// the temporal pass of the main light or the local lights, with the still sum as a second target or without it
Renderer::PostProgram* temporal_program(Renderer& renderer, Renderer::PostProgram*& slot, bool main, bool still, std::string& err) {
    if (slot != nullptr) return slot;
    if (main) slot = still ? renderer.fullscreen_program_pair(kShader, "fsTemporalMain", r::Format::RG16Float, kContactShadowStillFormat, err)
                           : renderer.fullscreen_program(kShader, "fsTemporalMainShown", r::Format::RG16Float, 1, Renderer::Blend::None, err);
    else slot = still ? renderer.fullscreen_program_pair(kShader, "fsTemporalLocal", r::Format::RGBA8Unorm, kContactShadowLocalStillFormat, err)
                      : renderer.fullscreen_program(kShader, "fsTemporalLocalShown", r::Format::RGBA8Unorm, 1, Renderer::Blend::None, err);
    return slot;
}

void destroy_pair(r::Device& device, r::TextureHandle (&tex)[2], r::ResourceState (&state)[2]) {
    for (r::TextureHandle& t : tex) {
        if (t.valid()) device.destroy(t);
        t = r::TextureHandle{};
    }
    state[0] = state[1] = r::ResourceState::Undefined;
}

void create_pair(r::Device& device, r::TextureHandle (&tex)[2], r::ResourceState (&state)[2], std::uint32_t width, std::uint32_t height, r::Format format, const char* name) {
    for (r::TextureHandle& t : tex) {
        r::TextureDesc td;
        td.width = width; td.height = height;
        td.format = format;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = name;
        t = device.create_texture(td);
    }
    state[0] = state[1] = r::ResourceState::Undefined;
}
}  // namespace

bool parse_contact_shadows_tier(std::string_view name, ContactShadowsTier& out) noexcept {
    if (name == "off") out = ContactShadowsTier::Off;
    else if (name == "medium") out = ContactShadowsTier::Medium;
    else if (name == "high") out = ContactShadowsTier::High;
    else return false;
    return true;
}

std::string_view contact_shadows_tier_name(ContactShadowsTier tier) noexcept {
    switch (tier) {
        case ContactShadowsTier::Off: return "off";
        case ContactShadowsTier::Medium: return "medium";
        case ContactShadowsTier::High: return "high";
    }
    return "off";
}

std::uint32_t contact_shadows_steps(ContactShadowsTier tier) noexcept {
    switch (tier) {
        case ContactShadowsTier::Medium: return 8u;
        case ContactShadowsTier::High: return 12u;
        case ContactShadowsTier::Off: return 0u;
    }
    return 0u;
}

std::uint32_t contact_shadows_max_local_lights(ContactShadowsTier tier) noexcept {
    return tier == ContactShadowsTier::High ? kContactShadowMaxLocalLights : 0u;
}

struct ContactShadows::Programs {
    Renderer::PostProgram* march_main = nullptr;
    Renderer::PostProgram* march_local = nullptr;
    Renderer::PostProgram* temporal[2][2] = {};  // [main, local][without, with the still sum]
};

ContactShadows::ContactShadows(r::Device& device) : device_(device), programs_(std::make_unique<Programs>()) {}
ContactShadows::~ContactShadows() { release(); }

void ContactShadows::reset_history() noexcept {
    history_valid_ = false;
    local_history_valid_ = false;
    converged_ = false;
    history_phase_ = 0;
    still_count_ = 0;
    still_history_ = 0;
    still_shown_ = 0.0f;
    cycle_sum_ = false;
    last_phase_ = 0;
    prev_local_count_ = 0;
    prev_local_lights_.fill(kNoContactShadow);
}

void ContactShadows::release_local() {
    for (r::TextureHandle& t : local_tex_) {
        if (t.valid()) device_.destroy(t);
        t = r::TextureHandle{};
    }
    local_state_[0] = local_state_[1] = r::ResourceState::Undefined;
    destroy_pair(device_, still_local_tex_, still_local_state_);
    if (secondary_local_.valid()) { device_.destroy(secondary_local_); secondary_local_ = r::TextureHandle{}; }
    secondary_local_state_ = r::ResourceState::Undefined;
    local_history_valid_ = false;
}

void ContactShadows::release() {
    for (r::TextureHandle& t : main_tex_) {
        if (t.valid()) device_.destroy(t);
        t = r::TextureHandle{};
    }
    main_state_[0] = main_state_[1] = r::ResourceState::Undefined;
    destroy_pair(device_, still_tex_, still_state_);
    if (secondary_main_.valid()) { device_.destroy(secondary_main_); secondary_main_ = r::TextureHandle{}; }
    secondary_main_state_ = r::ResourceState::Undefined;
    release_local();
    tex_width_ = tex_height_ = 0;
    sec_width_ = sec_height_ = 0;
    reset_history();
}

void ContactShadows::ensure_textures(std::uint32_t width, std::uint32_t height, bool need_local, bool history, bool still) {
    if (!history) {
        if (sec_width_ != width || sec_height_ != height || !secondary_main_.valid()) {
            if (secondary_main_.valid()) device_.destroy(secondary_main_);
            if (secondary_local_.valid()) { device_.destroy(secondary_local_); secondary_local_ = r::TextureHandle{}; }
            r::TextureDesc td;
            td.width = width; td.height = height;
            td.format = r::Format::RG16Float;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.name = "contact-shadows-secondary-main";
            secondary_main_ = device_.create_texture(td);
            secondary_main_state_ = r::ResourceState::Undefined;
            secondary_local_state_ = r::ResourceState::Undefined;
            sec_width_ = width; sec_height_ = height;
        }
        if (need_local && !secondary_local_.valid()) {
            r::TextureDesc td;
            td.width = width; td.height = height;
            td.format = r::Format::RGBA8Unorm;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.name = "contact-shadows-secondary-local";
            secondary_local_ = device_.create_texture(td);
            secondary_local_state_ = r::ResourceState::Undefined;
        }
        return;
    }
    if (tex_width_ != width || tex_height_ != height || !main_tex_[0].valid()) {
        for (r::TextureHandle& t : main_tex_) {
            if (t.valid()) device_.destroy(t);
            r::TextureDesc td;
            td.width = width; td.height = height;
            td.format = r::Format::RG16Float;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.name = "contact-shadows-main";
            t = device_.create_texture(td);
        }
        main_state_[0] = main_state_[1] = r::ResourceState::Undefined;
        for (r::TextureHandle& t : local_tex_) { if (t.valid()) device_.destroy(t); t = r::TextureHandle{}; }
        local_state_[0] = local_state_[1] = r::ResourceState::Undefined;
        destroy_pair(device_, still_tex_, still_state_);
        destroy_pair(device_, still_local_tex_, still_local_state_);
        tex_width_ = width; tex_height_ = height;
        reset_history();
    }
    if (need_local && !local_tex_[0].valid()) {
        for (r::TextureHandle& t : local_tex_) {
            r::TextureDesc td;
            td.width = width; td.height = height;
            td.format = r::Format::RGBA8Unorm;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.name = "contact-shadows-local";
            t = device_.create_texture(td);
        }
        local_state_[0] = local_state_[1] = r::ResourceState::Undefined;
        local_history_valid_ = false;
    } else if (!need_local && local_tex_[0].valid()) {
        for (r::TextureHandle& t : local_tex_) { if (t.valid()) device_.destroy(t); t = r::TextureHandle{}; }
        local_state_[0] = local_state_[1] = r::ResourceState::Undefined;
        local_history_valid_ = false;
    }
    if (!still) {
        if (still_tex_[0].valid()) history_valid_ = local_history_valid_ = false;
        destroy_pair(device_, still_tex_, still_state_);
        destroy_pair(device_, still_local_tex_, still_local_state_);
        return;
    }
    if (!still_tex_[0].valid()) {
        create_pair(device_, still_tex_, still_state_, width, height, kContactShadowStillFormat, "contact-shadows-still");
        history_valid_ = false;
    }
    if (need_local && local_tex_[0].valid() && !still_local_tex_[0].valid()) {
        create_pair(device_, still_local_tex_, still_local_state_, width, height, kContactShadowLocalStillFormat, "contact-shadows-still-local");
        local_history_valid_ = false;
    } else if (!need_local) {
        destroy_pair(device_, still_local_tex_, still_local_state_);
    }
}

void ContactShadows::prepare(Renderer& renderer, const RenderSettings& settings, std::span<const ExtractedLight> lights, std::uint32_t main_light,
                             const Mat4& view, const Mat4& projection, const Mat4& prev_view_projection, const Mat4& raster_projection,
                             const Mat4& prev_raster_view_projection, const ExtractedCamera& camera, std::uint64_t world_id, std::uint32_t frame_index, bool history, bool capturing, bool content_changed, bool advance) {
    camera_block_ = ContactShadowCameraBlock{};
    active_ = false;
    tier_ = ContactShadowsTier::Off;
    local_count_ = 0;
    if (capturing || !settings.shadows || settings.contact_shadows == ContactShadowsTier::Off || settings.width == 0 || settings.height == 0 ||
        !contact_shadow_formats_render(device_)) {
        if (!capturing && history && advance && main_tex_[0].valid()) release();
        return;
    }
    const bool has_main = main_light > 0u && main_light <= lights.size() && lights[main_light - 1u].light.kind == LightKind::Directional &&
                          lights[main_light - 1u].light.intensity > 0.0f && lights[main_light - 1u].light.shadows;
    const schema::Vec3 cam_pos = camera.world.transform_point({0.0f, 0.0f, 0.0f});
    const Mat4 vp = projection * view;
    const Frustum frustum = Frustum::from(vp);

    // Select up to four brightest visible shadow-casting local lights in High tier.
    struct ScoredLight { std::uint32_t index; float score; };
    std::vector<ScoredLight> candidates;
    const std::uint32_t max_locals = contact_shadows_max_local_lights(settings.contact_shadows);
    if (max_locals > 0u) {
        const std::size_t limit = std::min<std::size_t>(lights.size(), 1024u);
        for (std::size_t i = 0; i < limit; ++i) {
            const ExtractedLight& l = lights[i];
            if (l.light.kind == LightKind::Directional || !l.light.shadows) continue;
            if (l.light.intensity <= 0.0f || l.light.range <= 0.0f) continue;
            if (!frustum.contains_sphere(l.position, l.light.range)) continue;
            const float dx = l.position.x - cam_pos.x, dy = l.position.y - cam_pos.y, dz = l.position.z - cam_pos.z;
            const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            const float lum = 0.2126f * l.light.color.r + 0.7152f * l.light.color.g + 0.0722f * l.light.color.b;
            const float score = lum * l.light.intensity * l.light.range / std::max(dist, 0.5f);
            candidates.push_back({static_cast<std::uint32_t>(i), score});
        }
        std::stable_sort(candidates.begin(), candidates.end(), [](const ScoredLight& a, const ScoredLight& b) {
            return a.score != b.score ? a.score > b.score : a.index < b.index;
        });
        if (candidates.size() > max_locals) candidates.resize(max_locals);
    }
    if (!has_main && candidates.empty()) return;

    tier_ = settings.contact_shadows;
    local_count_ = static_cast<std::uint32_t>(candidates.size());
    width_ = settings.width;
    height_ = settings.height;
    reference_ = history && !advance;
    is_history_camera_ = history && advance;
    frame_world_ = world_id;
    frame_index_ = frame_index;
    const bool ortho = camera.camera.orthographic;
    temporal_ = settings.contact_shadows_temporal && history && !ortho;

    if (!capturing) {
        std::string prog_err;
        if (programs_->march_main == nullptr) programs_->march_main = renderer.fullscreen_program(kShader, "fsMarchMain", r::Format::RG16Float, 1, Renderer::Blend::None, prog_err);
        const bool filter_main = temporal_ && !renderer.stats().portal_sun_skipped;
        Renderer::PostProgram* temp_main = filter_main ? temporal_program(renderer, programs_->temporal[0][is_history_camera_ ? 1 : 0], true, is_history_camera_, prog_err) : nullptr;
        if (local_count_ > 0u && programs_->march_local == nullptr) programs_->march_local = renderer.fullscreen_program(kShader, "fsMarchLocal", r::Format::RGBA8Unorm, 1, Renderer::Blend::None, prog_err);
        Renderer::PostProgram* temp_local = local_count_ > 0u && temporal_ ? temporal_program(renderer, programs_->temporal[1][is_history_camera_ ? 1 : 0], false, is_history_camera_, prog_err) : nullptr;
        bool ready = programs_->march_main != nullptr && renderer.program_ready_off_frame(*programs_->march_main);
        if (filter_main) ready = (temp_main != nullptr && renderer.program_ready_off_frame(*temp_main)) && ready;
        if (local_count_ > 0u) ready = (programs_->march_local != nullptr && renderer.program_ready_off_frame(*programs_->march_local)) && ready;
        if (local_count_ > 0u && temporal_) ready = (temp_local != nullptr && renderer.program_ready_off_frame(*temp_local)) && ready;
        if (!ready) return;
    }

    // a reference frame allocates and resizes no persistent texture: it reads them as they stand
    ensure_textures(width_, height_, local_count_ > 0u, is_history_camera_, temporal_);
    const r::TextureHandle dst_main = is_history_camera_ ? main_tex_[write_slot_] : secondary_main_;
    const r::TextureHandle dst_local = local_count_ > 0u ? (is_history_camera_ ? local_tex_[write_slot_] : secondary_local_) : r::TextureHandle{};
    if (!dst_main.valid()) return;

    if (reference_) {
        // the frame it draws again read the history its write slot now holds, with these parameters
        use_history_ = temporal_ && last_use_history_ && history_valid_ && history_frame_ == frame_index && history_world_ == world_id && history_camera_ == camera.entity &&
                       main_tex_[0].valid() && tex_width_ == width_ && tex_height_ == height_;
    } else {
        use_history_ = temporal_ && history_valid_ && history_frame_ + 1u == frame_index && history_world_ == world_id && history_camera_ == camera.entity;
        if (temporal_ && !use_history_) { history_phase_ = 0; still_count_ = 0; }
    }

    // Build near-plane frame and current/previous clip projection rows for camera-relative positions.
    params_ = ContactShadowParameters{};
    Mat4 turn = view;
    turn.at(0, 3) = turn.at(1, 3) = turn.at(2, 3) = 0.0f;
    const float n = camera.camera.near_plane, f = camera.camera.far_plane;
    schema::Vec3 corner, across, down;
    const Mat4& raster = raster_projection;  // the prepass was drawn with this frame's jitter
    if (ortho) {
        corner = {(-1.0f - raster.at(0, 3)) / raster.at(0, 0), (1.0f - raster.at(1, 3)) / raster.at(1, 1), 0.0f};
        across = {2.0f / raster.at(0, 0), 0.0f, 0.0f};
        down = {0.0f, -2.0f / raster.at(1, 1), 0.0f};
    } else {
        corner = {n * (raster.at(0, 2) - 1.0f) / raster.at(0, 0), n * (raster.at(1, 2) + 1.0f) / raster.at(1, 1), -n};
        across = {2.0f * n / raster.at(0, 0), 0.0f, 0.0f};
        down = {0.0f, -2.0f * n / raster.at(1, 1), 0.0f};
    }
    auto to_world = [&turn](float (&dst)[4], const schema::Vec3& v) {
        for (int j = 0; j < 3; ++j) dst[j] = turn.at(0, j) * v.x + turn.at(1, j) * v.y + turn.at(2, j) * v.z;
        dst[3] = 0.0f;
    };
    to_world(params_.top_left, corner);
    to_world(params_.x_extent, across);
    to_world(params_.y_extent, down);
    to_world(params_.z_extent, {0.0f, 0.0f, -f});

    const Mat4 to_cur = raster * turn;
    for (int c = 0; c < 4; ++c) {
        params_.cur_row0[c] = to_cur.at(0, c);
        params_.cur_row1[c] = to_cur.at(1, c);
        params_.cur_row3[c] = to_cur.at(3, c);
    }
    put4(params_.view_forward, -turn.at(2, 0), -turn.at(2, 1), -turn.at(2, 2), n);

    camera_moved_ = false;
    if (use_history_) {
        for (int r = 0; r < 4 && !camera_moved_; ++r)
            for (int c = 0; c < 4; ++c)
                if (vp.at(r, c) != prev_view_projection.at(r, c)) { camera_moved_ = true; break; }
    }
    if (use_history_ && !ortho) {
        const Mat4 inv = view.inverse_rigid();
        const Mat4 to_prev = prev_raster_view_projection * Mat4::translation(inv.at(0, 3), inv.at(1, 3), inv.at(2, 3));
        for (int c = 0; c < 4; ++c) {
            params_.prev_row0[c] = to_prev.at(0, c);
            params_.prev_row1[c] = to_prev.at(1, c);
            params_.prev_row3[c] = to_prev.at(3, c);
        }
    }
    put4(params_.proj, 1.0f / n, 1.0f / f, ortho ? 1.0f : 0.0f, f);
    put4(params_.source, static_cast<float>(width_), static_cast<float>(height_), 1.0f / static_cast<float>(width_), 1.0f / static_cast<float>(height_));
    put4(params_.march, std::clamp(settings.contact_shadow_length, 0.02f, 2.0f), std::clamp(settings.contact_shadow_thickness, 0.005f, 0.5f),
         static_cast<float>(contact_shadows_steps(tier_)), kEdgeFadeMargin);
    if (has_main) {
        const schema::Vec3 d = normalize(lights[main_light - 1u].direction);
        put4(params_.main_dir, -d.x, -d.y, -d.z, 1.0f);
    } else {
        put4(params_.main_dir, 0.0f, 1.0f, 0.0f, 0.0f);
    }
    params_.local_info[0] = local_count_;
    for (std::uint32_t s = 0; s < local_count_; ++s) {
        const std::uint32_t idx = candidates[s].index;
        const ExtractedLight& l = lights[idx];
        put4(params_.local_pos[s], l.position.x - cam_pos.x, l.position.y - cam_pos.y, l.position.z - cam_pos.z, l.light.range);
        if (l.light.kind == LightKind::Spot) {
            const schema::Vec3 d = normalize(l.direction);
            put4(params_.local_dir[s], d.x, d.y, d.z, std::cos(l.light.spot_angle * kPi / 360.0f));
        } else {
            put4(params_.local_dir[s], 0.0f, -1.0f, 0.0f, -2.0f);
        }
        camera_block_.lights[s] = idx;
    }
    bool lights_changed = !use_history_ || local_count_ != prev_local_count_ || std::memcmp(params_.main_dir, prev_main_dir_, sizeof prev_main_dir_) != 0;
    for (std::uint32_t s = 0; !lights_changed && s < local_count_; ++s) {
        if (camera_block_.lights[s] != prev_local_lights_[s] ||
            std::memcmp(params_.local_pos[s], prev_local_pos_[s], sizeof prev_local_pos_[s]) != 0 ||
            std::memcmp(params_.local_dir[s], prev_local_dir_[s], sizeof prev_local_dir_[s]) != 0) {
            lights_changed = true;
        }
    }
    const bool settings_changed = tier_ != prev_tier_ || std::memcmp(params_.march, prev_march_, sizeof prev_march_) != 0;
    const bool moving = camera_moved_ || lights_changed || settings_changed || content_changed;
    // a still run sums its own 16 samples, one per phase, so its hold depends on the scene alone, not on when it came to rest
    std::uint32_t sample = 0;
    bool sampled = false;
    if (is_history_camera_) {
        if (!use_history_) {
            history_phase_ = 0;
            still_count_ = 1;
            still_history_ = 0;
            still_shown_ = 0.0f;
            sampled = true;
        } else if (moving) {
            still_count_ = 0;
        } else if (still_count_ < kStillSamples) {
            sample = still_count_++;
            sampled = true;
            if (sample == 0u) {
                still_history_ = history_phase_;
                still_shown_ = 1.0f;
            }
        }
    }
    converged_ = use_history_ && !moving && !sampled && still_count_ >= kStillSamples;
    const bool fresh = !use_history_;
    const std::uint32_t phase = reference_ ? last_phase_ : history_phase_;
    if (is_history_camera_) last_phase_ = phase;
    const float jitter_phase = temporal_ ? kPhaseTable[phase & 15u] : 0.0f;
    const float history_mode = fresh ? 0.0f : (moving ? 1.0f : (converged_ ? 3.0f : 2.0f));
    const float blend = (fresh || moving) ? kTemporalBlend : (converged_ ? 0.0f : static_cast<float>(sample + 1u));
    // a still frame fades the shown shadow from the moving history into the still mean, reaching it at the run's last sample
    float fade = 1.0f;
    if (is_history_camera_ && sampled && !fresh) {
        const float frames = static_cast<float>(still_history_), k = static_cast<float>(sample);
        // the moving history keeps the weight of its frames against the run's samples, and is gone by the run's last sample
        const float shown = sample + 1u >= kStillSamples ? 0.0f : std::min((15.0f - k) / 16.0f, frames / (frames + k + 1.0f));
        fade = still_shown_ > 0.0f ? 1.0f - shown / still_shown_ : 1.0f;
        still_shown_ = shown;
    }
    // moving frames keep a blend of their own 16-phase cycle in the still targets, which becomes the history on its last frame
    const std::uint32_t cycle_frame = phase & 15u;
    const bool cycle = moving && !fresh;
    params_.still[0] = fade;
    params_.still[1] = static_cast<float>(cycle_frame);
    params_.still[2] = cycle && cycle_sum_ && cycle_frame != 0u ? 1.0f : 0.0f;
    params_.still[3] = 0.0f;
    put4(params_.temporal, blend, kDepthTolerance, history_mode, jitter_phase);
    if (reference_ && use_history_) {
        std::memcpy(params_.temporal, last_temporal_, sizeof last_temporal_);
        std::memcpy(params_.still, last_still_, sizeof last_still_);
        converged_ = last_converged_;
    } else if (is_history_camera_) {
        std::memcpy(last_temporal_, params_.temporal, sizeof last_temporal_);
        std::memcpy(last_still_, params_.still, sizeof last_still_);
        cycle_sum_ = cycle;
        last_use_history_ = use_history_;
        last_converged_ = converged_;
    }
    camera_block_.header[0] = device_.bindless_index(dst_main);
    camera_block_.header[1] = dst_local.valid() ? device_.bindless_index(dst_local) : kNoContactShadow;
    camera_block_.header[2] = renderer.sampler_index(false, false);
    camera_block_.header[3] = local_count_;
    if (is_history_camera_) history_camera_ = camera.entity;
    active_ = true;
}

void ContactShadows::ask_shaders(Renderer& renderer) const {
    for (const char* entry : {"fsMarchMain", "fsTemporalMain", "fsTemporalMainShown", "fsMarchLocal", "fsTemporalLocal", "fsTemporalLocalShown"}) (void)renderer.ask_fullscreen(kShader, entry);
}

void ContactShadows::census_pipelines(Renderer& renderer, const RenderSettings& settings) {
    if (settings.contact_shadows != ContactShadowsTier::Off && contact_shadow_formats_render(device_)) {
        std::string err;
        (void)renderer.fullscreen_program(kShader, "fsMarchMain", r::Format::RG16Float, 1, Renderer::Blend::None, err);
        for (int still = 0; still < 2; ++still) (void)temporal_program(renderer, programs_->temporal[0][still], true, still != 0, err);
        if (settings.contact_shadows == ContactShadowsTier::High) {
            (void)renderer.fullscreen_program(kShader, "fsMarchLocal", r::Format::RGBA8Unorm, 1, Renderer::Blend::None, err);
            for (int still = 0; still < 2; ++still) (void)temporal_program(renderer, programs_->temporal[1][still], false, still != 0, err);
        }
    }
}

void ContactShadows::census(Renderer& renderer, const RenderSettings& settings) {
    ask_shaders(renderer);
    renderer.flush_census_shaders();
    census_pipelines(renderer, settings);
}

void ContactShadows::record(Renderer& renderer, rg::Graph& graph, rg::TextureId prepass_depth, rg::TextureId prepass_normals, std::vector<rg::ResourceUse>& reads) {
    if (!active_) return;
    JAGE_PROFILE_ZONE("renderer.contact_shadows", "renderer");
    std::string error;
    if (programs_->march_main == nullptr) programs_->march_main = renderer.fullscreen_program(kShader, "fsMarchMain", r::Format::RG16Float, 1, Renderer::Blend::None, error);
    Renderer::PostProgram* march_main = programs_->march_main;
    if (march_main == nullptr) { core::emit(core::Severity::Error, "renderer", "contact shadows: " + error); return; }
    // Warm temporal main pipeline on the first active frame so a tier switch compiles zero pipelines after commit.
    const bool main_still = is_history_camera_ && still_tex_[write_slot_].valid();
    const bool depth_only = renderer.stats().portal_sun_skipped;
    Renderer::PostProgram* temp_main = temporal_ && !depth_only ? temporal_program(renderer, programs_->temporal[0][main_still ? 1 : 0], true, main_still, error) : nullptr;
    if (temporal_ && !depth_only && temp_main == nullptr) { core::emit(core::Severity::Error, "renderer", "contact shadows: " + error); return; }

    const std::uint32_t point = renderer.sampler_index(false, false);
    auto make_push = [point](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
        const std::uint32_t q[8] = {idx[0], idx[1], idx[2], idx[3], point, idx[4], 0u, 0u};
        std::memcpy(out, q, sizeof q);
        return sizeof q;
    };

    const rg::BufferId params_id = renderer.frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params_), sizeof params_), "contact-shadow-params");
    // a reference frame reads the slot the frame it draws again read: the one its write slot now names
    const std::uint32_t write = write_slot_, read = reference_ ? write_slot_ : 1u - write_slot_;
    const r::TextureHandle main_dst_handle = is_history_camera_ ? main_tex_[write] : secondary_main_;
    r::ResourceState& main_dst_state = is_history_camera_ ? main_state_[write] : secondary_main_state_;
    const rg::TextureId main_out = graph.import_texture(main_dst_handle, main_dst_state, "contact-shadows-main");
    rg::TextureId prev_main;

    if (temp_main != nullptr) {
        r::TextureDesc td;
        td.width = width_; td.height = height_;
        td.format = r::Format::RG16Float;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = "contact-shadows-main-raw";
        const rg::TextureId raw_main = graph.create_texture(td);
        renderer.add_fullscreen_pass(graph, "contact-shadows-main", march_main, {prepass_depth, prepass_normals}, raw_main, width_, height_, make_push, params_id);
        const rg::TextureId still_out = main_still ? graph.import_texture(still_tex_[write], still_state_[write], "contact-shadows-still") : rg::TextureId{};
        std::vector<rg::TextureId> inputs = {prepass_depth, raw_main, raw_main, raw_main, raw_main};
        rg::TextureId prev_still;
        if (use_history_ && still_tex_[read].valid()) {
            prev_main = graph.import_texture(main_tex_[read], main_state_[read], "contact-shadows-main-prev");
            prev_still = graph.import_texture(still_tex_[read], still_state_[read], "contact-shadows-still-prev");
            inputs = {prepass_depth, raw_main, prev_main, prev_main, prev_still};
        }
        if (main_still) renderer.add_fullscreen_pass_pair(graph, "contact-shadows-main-temporal", temp_main, inputs, main_out, still_out, width_, height_, make_push, params_id);
        else renderer.add_fullscreen_pass(graph, "contact-shadows-main-temporal", temp_main, inputs, main_out, width_, height_, make_push, params_id);
        if (prev_main.valid()) {
            graph.export_resource(prev_main, r::ResourceState::ShaderRead);
            graph.export_resource(prev_still, r::ResourceState::ShaderRead);
            main_state_[read] = still_state_[read] = r::ResourceState::ShaderRead;
        }
        if (main_still) {
            graph.export_resource(still_out, r::ResourceState::ShaderRead);
            still_state_[write] = r::ResourceState::ShaderRead;
        }
    } else if (depth_only) {
        // With main_dir.w zero the entry only packs eye depth for local lookup and reprojection.
        renderer.add_fullscreen_pass(graph, "contact-shadows-local-depth", march_main, {prepass_depth, prepass_normals}, main_out, width_, height_, make_push, params_id);
        if (use_history_) {
            prev_main = graph.import_texture(main_tex_[read], main_state_[read], "contact-shadows-local-depth-prev");
            graph.export_resource(prev_main, r::ResourceState::ShaderRead);
            main_state_[read] = r::ResourceState::ShaderRead;
        }
    } else {
        renderer.add_fullscreen_pass(graph, "contact-shadows-main", march_main, {prepass_depth, prepass_normals}, main_out, width_, height_, make_push, params_id);
    }
    graph.export_resource(main_out, r::ResourceState::ShaderRead);
    main_dst_state = r::ResourceState::ShaderRead;
    reads.push_back(rg::ResourceUse{main_out, rg::Access::ShaderRead});

    if (local_count_ > 0u) {
        if (programs_->march_local == nullptr) programs_->march_local = renderer.fullscreen_program(kShader, "fsMarchLocal", r::Format::RGBA8Unorm, 1, Renderer::Blend::None, error);
        Renderer::PostProgram* march_local = programs_->march_local;
        if (march_local == nullptr) { core::emit(core::Severity::Error, "renderer", "contact shadows: " + error); return; }
        const bool local_still = is_history_camera_ && still_local_tex_[write].valid();
        Renderer::PostProgram* temp_local = temporal_ ? temporal_program(renderer, programs_->temporal[1][local_still ? 1 : 0], false, local_still, error) : nullptr;
        if (temporal_ && temp_local == nullptr) { core::emit(core::Severity::Error, "renderer", "contact shadows: " + error); return; }
        const r::TextureHandle local_dst_handle = is_history_camera_ ? local_tex_[write] : secondary_local_;
        r::ResourceState& local_dst_state = is_history_camera_ ? local_state_[write] : secondary_local_state_;
        const rg::TextureId local_out = graph.import_texture(local_dst_handle, local_dst_state, "contact-shadows-local");
        const bool same_local_set = reference_ ? use_history_ && local_history_valid_ && last_same_local_
                                               : use_history_ && local_history_valid_ && prev_local_count_ == local_count_ && std::equal(camera_block_.lights, camera_block_.lights + local_count_, prev_local_lights_.begin());
        if (is_history_camera_) last_same_local_ = same_local_set;
        if (temp_local != nullptr) {
            r::TextureDesc td;
            td.width = width_; td.height = height_;
            td.format = r::Format::RGBA8Unorm;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.name = "contact-shadows-local-raw";
            const rg::TextureId raw_local = graph.create_texture(td);
            renderer.add_fullscreen_pass(graph, "contact-shadows-local", march_local, {prepass_depth, prepass_normals}, raw_local, width_, height_, make_push, params_id);
            const rg::TextureId still_local_out = local_still ? graph.import_texture(still_local_tex_[write], still_local_state_[write], "contact-shadows-still-local") : rg::TextureId{};
            std::vector<rg::TextureId> inputs = {prepass_depth, raw_local, raw_local, main_out, raw_local};
            rg::TextureId prev_local, prev_still;
            if (same_local_set && prev_main.valid() && still_local_tex_[read].valid()) {
                prev_local = graph.import_texture(local_tex_[read], local_state_[read], "contact-shadows-local-prev");
                prev_still = graph.import_texture(still_local_tex_[read], still_local_state_[read], "contact-shadows-still-local-prev");
                inputs = {prepass_depth, raw_local, prev_local, prev_main, prev_still};
            }
            if (local_still) renderer.add_fullscreen_pass_pair(graph, "contact-shadows-local-temporal", temp_local, inputs, local_out, still_local_out, width_, height_, make_push, params_id);
            else renderer.add_fullscreen_pass(graph, "contact-shadows-local-temporal", temp_local, inputs, local_out, width_, height_, make_push, params_id);
            if (prev_local.valid()) {
                graph.export_resource(prev_local, r::ResourceState::ShaderRead);
                graph.export_resource(prev_still, r::ResourceState::ShaderRead);
                local_state_[read] = still_local_state_[read] = r::ResourceState::ShaderRead;
            }
            if (local_still) {
                graph.export_resource(still_local_out, r::ResourceState::ShaderRead);
                still_local_state_[write] = r::ResourceState::ShaderRead;
            }
        } else {
            renderer.add_fullscreen_pass(graph, "contact-shadows-local", march_local, {prepass_depth, prepass_normals}, local_out, width_, height_, make_push, params_id);
        }
        graph.export_resource(local_out, r::ResourceState::ShaderRead);
        local_dst_state = r::ResourceState::ShaderRead;
        reads.push_back(rg::ResourceUse{local_out, rg::Access::ShaderRead});
    }

    if (is_history_camera_) {
        write_slot_ = read;
        history_valid_ = temporal_;
        local_history_valid_ = temporal_ && local_count_ > 0u;
        history_frame_ = frame_index_;
        history_world_ = frame_world_;
        prev_local_count_ = local_count_;
        for (std::uint32_t s = 0; s < kContactShadowMaxLocalLights; ++s) prev_local_lights_[s] = camera_block_.lights[s];
        std::memcpy(prev_main_dir_, params_.main_dir, sizeof prev_main_dir_);
        std::memcpy(prev_local_pos_, params_.local_pos, sizeof prev_local_pos_);
        std::memcpy(prev_local_dir_, params_.local_dir, sizeof prev_local_dir_);
        std::memcpy(prev_march_, params_.march, sizeof prev_march_);
        prev_tier_ = tier_;
        if (temporal_) ++history_phase_;
    }
}
}  // namespace jage::renderer
