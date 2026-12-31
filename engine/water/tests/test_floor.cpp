// water.render.floor, the cascades without compute (manual 37 "The cascades without compute"): the mode sum's
// textures, filtered as the water draws filter them, against the CPU sampler.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"

namespace r = jage::rhi;
namespace rn = jage::renderer;
namespace wa = jage::water;

namespace {

// cascade c's texel field at a world point, bilinear and wrapping like the draws' sampler
double bilinear(const std::vector<float>& t, std::uint32_t n, double tile, double x, double z, int channel) {
    const double u = x / (tile / n), v = z / (tile / n), fu = std::floor(u), fv = std::floor(v), a = u - fu, b = v - fv;
    const auto wrap = [n](double f) {
        const std::int64_t m = static_cast<std::int64_t>(n), i = static_cast<std::int64_t>(f) % m;
        return static_cast<std::size_t>(i < 0 ? i + m : i);
    };
    const std::size_t i0 = wrap(fu), i1 = wrap(fu + 1), j0 = wrap(fv), j1 = wrap(fv + 1);
    const auto at = [&](std::size_t i, std::size_t j) { return static_cast<double>(t[(j * n + i) * 4 + static_cast<std::size_t>(channel)]); };
    return (1 - b) * ((1 - a) * at(i0, j0) + a * at(i1, j0)) + b * ((1 - a) * at(i0, j1) + a * at(i1, j1));
}

struct Figures { double height = 0, horizontal = 0, height_range = 0; };

// the largest deviation from the sampler over a grid of points that are no lattice points, and the heights' range
Figures against_sampler(const std::vector<std::vector<float>>& cascades, std::uint32_t n, const wa::SeaState& s, const wa::Sampler& sampler, const std::vector<double>& phase) {
    Figures f;
    for (int k = 0; k < 400; ++k) {
        const double x = -731.37 + 3.913 * k, z = 412.11 - 2.771 * k + 0.37 * (k % 17);
        double h = 0, dx = 0, dz = 0;
        for (std::size_t c = 0; c < cascades.size(); ++c) {
            h += bilinear(cascades[c], n, static_cast<double>(s.tiles[c]), x, z, 1);
            dx += bilinear(cascades[c], n, static_cast<double>(s.tiles[c]), x, z, 0);
            dz += bilinear(cascades[c], n, static_cast<double>(s.tiles[c]), x, z, 2);
        }
        const auto cpu = sampler.displacement(phase, x, z);
        f.height = std::max(f.height, std::fabs(h - static_cast<double>(cpu.y)));
        f.horizontal = std::max({f.horizontal, std::fabs(dx - static_cast<double>(cpu.x)), std::fabs(dz - static_cast<double>(cpu.z))});
        f.height_range = std::max(f.height_range, std::fabs(static_cast<double>(cpu.y)));
    }
    return f;
}

}  // namespace

