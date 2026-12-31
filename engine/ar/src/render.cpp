// The renderer glue of jage::ar: an ArCamera entity's Camera takes the frame's lens, and its view draws the frame's camera image (manual 40).
#include <algorithm>
#include <memory>

#include "jage/ar/ar.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/sim/sim.hpp"

namespace jage::ar {
namespace {

renderer::LightScale light_scale(const LightEstimate& l) noexcept {
    renderer::LightScale out;
    out.on = l.valid;
    const double intensity = core::detmath::pow(std::max(0.0, static_cast<double>(l.intensity)), 2.2) / 0.18;
    const float c[3] = {l.correction.x, l.correction.y, l.correction.z};
    for (std::size_t i = 0; i < 3; ++i) out.rgb[i] = static_cast<float>(core::detmath::pow(std::max(0.0, static_cast<double>(c[i])), 2.2) * intensity);
    return out;
}


void apply_lens(ecs::World& w, const sim::Tick&, void*) {
    JAGE_PROFILE_ZONE("ar.camera-lens", "ar");
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<ArCamera>(), ecs::type_id<renderer::Camera>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const ecs::Entity e = v.entities()[r];
            const ArCamera& a = *w.get_read<ArCamera>(e);
            if (a.lens.x <= 0 || a.lens.y <= 0) continue;
            renderer::Camera& c = *w.get<renderer::Camera>(e);
            c.orthographic = false;
            c.fov = vertical_fov_degrees({a.lens.x, a.lens.y, a.lens.z, a.lens.w});
            c.aspect = a.lens.y / a.lens.x;
            c.lens_offset = {a.lens.z, a.lens.w};
            c.near_plane = a.near_plane;
            c.far_plane = std::max(a.far_plane, a.near_plane * 2);
        }
}

// The renderer's camera background: the world session's image of the frame whose pose the camera has, while the session runs.
bool background_of(ecs::World& world, ecs::Entity camera, renderer::CameraBackground& out) {
    const ArCamera* a = world.get_read<ArCamera>(camera);
    Session* session = a != nullptr && a->background ? session_of(world) : nullptr;
    if (session == nullptr || session->state() != SessionState::Running) return false;
    const Frame& f = session->frame();
    PlatformImage image;
    if (!f.background.valid || session->camera_texture(image) != Status::Ok) return false;
    out.platform_image = image.handle;
    out.luminance = image.luminance;
    out.width = image.width;
    out.height = image.height;
    for (int i = 0; i < 4; ++i) {
        out.uv[static_cast<std::size_t>(2 * i)] = f.background.uv[i].x;
        out.uv[static_cast<std::size_t>(2 * i + 1)] = f.background.uv[i].y;
    }
    out.image = f.index;
    out.epoch = f.background.epoch;
    return true;
}

// The renderer's light scale: ARCore's gamma-space pixel intensity and colour correction made linear (raised to 2.2) and the
// intensity normalised by middle grey (0.18), as [A-light] says for linear rendering.
bool light_of(ecs::World& world, ecs::Entity camera, renderer::LightScale& out) {
    const ArCamera* a = world.get_read<ArCamera>(camera);
    const Session* session = a != nullptr && a->light_estimate ? session_of(world) : nullptr;
    if (session == nullptr || session->state() != SessionState::Running) return false;
    const LightEstimate& l = session->frame().light;
    if (!l.valid) return false;
    out = light_scale(l);
    return true;
}

std::shared_ptr<void> attach(sim::Simulation& simulation) {
    sim::System s = sim::declared("ar.camera-lens");
    s.main = &apply_lens;
    std::string error;
    if (simulation.add(std::move(s), &error) == sim::kNoSystem) {
        core::emit(core::Severity::Error, "ar", "ar.camera-lens: " + error);
        return nullptr;
    }
    return std::make_shared<int>(0);
}

}  // namespace
}  // namespace jage::ar

JAGE_SYSTEM("ar.camera-lens", "ar") {
    s.group(jage::schema::SystemGroup::Simulation).order(-985).reads<jage::ar::ArCamera>().writes<jage::renderer::Camera>().doc("gives an ArCamera entity's Camera the frame's vertical field of view, aspect, lens offset and clip planes (manual 40)");
}

static const jage::schema::Registration jage_ar_render_registration{[] {
    jage::sim::register_world_systems(&jage::ar::attach);
    jage::renderer::register_camera_background_source(&jage::ar::background_of);
    jage::renderer::register_light_scale_source(&jage::ar::light_of);
}};
