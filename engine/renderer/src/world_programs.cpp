// source: own, manual 15 "What the world holds"
#include <algorithm>
#include <iterator>
#include <utility>
#include <vector>

#include "jage/renderer/renderer.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/shadergraph/library.hpp"

#include "shader_internal.hpp"

// The programs of what the world holds out of view, made behind those a frame draws with (manual 15, "What the world holds").
namespace jage::renderer {

namespace {
constexpr std::size_t kWorldNamesKept = 256;  // the names below it are not looked through for materials that left
constexpr int kWorldLooks = 64;               // so many draws whose programs are there already a frame passes over
}  // namespace

rhi::LazyWork Renderer::world_programs() const noexcept {
    if (!asks_world()) return {};
    return {world_asked_.load(std::memory_order_relaxed), world_unfinished_.load(std::memory_order_relaxed)};
}

void Renderer::world_holds(std::uint32_t material, std::uint32_t layout) {
    if (world_ahead_) name_in_world({material, layout, false}, true);
}

void Renderer::name_in_world(const CasterId& id, bool first) {
    if (census_running_ || !materials_->live(id.material)) return;
    const GpuMaterial* rec = materials_->record(id.material);
    if (world_named_.size() >= world_names_kept_) {
        const auto gone = [&](const CasterId& named) { return !materials_->live(named.material); };
        std::erase_if(world_named_, [&](const auto& e) { return gone(e.first); });
        std::erase_if(world_left_, gone);
        world_names_kept_ = std::max(kWorldNamesKept, world_named_.size() * 2);
    }
    const auto change = materials_->water_changes_.find(id.material);
    const std::uint32_t variant = change != materials_->water_changes_.end() ? change->second.record.variant : rec->variant;
    const std::uint64_t form = std::uint64_t{make_render_state(material_render_state(*rec))} << 32 | variant;
    const auto [it, fresh] = world_named_.try_emplace(id, WorldDraw{form, first});
    if (!fresh) {
        if (it->second.form == form) return;
        it->second.form = form;
        if (std::ranges::find(world_left_, id) != world_left_.end()) return;
    }
    world_water_ = world_water_ || materials_->shader_of(id.material) == kJageWater;
    world_left_.insert(first ? world_left_.begin() : world_left_.end(), id);
    world_asked_.fetch_add(1, std::memory_order_relaxed);
}

// True once nothing of the draw's programs is in the making, also when one was refused or its material left.
bool Renderer::world_draw_made(const CasterId& id, const RenderSettings& settings, std::uint32_t samples, bool ldr, bool shade_once) {
    if (!materials_->live(id.material)) return true;
    const GpuMaterial* rec = materials_->record(id.material);
    const bool low = low_forms(settings);
    const std::uint32_t lit_frame = lit_frame_bits(settings, low);
    Bucket b = group_bucket(id, *rec, settings);
    const bool proxy = b.program == kImpostorProgram || b.program == kHlodProgram;
    if (proxy) b.variant = b.program == kHlodProgram ? hlod_variant(settings, *rec, false, low) : impostor_variant(settings, *rec, false, low);
    // the bits a frame gives what it draws, but for those of one place in it
    if (shore_frame() && takes_shore(b.program, b.variant)) b.variant |= kLitShore;
    if (takes_snow(b.program, *rec, b.transparent)) {
        if (snow_frame()) b.variant |= snow_bit(b.program);
        if (wet_frame() && frame_override_.wet.any()) b.variant |= wet_bit(b.program);
    }
    if (prepass_wants_plane_ && takes_sun_read(b.program, b.variant, *rec, b.transparent, b.queue, materials_->depth_normals(b.material))) b.variant |= kLitSunRead;
    // a frame splits for it, and draws it in the colour target alone, by the rule of forward_split_ with this draw in view
    const std::uint32_t needs = program_requirements(b.program);
    const bool soft = !low_profile_ && (rec->flags & kSoftParticles) != 0;
    const bool reads_depth = (soft && b.program == kParticlesProgram) || (settings.requires_depth_texture && (soft || (needs & shadergraph::kNeedsSceneDepth) != 0));
    const bool reads_color = settings.requires_opaque_texture && ((!low_profile_ && (rec->flags & kDistortion) != 0) || (needs & shadergraph::kNeedsSceneColor) != 0);
    const bool lit_between = stats_.final_gather != FinalGather::Off || stats_.reflections.tier != ReflectionsTier::Off;
    const bool split = b.transparent ? program_is_water(b.program) || reads_depth || reads_color || lit_between || b.color_only
                                     : b.color_only || material_is_after_depth_copy(false, b.queue);
    const auto key_of = [&](const Bucket& draw) { return split ? split_forward_key(draw, samples, ldr) : frame_forward_key(draw, samples); };
    // water that changes its form unseen keeps the former one only while that is made and the next one is not
    if (const auto it = materials_->water_changes_.find(id.material); it != materials_->water_changes_.end() && !it->second.asked) {
        Bucket next = b;
        next.variant = bucket_variant(b.program, it->second.record, lit_frame, settings, false);
        if (forward_made(b, key_of(b))) {
            const MaterialPrograms programs = forward_program(key_of(next));
            it->second.ready = programs == MaterialPrograms::Made;
            return programs != MaterialPrograms::Making;
        }
        it->second.ready = true;
        b = std::move(next);
    }
    // the prepass's pipeline too where no pass draws it now: a frame asks for it with each opaque that has one
    bool made = ask_opaque_ahead(b, key_of(b), true, shade_once);
    if ((rec->flags & kOutline) != 0 && !proxy) {
        Bucket hull = instance_bucket(id.material, 0, 0, true, false, id.flipped, settings, lit_frame, low, false);
        hull.layout = id.layout;
        made = forward_program(frame_forward_key(hull, samples)) != MaterialPrograms::Making && made;
    }
    return made;
}

void Renderer::ask_world(const RenderSettings& settings, std::uint32_t samples, bool ldr, bool shade_once) {
    if (!asks_world() || capturing_ || secondary_ || census_running_ || settings.debug_view != 0) return;
    // a frame of another tier, other samples or other targets draws with none of the pipelines made before it
    if (const WorldForms forms{samples, ldr, blended_motion_, keyed_settings(settings)}; std::exchange(world_forms_, forms) != forms) {
        std::vector<CasterId> all;
        all.reserve(world_named_.size());
        for (const bool first : {true, false}) for (const auto& [id, draw] : world_named_) if (draw.first == first) all.push_back(id);
        world_asked_.fetch_add(all.size() - std::min(all.size(), world_left_.size()), std::memory_order_relaxed);
        world_left_ = std::move(all);
    }
    // the worker has one draw's job at hand beside the one it makes: what comes into view finds no queue before it
    const bool ahead = std::exchange(asks_ahead_, true);
    int looks = 0;
    for (auto it = world_left_.begin(); it != world_left_.end() && looks < kWorldLooks && !world_job_waits(); ++looks)
        it = world_draw_made(*it, settings, samples, ldr, shade_once) ? world_left_.erase(it) : std::next(it);
    asks_ahead_ = ahead;
    world_looked_ = true;
}

// After a frame: a world without a camera asks for nothing, so nobody has to wait for what is left of it.
void Renderer::publish_world() noexcept {
    world_unfinished_.store(std::exchange(world_looked_, false) ? world_left_.size() : 0, std::memory_order_relaxed);
}

}  // namespace jage::renderer
