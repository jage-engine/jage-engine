// source: own, manual 15 "Settings that wait for their pipelines"
#include <algorithm>
#include <array>
#include <deque>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/renderer.hpp"

#include "shader_internal.hpp"

// A change of settings every pipeline is keyed by waits until the worker made what is on screen (manual 15, "Pipelines off the frame").
namespace jage::renderer {

Renderer::KeyedSettings Renderer::KeyedSettings::of(const RenderSettings& s) noexcept {
    return {.msaa = s.msaa, .shadow_filter = s.shadow_filter, .debug_view = s.debug_view, .impostor_march_steps = s.impostor_march_steps, .aa_method = s.aa_method, .upscaler = s.upscaler, .sh_evaluation = s.sh_evaluation, .additional_lights = s.additional_lights,
            .scene_hdr = s.scene_hdr, .reflection_probe_blending = s.reflection_probe_blending, .low_forms = s.low_forms, .impostor_blend = s.impostor_blend, .impostor_parallax = s.impostor_parallax,
            .shadow_straight_edges = s.shadow_straight_edges, .depth_equal = s.depth_equal, .depth_normals_prepass = s.depth_normals_prepass, .prepass_depth = s.prepass_depth};
}

void Renderer::KeyedSettings::apply(RenderSettings& s) const noexcept {
    s.msaa = msaa; s.shadow_filter = shadow_filter; s.debug_view = debug_view; s.aa_method = aa_method; s.upscaler = upscaler; s.sh_evaluation = sh_evaluation; s.additional_lights = additional_lights;
    s.scene_hdr = scene_hdr; s.reflection_probe_blending = reflection_probe_blending; s.low_forms = low_forms; s.impostor_blend = impostor_blend; s.impostor_parallax = impostor_parallax; s.impostor_march_steps = impostor_march_steps;
    s.shadow_straight_edges = shadow_straight_edges;
    s.depth_equal = depth_equal;
    s.depth_normals_prepass = depth_normals_prepass;
    s.prepass_depth = prepass_depth;
}

Renderer::TurnedSettings Renderer::TurnedSettings::of(const RenderSettings& s) noexcept {
    return {.shadows = s.shadows, .sun_visibility = s.sun_visibility, .local_visibility = s.local_visibility, .sky_visibility = s.sky_visibility, .dynamic_gi = s.dynamic_gi,
            .post = s.post, .post_effects = s.post_effects, .auto_exposure = s.auto_exposure, .requires_depth_texture = s.requires_depth_texture, .requires_opaque_texture = s.requires_opaque_texture, .rain_wetness = s.rain_wetness, .water_wet_banks = s.water_wet_banks,
            .terrain = s.terrain, .terrain_sample = s.terrain_sample, .terrain_layers = s.terrain_layers, .terrain_lod = s.terrain_lod, .terrain_stochastic = s.terrain_stochastic, .terrain_relief = s.terrain_relief,
            .gi_bounce = s.gi_bounce, .scene_clipmap = s.scene_clipmap, .reflections = s.reflections, .final_gather = s.final_gather, .shadow_penumbra = s.shadow_penumbra, .skin_scatter = s.skin_scatter, .water_weather_tier = s.water_weather_tier,
            .aa_temporal_quality = s.aa_temporal_quality, .exposure_metering = s.exposure_metering, .reflections_strength = s.reflections_strength, .reflections_roughness = s.reflections_roughness,
            .terrain_relief_distance = s.terrain_relief_distance, .terrain_relief_step = s.terrain_relief_step, .terrain_relief_detail = s.terrain_relief_detail};
}

void Renderer::TurnedSettings::apply(RenderSettings& s) const noexcept {
    s.shadows = shadows; s.sun_visibility = sun_visibility; s.local_visibility = local_visibility; s.sky_visibility = sky_visibility; s.dynamic_gi = dynamic_gi;
    s.post = post; s.post_effects = post_effects; s.auto_exposure = auto_exposure; s.requires_depth_texture = requires_depth_texture; s.requires_opaque_texture = requires_opaque_texture; s.rain_wetness = rain_wetness; s.water_wet_banks = water_wet_banks;
    s.terrain = terrain; s.terrain_sample = terrain_sample; s.terrain_layers = terrain_layers; s.terrain_lod = terrain_lod; s.terrain_stochastic = terrain_stochastic; s.terrain_relief = terrain_relief;
    s.terrain_relief_distance = terrain_relief_distance; s.terrain_relief_step = terrain_relief_step; s.terrain_relief_detail = terrain_relief_detail;
    s.gi_bounce = gi_bounce; s.scene_clipmap = scene_clipmap; s.reflections = reflections; s.final_gather = final_gather; s.shadow_penumbra = shadow_penumbra; s.skin_scatter = skin_scatter; s.water_weather_tier = water_weather_tier;
    s.aa_temporal_quality = aa_temporal_quality; s.exposure_metering = exposure_metering; s.reflections_strength = reflections_strength; s.reflections_roughness = reflections_roughness;
}

namespace {
constexpr std::uint32_t kTurnFrames = 8;  // settings asked or drawn within so many frames belong to a view that draws in turn

void warn_late(std::int64_t wait_ns, std::uint32_t missing) {
    core::emit(core::Severity::Warning, "renderer", "a settings change waited " + std::to_string(wait_ns / 1'000'000) + " ms for its pipelines and draws without " + std::to_string(missing) + " of them until they are made");
}
}  // namespace

Renderer::KeyedSettings Renderer::keyed_settings(const RenderSettings& s) const noexcept {
    KeyedSettings k = KeyedSettings::of(s);
    k.stencil = stencil_active_ || stencil_turn_ != nullptr;
    return k;
}

void Renderer::turn_stencil_on() {
    if (stencil_active_ || stencil_device_refused_ || stencil_turn_ != nullptr) return;
    if (pipeline_maker_ == nullptr || !device_.supports_format(rhi::Format::D32FloatS8, rhi::TextureUsage::DepthStencil)) { enable_stencil_for_editor(); return; }
    stencil_turn_ = std::make_unique<StencilTurn>();
    if (!drawn_settings_) end_stencil_turn();  // no frame before it to keep
}

void Renderer::stencil_turn_unseen() {
    if (stencil_turn_ == nullptr) return;
    end_stencil_turn();
    if (!drawn_settings_) return;
    drawn_settings_->stencil = true;
    if (next_settings_ && next_settings_->keyed == *drawn_settings_) drop_next_settings();
}

void Renderer::swap_stencil_turn() {
    StencilTurn& t = *stencil_turn_;
    pipelines_.swap(t.pipelines);
    pending_pipelines_.swap(t.pending_pipelines);
    skybox_pipelines_.swap(t.skybox);
    pending_skybox_.swap(t.pending_skybox);
    background_pipelines_.swap(t.background);
    pending_background_.swap(t.pending_background);
    if (decal_gpu_ != nullptr) { decal_gpu_->pipelines.swap(decal_gpu_->turn_pipelines); decal_gpu_->pending.swap(decal_gpu_->turn_pending); }
    stencil_active_ = !stencil_active_;
    scene_depth_format_ = stencil_active_ ? rhi::Format::D32FloatS8 : rhi::Format::D32Float;
}

void Renderer::drop_stencil_turn() {
    StencilTurn& t = *stencil_turn_;
    const auto drop = [&](auto& made, auto& pending) {
        for (auto& [k, h] : made) if (h.valid()) device_.destroy(h);
        for (auto& [k, job] : pending) if (job != nullptr) retired_jobs_.push_back(std::move(job));
        made.clear();
        pending.clear();
    };
    drop(t.pipelines, t.pending_pipelines);
    drop(t.skybox, t.pending_skybox);
    drop(t.background, t.pending_background);
    if (decal_gpu_ != nullptr) drop(decal_gpu_->turn_pipelines, decal_gpu_->turn_pending);
    t.mask_draws.clear();
}

void Renderer::end_stencil_turn() {
    swap_stencil_turn();
    drop_stencil_turn();
    stencil_turn_.reset();
    stencil_configured_ = true;
}

bool Renderer::next_settings_done() {
    NextSettings& n = *next_settings_;
    if (n.asked && n.missing == 0) return true;
    if (drawn_settings_ && n.keyed.upscaler != drawn_settings_->upscaler) return false;
    if (platform::monotonic_ns() - n.since < settings_wait_ns_) return false;
    if (!std::exchange(n.late, true)) warn_late(settings_wait_ns_, n.missing);
    return true;
}

void Renderer::drop_next_settings() noexcept {
    next_settings_.reset();
    asks_next_settings_ = false;
}

void Renderer::forget_next_settings() noexcept {
    std::erase_if(other_next_settings_, [](const NextSettings& s) { return s.committer; });
    if (next_settings_ && next_settings_->committer) drop_next_settings();
}

// `want` becomes what the frames ask for, with the time it has waited; what they asked for before steps aside.
void Renderer::turn_to_next_settings(const KeyedSettings& want, const RenderSettings& settings, bool committer) {
    NextSettings next{.keyed = want, .since = platform::monotonic_ns()};
    if (const auto it = std::ranges::find_if(other_next_settings_, [&](const NextSettings& s) { return s.keyed == want; }); it != other_next_settings_.end()) { next = *it; other_next_settings_.erase(it); }
    next.committer = committer;
    next.set_scale(settings);
    if (committer) next.set_turned(settings);
    else next.turned.reset();
    if (drawn_settings_ && want.upscaler != drawn_settings_->upscaler) next.asked = false;
    if (next_settings_) other_next_settings_.push_back(*next_settings_);
    drop_next_settings();
    next_settings_ = next;
}

// The pass a change's hidden frame scales a smaller picture with, into half floats whatever the scene's form: no frame before drew it.
bool Renderer::next_scale_ready(const RenderSettings& next) {
    if (pipeline_maker_ == nullptr || next.render_scale >= 1 || next.upscaler != UpscalerBackend::None ||
        scale_pipeline_ready(next.render_scale_filter, rhi::Format::RGBA16Float) || !programs_off_frame()) {  // made on this thread: there or refused
        scale_since_ = 0;
        return true;
    }
    const std::int64_t now = platform::monotonic_ns();
    if (scale_since_ == 0) {
        scale_since_ = now;
        make_scale_pass_beside(next.render_scale_filter);
    }
    return now - scale_since_ >= settings_wait_ns_;  // one the driver refuses holds no change
}

void Renderer::restart_settings_wait() noexcept {
    scale_since_ = 0;
    if (next_settings_ && next_settings_->committer) next_settings_->since = platform::monotonic_ns();
}

bool Renderer::settings_ready(ecs::World& world, const RenderSettings& next) {
    const KeyedSettings want = keyed_settings(next);
    if (stencil_turn_ != nullptr && pipeline_maker_ != nullptr) return false;  // one after the other
    const bool scale = next_scale_ready(next);
    // without a worker the frame makes them, and without a camera or a frame before nothing is on screen
    if (pipeline_maker_ == nullptr || !drawn_settings_ || (*drawn_settings_ == want && drawn_turned_ == TurnedSettings::of(next)) || (next.view == nullptr && cameras_in_render_order(world).empty())) {
        forget_next_settings();
        return scale;
    }
    if (next_settings_ && next_settings_->keyed == want) {
        next_settings_->set_scale(next);
        next_settings_->set_turned(next);
        return next_settings_done() && scale;
    }
    turn_to_next_settings(want, next, true);
    next_settings_->frame = frame_;
    return false;
}

RenderSettings Renderer::hold_settings(const RenderSettings& settings) {
    const KeyedSettings want = keyed_settings(settings);
    asks_next_settings_ = false;
    if (pipeline_maker_ == nullptr) { next_settings_.reset(); other_next_settings_.clear(); turn_settings_.clear(); }
    if (!drawn_settings_ || pipeline_maker_ == nullptr) drawn_settings_ = want;
    RenderSettings out = settings;
    if (out.sim_base_hz && !out.fixed_frames && out.sim_alpha < 1) out.time_seconds = detail::picture_seconds(out);
    if (settings.reference_offset) {
        // the frame it draws again was drawn with these
        if (next_settings_ && next_settings_->keyed == want) {
            drawn_settings_->apply(out);
            if (out.upscaler != want.upscaler) drawn_scale_.apply(out);
        }
        return out;
    }
    const auto past = [&](const auto& s) { return frame_ - s.frame > kTurnFrames; };
    const auto wanted = [&](const auto& s) { return s.keyed == want; };
    std::erase_if(turn_settings_, past);
    std::erase_if(other_next_settings_, past);
    if (next_settings_ && !next_settings_->committer && past(*next_settings_)) next_settings_.reset();
    if (want.debug_view != 0) drawn_settings_->debug_view = want.debug_view;  // plain surfaces stand for a debug view's programs in the making
    if (!(want == *drawn_settings_)) {
        if (want.upscaler == drawn_settings_->upscaler && std::ranges::any_of(turn_settings_, wanted)) {
            drawn_settings_ = want;
            if (next_settings_ && wanted(*next_settings_)) next_settings_.reset();
        } else {
            if (!next_settings_ || !wanted(*next_settings_)) turn_to_next_settings(want, settings, false);
            else next_settings_->set_scale(settings);
            if (next_settings_done()) {
                drawn_settings_ = want;
                next_settings_.reset();
            } else {
                drawn_settings_->apply(out);
                if (out.upscaler != want.upscaler) drawn_scale_.apply(out);
            }
        }
    } else if (next_settings_ && next_settings_->committer && wanted(*next_settings_) && next_settings_->turned == TurnedSettings::of(settings)) {
        next_settings_.reset();  // the frame of a change that turns no held setting
    }
    drawn_scale_ = FrameScale::of(out);
    drawn_turned_ = TurnedSettings::of(out);
    if (stencil_turn_ != nullptr && drawn_settings_->stencil) end_stencil_turn();
    if (pipeline_maker_ != nullptr) {
        const auto drawn = std::ranges::find_if(turn_settings_, [&](const TurnSettings& t) { return t.keyed == *drawn_settings_; });
        if (drawn != turn_settings_.end()) drawn->frame = frame_;
        else turn_settings_.push_back({*drawn_settings_, frame_});
    }
    asks_next_settings_ = next_settings_ && (next_settings_->committer || wanted(*next_settings_));
    if (asks_next_settings_) { next_settings_->asked = false; next_settings_->missing = 0; next_settings_->frame = frame_; }
    return out;
}

std::uint32_t Renderer::hold_view_samples(const RenderSettings& settings) {
    if (capturing_) return 0;
    const std::uint32_t asked = std::max(1u, camera_.camera.msaa);
    if (view_samples_.size() > 32) std::erase_if(view_samples_, [&](const auto& v) { return frame_ - v.second.frame > 600; });
    ViewSamples& v = view_samples_[secondary_ ? camera_.entity : 0];
    v.frame = frame_;
    if (v.drawn == 0 || pipeline_maker_ == nullptr) v.drawn = asked;
    if (reference_frame_) { camera_.camera.msaa = v.drawn; return 0; }
    if (asked != v.drawn) {
        Camera former = camera_.camera;
        former.msaa = v.drawn;
        if (v.next != asked) { v.next = asked; v.asked = false; v.since = platform::monotonic_ns(); }
        const bool late = platform::monotonic_ns() - v.since >= settings_wait_ns_;
        if (forward_samples(settings, former) == forward_samples(settings, camera_.camera) && !asks_next_settings_) v.drawn = asked;
        else if (!asks_next_settings_ && ((v.asked && v.missing == 0) || late)) {
            if (!v.asked || v.missing != 0) warn_late(settings_wait_ns_, v.missing);
            v.drawn = asked;
        }
    }
    const bool ahead = asks_next_settings_ || asked != v.drawn;
    if (asked == v.drawn) v.next = 0;
    v.asked = false;
    v.missing = 0;
    camera_.camera.msaa = v.drawn;
    return ahead ? asked : 0;
}

std::uint32_t Renderer::screen_samples(const ExtractedCamera& screen) const noexcept {
    const auto held = view_samples_.find(0);
    if (!screen.valid) return Camera{}.msaa;
    return held != view_samples_.end() && held->second.drawn != 0 ? held->second.drawn : screen.camera.msaa;
}

// Every pipeline the view's draws of this frame would bind under the settings asked: made or handed to the worker, without a wait of the frame.
RenderSettings Renderer::next_frame_settings(const RenderSettings& settings) const {
    RenderSettings next = settings;
    if (!asks_next_settings_) return next;
    next_settings_->keyed.apply(next);
    next_settings_->scale.apply(next);
    if (next_settings_->turned) next_settings_->turned->apply(next);
    return next;
}

void Renderer::ask_next_settings(const RenderSettings& settings, const RenderSettings& target, std::uint32_t camera_msaa, std::uint32_t samples, const NextFrame& frame) {
    RenderSettings next = target;
    Camera camera = camera_.camera;
    camera.msaa = camera_msaa;
    if (history() && next.upscaler != UpscalerBackend::None) {
        std::string reason;
        next.upscaler = screen_upscaler(next, camera, reason);
    }
    const std::int64_t wait = exchange_frame_wait(0);
    const std::uint32_t next_samples = forward_samples(next, camera);
    const bool drawn_covered = std::exchange(passes_covered_, covered_inputs(next, next_samples));
    const bool low = low_forms(settings), next_low = low_forms(next), hdr = scene_hdr_active(next), ldr = !hdr;
    const std::uint32_t lit = lit_frame_bits(settings, low), next_lit = lit_frame_bits(next, next_low);
    const bool temporal = temporal_method(next) && (history() || secondary_) && camera.target_texture.id == 0;
    std::uint32_t missing = 0;
    if (temporal && history() && next.upscaler != UpscalerBackend::None) {
        if (!upscaler_ready(next.upscaler)) ++missing;
        else if (next.upscaler == UpscalerBackend::Xess && frame_upscaler_ != UpscalerBackend::Xess && !next_xess_ready(next)) ++missing;
    } else if (temporal && !temporal_ready(next)) ++missing;
    if (history() && settings.upscaler != UpscalerBackend::None && next.upscaler == UpscalerBackend::None) {
        if (temporal && next.aa_sharpness > 0 && !post_programs_ready({"aa_sharpen"})) ++missing;
        if (hdr && next.post && camera.post_processing && next.aa_method == AaMethod::Fxaa && !post_programs_ready({"fxaa"})) ++missing;
        if (next.render_scale < 1 && !scale_pipeline_ready(next.render_scale_filter, hdr ? rhi::Format::RGBA16Float : rhi::Format::RGBA8Srgb)) ++missing;
    }
    const bool depth = frame.depth || frame.wants_depth, skin_next = frame_can_split_skin(next, next_samples);
    const std::uint8_t form = ldr ? kFormColor : temporal || frame.velocity ? kFormMotion : depth ? kFormDepth : kFormColor;
    const bool independent_blend = device_.capabilities().independent_blend;
    const auto variant_of = [&](const Bucket& b, const GpuMaterial& rec, const RenderSettings& s, std::uint32_t lit_frame, bool low_form) {
        const bool fading = (b.variant & kLitLodFade) != 0;
        if (b.program == kImpostorProgram) return impostor_variant(s, rec, fading, low_form);
        if (b.program == kHlodProgram) return hlod_variant(s, rec, fading, low_form);
        return bucket_variant(b.program, rec, lit_frame, s, fading);
    };
    const auto making = [&](const PipelineKey& k) { return forward_program(k) == MaterialPrograms::Making; };
    // what this frame leaves out itself holds nothing back
    std::vector<const Bucket*> shown;
    for (const Bucket& b : buckets_)
        if (!b.undrawn && materials_->record(b.material) != nullptr && forward_made(b, pipeline_key(b, samples, b.form, !frame_scene_hdr_, blended_motion_))) shown.push_back(&b);
    const bool turns = asks_next_settings_ && next_settings_->keyed.stencil && stencil_turn_ != nullptr;
    std::vector<Bucket> mask_draws;
    if (turns) {
        mask_draws = std::move(stencil_turn_->mask_draws);
        for (const Bucket& b : mask_draws) if (materials_->record(b.material) != nullptr) shown.push_back(&b);
        swap_stencil_turn();
    }
    // the settings turn a draw's material as well: the ground without its cells or its relief is another one
    std::deque<Bucket> followers;
    std::vector<std::uint32_t> takes;
    const auto next_of = [&](const Bucket& b) {
        takes.clear();
        for (const ProceduralSource* s : procedural_sources_) s->next_materials(b.material, next, takes);
        std::ranges::sort(takes);
        takes.erase(std::ranges::unique(takes).begin(), takes.end());
        std::erase_if(takes, [&](std::uint32_t m) { return materials_->record(m) == nullptr; });
        return !takes.empty() && (takes.size() > 1 || takes.front() != b.material);
    };
    for (std::size_t i = 0, drawn = shown.size(); i < drawn; ++i) {
        const Bucket& b = *shown[i];
        if (!next_of(b)) continue;
        for (std::size_t k = 0; k < takes.size(); ++k) {
            const Bucket* n = &b;
            if (takes[k] != b.material) n = &followers.emplace_back(follower_bucket(b, *materials_->record(b.material), takes[k], *materials_->record(takes[k]), settings, lit));
            if (k == 0) shown[i] = n;
            else shown.push_back(n);
        }
    }
    const auto ask = [&](const Bucket& b, PipelineKey key) {
        bool waits = making(key);
        if (b.sprite_stencil == 1 || b.sprite_stencil == 2) {
            key.stencil_state = sprite_mask_stencil(b.sprite_stencil == 1 ? 2 : 0);
            waits = making(key) || waits;
        }
        missing += waits ? 1u : 0u;
    };
    const bool equal = cutouts_shade_once(next, next_samples);
    const bool reads_visibility = next_reads_visibility(settings, next, next_samples, missing), decal_buffers = next_decal_technique(next) == DecalTechnique::DBuffer;
    // the water's and the rain's wet forms end with the settings that ask them
    const bool rain = frame_override_.wet.any(), rain_wet = rain && (next.rain_wetness || !settings.rain_wetness), banks_wet = !water_frame_.banks.empty() && next.water_wet_banks;
    const auto dries = [&](const Bucket& b) { return !rain_wet && (!banks_wet || (rain && water_frame_.banks_key != 0 && !meets_bank(b, water_frame_.banks_key))); };
    const bool split = frame.split || !independent_blend || (skin_next && std::ranges::any_of(shown, [&](const Bucket* b) { return bucket_skin_split_eligible(*b); }));
    bool skin = false;
    // the ground's cells as the next settings have them, whatever form a bucket stands in
    const std::uint32_t cells = static_cast<std::uint32_t>(kLitGraphCells), next_cells = terrain_cells(next) ? cells : 0u;
    for (const Bucket* const draw : shown) {
        const Bucket& b = *draw;
        const GpuMaterial* rec = materials_->record(b.material);
        Bucket n = b;
        if (turns && b.sprite_stencil == 0 && b.stands_for == 0xFFFFFFFFu) {
            apply_bucket_stencil(n, n.material);
            if (!mask_draws.empty() && n.stencil_state != 0) n.stencil_state = stencil_outside_sprite_masks(n.stencil_state);
        }
        n.skin_split = false;
        n.variant &= ~static_cast<std::uint32_t>(kLitSkinSplit);
        // the bits the settings turn; the shore field's and the lying snow's are the world's and stay
        const std::uint32_t was = variant_of(b, *rec, settings, lit, low), will = variant_of(b, *rec, next, next_lit, next_low);
        n.variant = without_sun_read(n.variant);
        if (takes_decal_buffers(b.program, b.variant, b.transparent)) n.variant &= ~static_cast<std::uint32_t>(kLitDBuffer);
        n.variant = (n.variant & ~(was & ~will)) | (will & ~was);
        if (decal_buffers && takes_decal_buffers(n.program, n.variant, n.transparent)) n.variant |= kLitDBuffer;
        if (takes_snow(n.program, *rec, n.transparent) && dries(b)) n.variant &= ~wet_bit(n.program);
        if (reads_visibility && !n.outline && takes_sun_read(n.program, n.variant, *rec, n.transparent, n.queue, materials_->depth_normals(n.material))) n.variant |= kLitSunRead;
        if (samples_terrain(n.program)) n.variant = (n.variant & ~cells) | next_cells;
        n.debug_group = stage_group(n.program, n.variant, n.transparent, next, next_samples);
        if (fuller_first_) n.debug_group &= static_cast<StageGroup>(~kLightStages);
        if (skin_next && bucket_skin_split_eligible(n)) { n.skin_split = skin = true; n.variant |= kLitSkinSplit; }
        const bool alone = n.transparent || material_is_after_depth_copy(n.transparent, n.queue) || (!independent_blend && form != kFormColor && bucket_needs_color_only(n));
        const PipelineKey key = pipeline_key(n, next_samples, alone && split && !temporal ? kFormColor : form, ldr, temporal);
        ask(n, key);
        if (equal && equal_programs(key, equal_pass(n, next_samples)) == MaterialPrograms::Making) ++missing;
        // a form its stages lack draws in the colour pass
        if (!independent_blend && key.aux != kFormColor && !pipeline(key).valid()) ask(n, pipeline_key(n, next_samples, kFormColor, ldr, temporal));
        if (b.depth_normals) {
            const DepthNormalsKey dn{n.program, depth_normals_variant(n.program, n.variant), unpack_render_state(n.render_state).cull, prepass_wants_layers_, n.layout, n.flipped, reads_visibility};
            if (!depth_normals_pipeline(dn.program, dn.variant, dn.cull, dn.layers, dn.layout, dn.flipped, dn.plane).valid() && depth_normals_in_making(dn)) ++missing;
        }
    }
    if (skin && !ensure_skin_scatter_gpu(next_samples, false) && skin_scatter_in_making(next_samples)) ++missing;
    for (const Bucket& b : shadow_buckets_) {
        const GpuMaterial* rec = materials_->record(b.material);
        if (rec == nullptr) continue;
        if (next_of(b))
            for (const std::uint32_t m : takes)
                if (m != b.material && !follower_casts(b, *rec, follower_bucket(b, *rec, m, *materials_->record(m), settings, lit), *materials_->record(m), next_cells)) ++missing;
        const bool ground = samples_terrain(b.program);
        if (!ground && b.program != kImpostorProgram) continue;
        const std::uint32_t turned = ground ? (b.variant & cells) ^ next_cells : shadow_program_variant(b.program, *rec, settings, false, low) ^ shadow_program_variant(b.program, *rec, next, false, next_low);
        if (turned != 0 && !stage_shadow_pipeline(b.program, b.variant ^ turned, b.shadow_cull, b.layout, b.flipped).valid() &&
            record_stage_shadow_pending(b.program, b.variant ^ turned, b.shadow_cull, b.layout, b.flipped)) ++missing;
    }
    std::array<std::uint8_t, 2> forms{form, kFormColor};
    const bool image = background_.texture.valid() && !secondary_, lit_clear = !sky_visible_ && !image && fog_lights_this_frame();
    for (std::size_t i = 0; i < (split && form != kFormColor ? 2u : 1u); ++i) {
        if ((sky_visible_ || lit_clear) && (independent_blend || forms[i] != kFormDepth) && !skybox_pipeline(next_samples, forms[i], ldr, lit_clear).valid() && pending_skybox_.contains({next_samples, forms[i], ldr, lit_clear})) ++missing;
        if (background_.texture.valid() && !background_pipeline(next_samples, forms[i], ldr).valid() && pending_background_.contains({next_samples, forms[i], ldr})) ++missing;
    }
    missing += ask_decal_pipelines(next, next_samples);
    // the low tier draws the physical sky from its map
    const bool next_sky_map = sky_seen_gpu_.kind == kSkyPhysical && (next.water_weather_tier == WaterWeatherTier::Auto ? next_low : next.water_weather_tier == WaterWeatherTier::Low);
    if (next_sky_map && sky_map_program_ != nullptr && !program_ready_off_frame(*sky_map_program_)) ++missing;
    if (hdr && !frame_scene_hdr_) {
        if (next.post && camera.post_processing && !post_programs_ready({"lut", "uber"})) ++missing;
        if (next.auto_exposure && camera.exposure_mode == ExposureMode::Auto && !exposure_pipelines_ready(next)) ++missing;
    }
    if (ldr && next.post && camera.post_processing && next.aa_method == AaMethod::Fxaa && post_programs_.contains("fxaa_ldr") && !post_programs_ready({"fxaa_ldr"})) ++missing;
    if (turns) swap_stencil_turn();
    (void)exchange_frame_wait(wait);
    passes_covered_ = drawn_covered;
    if (asks_next_settings_) { next_settings_->asked = true; next_settings_->missing += missing; }
    ViewSamples& v = view_samples_[secondary_ ? camera_.entity : 0];
    v.asked = true;
    v.missing = missing;
}

}  // namespace jage::renderer