// The mode sum's heights and horizontal displacement equal the CPU sampler's within the half floats the cascades store
// (2^-9 of the heights' range: two cascades, each rounded to half floats) on the native device and on both GL classes
JAGE_TEST(floor, mode_sum_cascades_equal_the_cpu_sampler) {
    jage::test::QuietDevices quiet;
    const wa::SeaState s = wa::sea_state(wa::Ocean{});
    const double seconds = 1234.5;
    const std::shared_ptr<const wa::Sampler> sampler = wa::sampler_for(s);
    const std::vector<double> phase = sampler->phase(seconds);
    constexpr std::uint32_t kSize = wa::kReferenceSize;
    const auto check_device = [&](r::Device& dev, const char* name) {
        std::vector<std::vector<float>> cascades;
        std::string error;
        const bool ok = wa::run_mode_sum_probe(dev, s, seconds, kSize, cascades, error);
        if (!ok) std::printf("    %s: %s\n", name, error.c_str());
        JAGE_CHECK(ok && cascades.size() == wa::Sampler::kSampledCascades);
        if (!ok) return;
        const Figures f = against_sampler(cascades, kSize, s, *sampler, phase);
        const double bound = std::ldexp(f.height_range, -9);
        std::printf("    %s: height %.3g m, horizontal %.3g m from the sampler (bound %.3g m, heights up to %.3g m)\n", name, f.height, f.horizontal, bound, f.height_range);
        JAGE_CHECK(f.height_range > 0.1 && f.height <= bound && f.horizontal <= bound);
    };
    if (std::unique_ptr<r::Device> dev = jage::test::create_native_device("floor-ocean", true, "the mode sum")) check_device(*dev, dev->capabilities().device_name.c_str());
    for (const r::DeviceClass cls : {r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        std::unique_ptr<r::Device> dev = jage::test::create_gles_device(cls, "the mode sum");
        if (dev == nullptr) continue;
        check_device(*dev, r::device_class_name(cls).data());
    }
}

// The programs of a frame with an ocean and a wake compile on both GL classes without a driver warning ("used uninitialized" on Mesa),
// each from its text: an empty pipeline cache and no Mesa shader cache, which skips a compile it has seen and with it the warnings
JAGE_TEST(floor, the_programs_of_a_gl_frame_with_an_ocean_and_a_wake_compile_without_a_driver_warning) {
    namespace pf = jage::platform;
    std::string mesa_cache;
    const bool had_mesa_cache = pf::get_env("MESA_SHADER_CACHE_DISABLE", mesa_cache);
    JAGE_CHECK(pf::set_env("MESA_SHADER_CACHE_DISABLE", "true"));
    {
        jage::test::QuietDevices quiet;
        for (const r::DeviceClass cls : {r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
            const jage::test::TempDir pipelines("gl-programs");
            r::DeviceDesc dd;
            dd.name = "floor-programs";
            dd.pipeline_cache_directory = pipelines.path();
            std::unique_ptr<r::Device> dev = jage::test::create_gles_device(dd, cls, "the water frame's programs");
            if (dev == nullptr) continue;
            rn::Renderer rnd(*dev);
            std::string error;
            JAGE_CHECK(rnd.init(error));
            wa::attach_renderer(rnd);
            jage::ecs::World world;
            const auto cam = world.create<jage::scene::Transform, rn::Camera>();
            world.get<jage::scene::Transform>(cam)->position = {0.0f, 12.0f, 30.0f};
            world.get<rn::Camera>(cam)->far_plane = 500.0f;
            const auto oc = world.create<jage::scene::Transform, wa::Ocean>();
            world.get<wa::Ocean>(oc)->preset = wa::OceanPreset::Swell;
            world.get<wa::Ocean>(oc)->tier = wa::OceanTier::Medium;
            wa::submit_wake(world, wa::steady_wake(0.0, 0.0, 0.0f, 8.0f, 0.0f, 12.0f, 5.0, 12.0f, 3.5f, 0.5f, 0.6f));
            world.advance_tick();
            rn::RenderSettings s = rn::test_scene_settings();
            s.width = 64; s.height = 64; s.msaa = 1; s.auto_exposure = false; s.sky_gpu_tables = false; s.scene_clipmap = rn::SceneClipmapTier::Off;
            std::vector<std::uint8_t> rgba;
            bool rendered = true;
            for (int f = 0; f < 2 && rendered; ++f) {
                s.time_seconds = 5.0 + 0.1 * f;
                rendered = rnd.render_to_image(world, s, rgba, error);
            }
            if (!rendered) std::printf("    %s: %s\n", r::device_class_name(cls).data(), error.c_str());
            JAGE_CHECK(rendered);
            wa::detach_renderer(rnd);
        }
    }
    JAGE_CHECK(had_mesa_cache ? pf::set_env("MESA_SHADER_CACHE_DISABLE", mesa_cache) : pf::unset_env("MESA_SHADER_CACHE_DISABLE"));
}
