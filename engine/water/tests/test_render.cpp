#include "jage/renderer/scene_clipmap_scene.hpp"
// The water renderer (manual 37, "Rendering"): the GPU cascades against the CPU spectrum, the water material, the captures, the
// rendered surface against the CPU sampler at a boat.
#include <algorithm>
#include <array>
#include <span>
#include <bit>
#include <chrono>
#include <complex>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/render.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/spline/spline.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/terrain/render.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/tolerance.hpp"
#include "jage/water/capture.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/weather.hpp"
#include "../../renderer/tests/probe_reader.hpp"
#include "at_rest.hpp"

namespace wa = jage::water;
namespace rn = jage::renderer;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {
float half(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, mant = h & 1023;
    const float v = exp == 0 ? std::ldexp(static_cast<float>(mant), -24) : std::ldexp(static_cast<float>(mant | 1024), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}
using C = std::complex<double>;
// The CPU's four tables of a cascade (x displacement + i height, z displacement + i x slope, z slope + i dxx, dzz + i dxz) at 7.5 s
// after the evolution and the first `stages` Stockham stages, rows then columns, as ocean.slang runs them, the displacement masked; `first_after` gets table 0 after 0 to `stages` stages.
std::vector<std::vector<C>> cpu_tables(const wa::Spectrum& sp, const wa::SeaState& st, std::uint32_t cascade, std::uint32_t n, std::uint32_t stages, std::vector<std::vector<C>>* first_after = nullptr) {
    const std::size_t n2 = std::size_t{n} * n;
    const double dk = 2.0 * 3.14159265358979 / static_cast<double>(sp.tile);
    std::vector<std::vector<C>> t(4, std::vector<C>(n2));
    const std::vector<float> mask = wa::displacement_mask(st, n);
    for (std::uint32_t j = 0; j < n; ++j) {
        for (std::uint32_t i = 0; i < n; ++i) {
            const float* d = &sp.data[(std::size_t{j} * n + i) * 4];
            const double d0 = static_cast<double>(d[0]), d1 = static_cast<double>(d[1]), d2 = static_cast<double>(d[2]), d3 = static_cast<double>(d[3]);
            const double kx = (static_cast<double>(i) - n / 2) * dk, kz = (static_cast<double>(j) - n / 2) * dk, k = std::sqrt(kx * kx + kz * kz);
            const double w = std::sqrt(9.81 * k * std::tanh(std::min(k * static_cast<double>(st.depth), 20.0))) * 7.5;
            const double s = std::sin(w), c = std::cos(w), ik = k > 1e-6 ? 1.0 / k : 0.0;
            const C h(d0 * c - d1 * s + d2 * c + d3 * s, d0 * s + d1 * c + d3 * c - d2 * s);
            const std::size_t at = std::size_t{j} * n + i;
            const C hd = h * static_cast<double>(mask[std::size_t{cascade} * n2 + at]);
            const C ih(-h.imag(), h.real()), mihd(hd.imag(), -hd.real());
            const auto pack = [](C a, C b) { return C(a.real() - b.imag(), a.imag() + b.real()); };
            t[0][at] = pack(mihd * kx * ik, hd);
            t[1][at] = pack(mihd * kz * ik, ih * kx);
            t[2][at] = pack(ih * kz, h * kx * kx * ik);
            t[3][at] = pack(h * kz * kz * ik, h * kx * kz * ik);
        }
    }
    std::vector<C> o(n2);
    if (first_after != nullptr) first_after->push_back(t[0]);
    for (std::vector<C>& table : t) {
        std::uint32_t stage = 0;
        for (std::uint32_t vertical = 0; vertical < 2; ++vertical) {
            for (std::uint32_t ns = 1; ns < n && stage < stages; ns *= 2, ++stage) {
                const std::uint32_t step = vertical != 0 ? n : 1u, stride = vertical != 0 ? 1u : n;
                for (std::uint32_t line = 0; line < n; ++line) {
                    for (std::uint32_t b = 0; b < n / 2; ++b) {
                        const std::uint32_t k = b & (ns - 1u), oi = ((b - k) << 1u) + k;
                        const C a = table[line * stride + b * step];
                        const double ang = 3.14159265358979 * k / ns;
                        const C c = table[line * stride + (b + n / 2) * step] * C(std::cos(ang), std::sin(ang));
                        o[line * stride + oi * step] = a + c;
                        o[line * stride + (oi + ns) * step] = a - c;
                    }
                }
                table.swap(o);
                if (first_after != nullptr && &table == &t[0]) first_after->push_back(table);
            }
        }
    }
    return t;
}
// relative RMS of the GPU's table `index` of the set's first cascade (complex floats) against the CPU's
double rel_rms(const std::vector<float>& g, const std::vector<C>& cpu, std::size_t index) {
    double e = 0, m = 0;
    for (std::size_t i = 0; i < cpu.size(); ++i) {
        const std::size_t at = (index * cpu.size() + i) * 2;
        if (at + 1 >= g.size()) return -1.0;
        e += std::norm(C(static_cast<double>(g[at]), static_cast<double>(g[at + 1])) - cpu[i]);
        m += std::norm(cpu[i]);
    }
    return m > 0 ? std::sqrt(e / m) : -1.0;
}
// The GPU's stages of a set's first cascade against the CPU's (`larger`: the size of the cascade above, where its band starts): the
// spectrum, the four evolved tables, the first after each stage count, the displacement chain's mip 1 against mip 0; the first miss prints its values.
bool stage_report(rn::Renderer& r, e::World& w, const rn::RenderSettings& s, const wa::SeaState& st, std::uint32_t set, std::uint32_t cascade, std::uint32_t n, std::uint32_t larger,
                  const std::vector<std::vector<std::uint16_t>>& tables) {
    std::vector<float> spec, staging;  // the displacement chain, every mip at its copy pitch
    if (!wa::read_ocean_buffer(r, wa::OceanBuffer::Spectrum, spec, set) || !wa::read_ocean_buffer(r, wa::OceanBuffer::DisplacementChain, staging, set) || tables.size() <= cascade) {
        std::printf("stages: not readable\n");
        return false;
    }
    const std::size_t n2 = std::size_t{n} * n;
    const wa::Spectrum sp = wa::build_spectrum(st, cascade, n, n, larger);
    double spec_diff = 0;
    for (std::size_t i = 0; i < n2 * 4 && i < spec.size(); ++i) spec_diff = std::max(spec_diff, std::fabs(static_cast<double>(spec[i] - sp.data[i])));
    // mip 1 against the box average of mip 0 in halves, one half step apart at most (D3D's f32tof16 rounds to zero, the CPU to nearest)
    const std::uint32_t pitch = static_cast<std::uint32_t>(jage::rhi::texture_copy_pitch(n * 8));
    const std::uint32_t m = n / 2, pitch1 = static_cast<std::uint32_t>(jage::rhi::texture_copy_pitch(m * 8));
    const std::size_t offset1 = (std::size_t{pitch} * n + 511) / 512 * 512;
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(staging.data());
    const bool whole = offset1 + std::size_t{pitch1} * m <= staging.size() * 4;
    std::size_t mip_diff = whole ? 0 : 1;
    for (std::uint32_t j = 0; j < m && whole; ++j)
        for (std::uint32_t i = 0; i < m; ++i)
            for (std::uint32_t ch = 0; ch < 4; ++ch) {
                float sum = 0.0f;
                for (std::uint32_t t = 0; t < 4; ++t) sum += half(reinterpret_cast<const std::uint16_t*>(bytes + std::size_t{j * 2 + (t >> 1)} * pitch)[(i * 2 + (t & 1)) * 4 + ch]);
                const std::uint16_t got = reinterpret_cast<const std::uint16_t*>(bytes + offset1 + std::size_t{j} * pitch1)[i * 4 + ch];
                const std::uint16_t want = jage::assets::half_from_float(sum * 0.25f);
                mip_diff += (got ^ want) >= 0x8000 || std::abs(static_cast<int>(got) - static_cast<int>(want)) > 1 ? 1 : 0;
            }
    std::printf("stages of cascade %u (%u x %u, %u lines a threadgroup): spectrum max diff %.3g; mip 1 texels beyond a half step of the box average %zu of %zu\n", cascade, n, n, 256 / n,
                spec_diff, mip_diff, std::size_t{m} * m * 4);
    const std::uint32_t all = 2 * static_cast<std::uint32_t>(std::countr_zero(n));
    bool ok = spec_diff == 0 && mip_diff == 0, shown = false;
    std::string line = "stages: table 0 rel rms after";
    // the CPU's stages run once: the four tables before the first, the first table after each
    const std::vector<std::vector<C>> evolved = cpu_tables(sp, st, cascade, n, 0);
    std::vector<std::vector<C>> after;
    (void)cpu_tables(sp, st, cascade, n, all, &after);
    for (std::uint32_t stages = 0; stages <= all; ++stages) {
        wa::set_ocean_fft_stages(r, stages);
        std::vector<std::uint8_t> px;
        std::string error;
        std::vector<float> g;
        if (!r.render_to_image(w, s, px, error) || !wa::read_ocean_buffer(r, wa::OceanBuffer::FftA, g, set)) { ok = false; break; }
        const std::vector<C>& cpu0 = after[stages];
        const double e = rel_rms(g, cpu0, 0);
        char part[48];
        std::snprintf(part, sizeof part, " %u: %.3g,", stages, e);
        line += part;
        if (stages == 0) std::printf("stages: the evolved tables rel rms %.3g %.3g %.3g %.3g\n", e, rel_rms(g, evolved[1], 1), rel_rms(g, evolved[2], 2), rel_rms(g, evolved[3], 3));
        if (!(e >= 0 && e < 1e-4)) {
            ok = false;
            if (shown) continue;
            shown = true;
            // the first stage that differs: GPU against CPU at k = 0, the axes, and a spread of texels, with the spectrum there
            const std::uint32_t at_i[8] = {n / 2, n / 2 + 1, n / 2, n / 2 + 12, n / 2 - 28, n - 1, 11, 0}, at_j[8] = {n / 2, n / 2, n / 2 + 1, n / 2 - 8, n / 2 + 22, n - 1, 5, 0};
            for (std::uint32_t q = 0; q < 8; ++q) {
                const std::size_t at = std::size_t{at_j[q]} * n + at_i[q];
                const float* d = &sp.data[at * 4];
                std::printf("stage %u texel %u,%u: gpu %.6g %.6g cpu %.6g %.6g (spectrum %.6g %.6g %.6g %.6g)\n", stages, at_i[q], at_j[q], static_cast<double>(g[at * 2]), static_cast<double>(g[at * 2 + 1]),
                            cpu0[at].real(), cpu0[at].imag(), static_cast<double>(d[0]), static_cast<double>(d[1]), static_cast<double>(d[2]), static_cast<double>(d[3]));
            }
        }
    }
    wa::set_ocean_fft_stages(r, wa::kAllOceanFftStages);
    line.back() = '\n';
    std::printf("%s", line.c_str());
    return ok;
}

// a camera above the sea looking down at it
void add_camera(e::World& w) {
    rn::link_renderer_components();
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 30, -40};
    w.get<Transform>(cam)->rotation = {0.2588f, 0, 0, 0.9659f};
    w.get<rn::Camera>(cam)->main = true;
}

// the rotation taking -z (where cameras and lights look) to the direction (x, y, z): yaw, then pitch
jage::schema::Quat look_along(double x, double y, double z) {
    const double len = std::sqrt(x * x + y * y + z * z), yaw = std::atan2(-x / len, -z / len), pitch = std::asin(y / len);
    const double cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {static_cast<float>(cy * sp), static_cast<float>(sy * cp), static_cast<float>(-sy * sp), static_cast<float>(cy * cp)};
}

// the mean of a square window's colour channels in an RGBA8 frame `width` pixels wide
double window_mean(const std::vector<std::uint8_t>& px, std::uint32_t width, std::uint32_t x0, std::uint32_t y0, std::uint32_t size) {
    double sum = 0;
    for (std::uint32_t y = y0; y < y0 + size; ++y)
        for (std::uint32_t x = x0; x < x0 + size; ++x)
            for (std::uint32_t c = 0; c < 3; ++c) sum += px[(std::size_t{y} * width + x) * 4 + c];
    return sum / (size * size * 3.0);
}

// an unshadowed light at a position and rotation (JAGE's -z its direction)
e::Entity add_light(e::World& w, rn::LightKind kind, jage::schema::Vec3 at, jage::schema::Quat rotation, float intensity) {
    const e::Entity le = w.create<Transform, rn::Light>();
    w.get<Transform>(le)->position = at;
    w.get<Transform>(le)->rotation = rotation;
    rn::Light& light = *w.get<rn::Light>(le);
    light.kind = kind;
    rn::set_reference_intensity(light, intensity);
    light.shadows = false;
    return le;
}
}  // namespace

// Acceptance: one source for the shader and the sampler: the GPU's cascades at their texels are the CPU spectrum's inverse transform
// (heights within half-float precision of a direct sum over every mode the GPU displaces by).
JAGE_TEST(cascades, the_gpu_transform_is_the_cpu_spectrum) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-cascades-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    wa::link_water_components();
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
    w.get<wa::Ocean>(oe)->tier = wa::OceanTier::High;
    add_camera(w);
    rn::RenderSettings s;
    s.width = 64;
    s.height = 36;
    s.time_seconds = 7.5;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(r.render_to_image(w, s, px, error));
    std::vector<std::vector<std::uint16_t>> tables;
    std::vector<std::uint32_t> sizes;
    JAGE_CHECK(wa::read_cascades(r, tables, sizes));
    JAGE_CHECK(tables.size() == 3 && sizes == std::vector<std::uint32_t>(3, 256));
    const std::uint32_t n = 256;
    const wa::SeaState st = wa::sea_state(*w.get_read<wa::Ocean>(oe));
    double worst = 0, scale = 0;
    const std::vector<float> mask = wa::displacement_mask(st, n);
    for (std::uint32_t c = 0; c < 3 && tables.size() == 3; ++c) {
        const wa::Spectrum sp = wa::build_spectrum(st, c, n, n);
        const double dk = 2.0 * 3.14159265358979 / static_cast<double>(sp.tile);
        for (std::uint32_t probe = 0; probe < 6; ++probe) {
            const std::uint32_t px_i = (probe * 37 + 11) % n, px_j = (probe * 91 + 5) % n;
            const double x = static_cast<double>(px_i) * static_cast<double>(sp.tile) / n, z = static_cast<double>(px_j) * static_cast<double>(sp.tile) / n;
            double h = 0;
            for (std::uint32_t j = 0; j < n; ++j) {
                for (std::uint32_t i = 0; i < n; ++i) {
                    const float* d = &sp.data[(std::size_t{j} * n + i) * 4];
                    if ((d[0] == 0 && d[1] == 0 && d[2] == 0 && d[3] == 0) || mask[(std::size_t{c} * n + j) * n + i] == 0) continue;
                    const double kx = (static_cast<double>(i) - n / 2) * dk, kz = (static_cast<double>(j) - n / 2) * dk, k = std::sqrt(kx * kx + kz * kz);
                    const double om = std::sqrt(9.81 * k * std::tanh(std::min(k * static_cast<double>(st.depth), 20.0))) * 7.5;
                    const double hr = static_cast<double>(d[0] + d[2]) * std::cos(om) + static_cast<double>(d[3] - d[1]) * std::sin(om);
                    const double hi = static_cast<double>(d[0] - d[2]) * std::sin(om) + static_cast<double>(d[1] + d[3]) * std::cos(om);
                    const double ph = kx * x + kz * z;
                    h += hr * std::cos(ph) - hi * std::sin(ph);
                }
            }
            const std::uint16_t* t = &tables[c][(std::size_t{px_j} * n + px_i) * 4];
            const double gpu = static_cast<double>(half(t[1]));
            // every probe on the log: a backend that differs shows which cascade, texel and channel
            std::printf("cascade %u texel %u,%u: gpu %.4f cpu %.4f (gpu x %.4f z %.4f foam %.3f)\n", c, px_i, px_j, gpu, h, static_cast<double>(half(t[0])), static_cast<double>(half(t[2])), static_cast<double>(half(t[3])));
            worst = std::max(worst, std::fabs(gpu - h));
            scale = std::max(scale, std::fabs(h));
        }
    }
    std::printf("cascade heights: worst difference %.4f m of %.3f m\n", worst, scale);
    JAGE_CHECK(stage_report(r, w, s, st, 0, 0, n, n, tables));
    // the smallest cascade's own set below the two at 256: four lines a threadgroup at Low (64), two at Medium (128)
    for (const wa::OceanTier tier : {wa::OceanTier::Low, wa::OceanTier::Medium}) {
        w.get<wa::Ocean>(oe)->tier = tier;
        JAGE_CHECK(r.render_to_image(w, s, px, error));
        std::vector<std::vector<std::uint16_t>> small;
        std::vector<std::uint32_t> small_sizes;
        JAGE_CHECK(wa::read_cascades(r, small, small_sizes));
        const std::uint32_t m = tier == wa::OceanTier::Low ? 64u : 128u;
        JAGE_CHECK(small_sizes == (std::vector<std::uint32_t>{256, 256, m}));
        if (small_sizes.size() == 3) JAGE_CHECK(stage_report(r, w, s, st, 1, 2, m, 256, small));
    }
    JAGE_CHECK(worst < 0.01 + 0.004 * scale);
    wa::detach_renderer(r);
}

// Bug: an infinite time drew the cascades at a NaN evolve time and an unspecified integer step; it draws as time 0
JAGE_TEST(cascades, an_infinite_time_draws_as_time_0) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-time-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    wa::link_water_components();
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
    add_camera(w);
    rn::RenderSettings s;
    s.width = 64;
    s.height = 36;
    const auto tables_at = [&](double seconds) {
        s.time_seconds = seconds;
        std::vector<std::uint8_t> px;
        JAGE_CHECK(r.render_to_image(w, s, px, error));
        std::vector<std::vector<std::uint16_t>> tables;
        std::vector<std::uint32_t> sizes;
        JAGE_CHECK(wa::read_cascades(r, tables, sizes));
        return tables;
    };
    const std::vector<std::vector<std::uint16_t>> zero = tables_at(0), infinite = tables_at(std::numeric_limits<double>::infinity());
    std::size_t differ = 0, total = 0;
    for (std::size_t c = 0; c < zero.size() && c < infinite.size(); ++c)
        for (std::size_t i = 0; i < zero[c].size() && i < infinite[c].size(); ++i) { ++total; differ += zero[c][i] != infinite[c][i] ? 1u : 0u; }
    std::printf("an infinite time: %zu of %zu cascade values differ from time 0\n", differ, total);
    JAGE_CHECK(zero.size() == 3 && infinite.size() == 3 && total > 0 && differ == 0);
    wa::detach_renderer(r);
}

JAGE_TEST(flow_asset, a_baked_current_is_present_at_activation_and_survives_an_override) {
    namespace st = jage::streaming;
    namespace sc = jage::scene;
    namespace a = jage::assets;
    namespace p = jage::platform;
    const jage::jobs::ScopedStart own_jobs;
    wa::link_water_components();
    st::link_streaming_components();
    const jage::test::TempDir tmp("jage-water-flow", false);
    std::string error, dir;
    sc::Project project;
    if (!sc::Project::create(tmp.path(), "Flow", error) || !project.open(tmp.path(), error) || !project.scene_path("main", "", dir, error)) {
        JAGE_CHECK(false);
        return;
    }
    const auto root = project.resolved_root();
    a::Manifest manifest;
    JAGE_CHECK(manifest.load(p::join(tmp.path(), "assets.manifest.json")));
    a::ManifestEntry entry;
    entry.path = "river.jageflow";
    entry.id = a::AssetId{315};
    entry.licence = "original";
    manifest.add(entry);
    JAGE_CHECK(manifest.save(root.get()));
    std::vector<std::uint8_t> file{'J', 'A', 'G', 'E', 'F', 'L', 'O', 'W'};
    const auto append = [&](auto value) {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
        file.insert(file.end(), bytes, bytes + sizeof value);
    };
    for (const auto u : {1u, 2u, 1u}) append(u);
    for (const float v : {-8.f, -4.f, 8.f, 4.f, 2.f, -1.f, 0.f, 6.f, 3.f, 0.75f}) append(v);
    const auto path = p::join(tmp.path(), "assets/river.jageflow");
    JAGE_CHECK(p::write_file(path, file));
    std::vector<sc::Issue> issues;
    sc::Document scene;
    JAGE_CHECK(scene.load(dir, issues));
    auto& lake = scene.create("FlowLake", {}, {}, 101);
    const Transform t;
    lake.components["Transform"] = jage::schema::to_json(*jage::schema::find_type("Transform"), &t);
    wa::Water body;
    body.size = {20, 2, 20};
    lake.components["Water"] = jage::schema::to_json(*jage::schema::find_type("Water"), &body);
    lake.components["Water"].set("flow_field", jage::core::json::Value(entry.id.str()));
    JAGE_CHECK(scene.save(dir, issues));
    sc::WorldGrid grid;
    grid.cell = 64;
    grid.count_x = grid.count_z = 1;
    auto slot = st::ChunkSlot::cell(grid, 0, 0);
    slot.root = root.get();
    std::vector<std::uint8_t> visual, simulation;
    st::ClientStats cs;
    st::PackageStats ss;
    sc::Document chunk;
    JAGE_CHECK(chunk.load(dir, issues) && st::bake_client_package(chunk, dir, slot, visual, cs, issues));
    JAGE_CHECK(scene.load(dir, issues) && st::bake_server_package(scene, dir, slot, simulation, ss, issues));
    const auto check = [](e::World& world) {
        wa::SurfaceSample sample;
        const auto current = [&](float vx, float vz) {
            return wa::sample_water(world, {}, 30, 30, sample) && sample.velocity.x == vx && sample.velocity.z == vz;
        };
        JAGE_CHECK(current(4, 1));
        const auto lake_id = sample.surface;
        const auto original = wa::flow_field(world, lake_id);
        JAGE_CHECK(original && original->field.cells.size() == 2 && original->field.cells[1].turbulence == 0.75f);
        if (!original) return;
        JAGE_CHECK(wa::set_flow_field(world, lake_id, {{-5, -5}, {5, 5}, 1, 1, {{-3, 0, 0}}}) && current(-3, 0));
        wa::clear_flow_field(world, lake_id);
        JAGE_CHECK(current(4, 1) && wa::flow_field(world, lake_id) == original);
    };
    {
        e::World world;
        sc::SceneManager scenes(world, project);
        const auto pending = scenes.load_async("main", sc::LoadMode::Additive, false);
        scenes.wait(pending);
        JAGE_CHECK(scenes.allow_activation(pending));
        scenes.sync();
        check(world);
        const auto origin = world.create<sc::SceneOrigin>();
        const auto authored = jage::core::geo::to_ecef({52, 4, 0});
        const auto shifted = jage::core::geo::to_ecef({52, 4.5, 0});
        auto& row = *world.get<sc::SceneOrigin>(origin);
        row.frame_ecef = {authored.x, authored.y, authored.z};
        row.ecef = {shifted.x, shifted.y, shifted.z};
        wa::SurfaceSample sample;
        const auto from = jage::core::geo::enu_frame_at(authored), to = jage::core::geo::enu_frame_at(shifted);
        const auto centre = jage::core::geo::transfer(from, to, {});
        const auto speed = jage::core::geo::rotate(jage::core::geo::transfer_rotation(from, to), {4, 0, 1});
        e::Query bodies(world, e::QueryDesc{{e::type_id<Transform>(), e::type_id<wa::Water>()}, {}, {}, {}, true});
        for (auto& chunk_row : bodies.chunks()) for (auto& tr : chunk_row.get<Transform>()) {
            tr.position = {static_cast<float>(centre.x), static_cast<float>(centre.y), static_cast<float>(centre.z)};
            JAGE_CHECK(wa::sample_water(world, tr.position, 0, 30, sample));
            JAGE_CHECK(std::fabs(static_cast<double>(sample.velocity.x) - speed.x) < 0.002 && std::fabs(static_cast<double>(sample.velocity.z) - speed.z) < 0.002);
        }
    }
    file.pop_back();
    JAGE_CHECK(p::write_file(path, file));
    sc::Document broken;
    std::vector<std::uint8_t> bad;
    JAGE_CHECK(broken.load(dir, issues) && !st::bake_client_package(broken, dir, slot, bad, cs, issues) && !issues.empty());
    e::World client, server;
    std::vector<e::Entity> rows;
    {
        st::ClientPackage c;
        st::ServerPackage s;
        JAGE_CHECK(st::decode_client_package(visual, c, error) && st::commit_client_package(client, c, rows, error));
        JAGE_CHECK(st::decode_server_package(simulation, s, error) && st::commit_server_package(server, s, rows, error));
    }
    check(client);
    check(server);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const auto dev = jage::test::create_native_device("jage-asset-water", true);
    if (!dev) return;
    rn::Renderer renderer(*dev);
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    wa::attach_renderer(renderer);
    add_camera(client);
    rn::RenderSettings settings;
    settings.width = 160;
    settings.height = 90;
    std::vector<std::uint8_t> image;
    JAGE_CHECK(renderer.render_to_image(client, settings, image, error));
    JAGE_CHECK(wa::render_stats(renderer).flow_fields == 1 && wa::render_stats(renderer).flow_uploads == 1);
    JAGE_CHECK(renderer.render_to_image(client, settings, image, error));
    JAGE_CHECK(wa::render_stats(renderer).flow_fields == 1 && wa::render_stats(renderer).flow_uploads == 1);
    wa::detach_renderer(renderer);
}

JAGE_TEST(material, a_streamed_lake_and_river_draw_and_both_packages_answer_samples) {
    namespace st = jage::streaming;
    namespace sc = jage::scene;
    namespace sp = jage::spline;
    wa::link_water_components();
    sp::link_spline_components();
    st::link_streaming_components();
    const auto put = [](sc::Entity& row, const char* name, const auto& value) {
        row.components[name] = jage::schema::to_json(*jage::schema::find_type(name), &value);
    };
    sc::WorldGrid grid;
    grid.cell = 64;
    grid.count_x = grid.count_z = 1;
    const auto slot = st::ChunkSlot::cell(grid, 0, 0);
    e::World client, server;
    std::vector<e::Entity> bodies;
    for (const bool visual : {false, true}) {
        sc::Document doc;
        Transform pose;
        pose.position = {-6, 0, 0};
        sc::Entity& lake = doc.create("lake", {}, {}, 101);
        put(lake, "Transform", pose);
        wa::Water body;
        body.size = {8, 2, 12};
        put(lake, "Water", body);
        wa::LakeOutline shore;
        shore.points = {{-4,-6},{4,-6},{4,1},{1,1},{1,6},{-4,6}};
        put(lake, "LakeOutline", shore);
        sc::Entity& river = doc.create("river", {}, {}, 102);
        pose.position = {5, 1, 0};
        put(river, "Transform", pose);
        sp::Spline path;
        path.points.clear();
        path.points.push_back({0, 0, -8});
        path.points.push_back({0, 0, 8});
        put(river, "Spline", path);
        put(river, "SplineSweep", sp::SplineSweep{});
        body.kind = wa::WaterKind::River;
        body.flow_speed = 2;
        put(river, "Water", body);
        std::string error;
        std::vector<std::uint8_t> bytes;
        std::vector<sc::Issue> issues;
        std::vector<e::Entity> rows;
        if (visual) {
            st::ClientStats stats;
            st::ClientPackage pkg;
            JAGE_CHECK(st::bake_client_package(doc, "shore", slot, bytes, stats, issues) &&
                       st::decode_client_package(bytes, pkg, error) && st::commit_client_package(client, pkg, rows, error));
        } else {
            st::PackageStats stats;
            st::ServerPackage pkg;
            JAGE_CHECK(st::bake_server_package(doc, "shore", slot, bytes, stats, issues) &&
                       st::decode_server_package(bytes, pkg, error) && st::commit_server_package(server, pkg, rows, error));
        }
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        for (const auto& issue : issues) std::printf("    %s\n", issue.message.c_str());
        e::World& world = visual ? client : server;
        if (visual) bodies = rows;
        JAGE_CHECK(rows.size() == 2);
        wa::SurfaceSample left, right;
        JAGE_CHECK(wa::sample_water(world, {-6, 0.5f, 0}, 30, 30, left));
        JAGE_CHECK(!wa::sample_water(world, {-3, 0.5f, 4}, 30, 30, right));
        JAGE_CHECK(wa::sample_water(world, {5, 0.5f, 0}, 30, 30, right));
        JAGE_CHECK(left.surface != right.surface && right.velocity.z > 1.9f);
    }
    const auto dev = jage::test::create_native_device("jage-streamed-water", true);
    if (!dev) return;
    rn::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    wa::attach_renderer(renderer);
    rn::link_renderer_components();
    const auto camera = client.create<Transform, rn::Camera>();
    client.get<Transform>(camera)->position = {0, 20, 20};
    client.get<Transform>(camera)->rotation = {-0.38268343f, 0, 0, 0.92387953f};
    client.get<rn::Camera>(camera)->main = true;
    rn::RenderSettings settings;
    settings.width = 320;
    settings.height = 180;
    std::vector<std::uint8_t> image;
    for (int i = 0; i < 2; ++i) JAGE_CHECK(renderer.render_to_image(client, settings, image, error));
    JAGE_CHECK(wa::render_stats(renderer).surfaces == 2 && wa::render_stats(renderer).pipelines);
    for (const auto entity : bodies) {
        client.set_enabled(entity, false);
        std::vector<std::uint8_t> one;
        JAGE_CHECK(renderer.render_to_image(client, settings, one, error));
        JAGE_CHECK(wa::render_stats(renderer).surfaces == 1 && one != image);
        client.set_enabled(entity, true);
    }
    wa::detach_renderer(renderer);
}

// Acceptance: water is a material type: JAGE/Water is a library shader with its program, a lake and the ocean draw with it, a
// frame of one moment is the same bits twice, and the depth pre-pass runs.
JAGE_TEST(material, water_is_a_material_and_draws_deterministically) {
    const jage::test::QuietDevices quiet;  // the front depth buffer keeps its state between frames: no layer message
    rn::RuntimeMaterial m(rn::kJageWater);
    JAGE_CHECK(m.set_float("_Clarity", 3) && m.set_int("_Kind", 2) && m.set_color("_DeepColor", {0.1f, 0.2f, 0.3f, 1}));
    JAGE_CHECK(rn::Renderer::program_of(rn::kJageWater) == rn::Renderer::kWaterProgram);
    JAGE_CHECK(rn::Renderer::program_reads_scene_depth(rn::Renderer::kWaterProgram) && rn::Renderer::program_reads_scene_color(rn::Renderer::kWaterProgram));
    const rn::MaterialRecord rec = rn::water_record(m.asset().water);
    JAGE_CHECK(rec.bytes.size() == sizeof(rn::GpuWaterSurface));
    // the colour pass's own-ripple rows: 10 (scale rounded, band, half size) and 11 (the stretches of the sides another body meets)
    rn::RuntimeMaterial own(rn::kJageWater);
    JAGE_CHECK(own.set_float("_RippleScale", 2.6f) && own.set_float("_RippleEdge", 12) && own.set_vector("_RippleHalf", {40, 25, 0, 0}) && own.set_vector("_RippleSides", {4095, 0, 0, 409800}));
    const rn::MaterialRecord own_rec = rn::water_record(own.asset().water);
    float rows[8] = {};
    if (own_rec.bytes.size() >= 192) std::memcpy(rows, own_rec.bytes.data() + 160, sizeof rows);
    std::printf("record rows 10 and 11: %g %g %g %g, %g %g %g %g\n", static_cast<double>(rows[0]), static_cast<double>(rows[1]), static_cast<double>(rows[2]), static_cast<double>(rows[3]),
                static_cast<double>(rows[4]), static_cast<double>(rows[5]), static_cast<double>(rows[6]), static_cast<double>(rows[7]));
    JAGE_CHECK(own_rec.bytes.size() == sizeof(rn::GpuWaterSurface) && rows[0] == 3 && rows[1] == 12 && rows[2] == 40 && rows[3] == 25 && rows[4] == 4095 && rows[5] == 0 && rows[6] == 0 && rows[7] == 409800);
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-material-test", true);
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    wa::link_water_components();
    add_camera(w);
    rn::RenderSettings s;
    s.width = 96;
    s.height = 54;
    s.time_seconds = 3;
    std::vector<std::uint8_t> a, b, c;
    // a renderer that has drawn no water has built none of its shaders or pipelines (every CLI and player renderer carries the source)
    JAGE_CHECK(r.render_to_image(w, s, a, error));
    JAGE_CHECK(!wa::render_stats(r).pipelines);
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    w.get<Transform>(oe)->position = {0, -1, 0};
    const e::Entity lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, 2, 0};
    w.get<wa::Water>(lake)->size = {20, 2, 20};
    // the first frame makes the runtime materials; the next ones draw them
    JAGE_CHECK(r.render_to_image(w, s, a, error) && r.render_to_image(w, s, b, error) && r.render_to_image(w, s, c, error));
    JAGE_CHECK(b == c);
    JAGE_CHECK(wa::render_stats(r).surfaces == 2 && wa::render_stats(r).pipelines);
    JAGE_CHECK(r.water_frame().front_depth != 0 && r.water_frame().cascades == 3);
    wa::detach_renderer(r);
}

namespace {
// 20 m up, looking 45 degrees down: the centre ray meets the sea 20 m ahead, at (0, 0, -20)
void add_lights_camera(e::World& w) {
    wa::link_water_components();
    rn::link_renderer_components();
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 20, 0};
    w.get<Transform>(cam)->rotation = {-0.38268343f, 0, 0, 0.92387953f};
    w.get<rn::Camera>(cam)->main = true;
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
}
rn::RenderSettings lights_settings() {
    rn::RenderSettings s;
    s.width = 128;
    s.height = 72;
    s.time_seconds = 4;
    return s;
}
}  // namespace

// Acceptance (manual 37, "Rain rings"): rain draws rings on a lake, each impact on it lies on its surface, and a roof or the switch leaves
// the picture of the dry lake.
JAGE_TEST(rain, rain_rings_a_lake_and_a_roof_keeps_it_smooth) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-rain-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    jage::weather::attach_renderer(r);
    {
        e::World w;
        wa::link_water_components();
        const jage::weather::StageEntities st = jage::weather::build_stage(r, w, 10, jage::weather::WeatherPreset::Rain, jage::weather::CloudTier::Layer);
        jage::weather::Weather& we = *w.get<jage::weather::Weather>(st.weather);
        jage::weather::make_custom(we);
        we.rain = 1;
        we.wind_speed = we.gustiness = 0;
        // 0.6 m over the lake: a pixel resolves the rings, which from afar only roughen the mirror
        w.get<Transform>(st.camera)->position = {0, 1.6f, 0};
        w.get<Transform>(st.camera)->rotation = look_along(0, -1, -1);
        // the stage's block, a roof far off until it is needed
        rn::MeshRenderer block;
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>(), e::type_id<Transform>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks()) for (std::size_t i = 0; i < v.count; ++i) if (v.get<Transform>()[i].position.x == -14.0f) block = v.get<rn::MeshRenderer>()[i];
        }
        const e::Entity roof = w.create<Transform, rn::MeshRenderer>();
        *w.get<rn::MeshRenderer>(roof) = block;
        w.get<Transform>(roof)->position = {0, 6, 0};
        w.get<Transform>(roof)->scale = {60, 0.2f, 60};
        w.set_enabled(roof, false);
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {0, 0, 0};
        w.get<wa::Water>(lake)->size = {80, 2, 80};
        rn::RenderSettings s;
        s.width = 640;
        s.height = 360;
        s.post = false;
        s.time_seconds = 20;
        s.rain_drops = false;
        std::vector<float> px;
        const auto frames = [&](int n) {
            for (int f = 0; f < n; ++f) {
                s.time_seconds += 1.0 / 60.0;
                if (!r.render_to_float(w, s, px, error)) return false;
            }
            return true;
        };
        const auto green = [&](const std::vector<float>& p, std::uint32_t x, std::uint32_t y) { return static_cast<double>(p[(static_cast<std::size_t>(y) * s.width + x) * 4 + 1]); };
        // the lake in the lower half: how far neighbouring pixels stand apart, and how far one picture stands from another, in parts of its light
        const auto relief = [&](const std::vector<float>& p) {
            double sum = 0, light = 0;
            for (std::uint32_t y = s.height / 2; y < s.height; ++y)
                for (std::uint32_t x = 1; x < s.width; ++x) { sum += std::fabs(green(p, x, y) - green(p, x - 1, y)); light += green(p, x, y); }
            return sum / std::max(light, 1e-9);
        };
        const auto apart = [&](const std::vector<float>& p, const std::vector<float>& of) {
            double sum = 0, light = 0;
            for (std::uint32_t y = s.height / 2; y < s.height; ++y)
                for (std::uint32_t x = 0; x < s.width; ++x) { sum += std::fabs(green(p, x, y) - green(of, x, y)); light += green(of, x, y); }
            return sum / std::max(light, 1e-9);
        };
        // one moment with the rain's impacts and without
        std::vector<float> rained, still;
        const auto pair = [&] {
            const bool drawn = frames(1);
            rained = px;
            s.rain_impacts = false;
            const bool again = r.render_to_float(w, s, px, error);
            still = px;
            s.rain_impacts = true;
            return drawn && again;
        };
        JAGE_CHECK(frames(10));
        std::size_t on = 0, off_level = 0;
        for (const jage::weather::RainImpact& h : jage::weather::rain_impacts(r)) {
            if (!h.water) continue;
            ++on;
            if (std::fabs(h.position[1] - 1) > 0.02 || h.normal.y != 1) ++off_level;
        }
        const std::uint32_t counted = jage::weather::render_stats(r).rain_impacts_water;
        JAGE_CHECK(pair());
        const double rings = relief(rained), smooth = relief(still), open = apart(rained, still);
        // the rings spread the sun's image: its light over the still lake's own, and what they move of it, counted where it leaves and where it arrives
        std::vector<double> lake_light;
        for (std::uint32_t y = s.height / 2; y < s.height; ++y) for (std::uint32_t x = 0; x < s.width; ++x) lake_light.push_back(green(still, x, y));
        std::nth_element(lake_light.begin(), lake_light.begin() + static_cast<std::ptrdiff_t>(lake_light.size() / 2), lake_light.end());
        const double level = lake_light[lake_light.size() / 2];
        double sun = 0, light = 0;
        for (const double v : lake_light) { light += v; if (v > 2 * level) sun += v - level; }
        const double spread = open * light / std::max(sun, 1e-9);
        w.set_enabled(roof, true);
        JAGE_CHECK(frames(40) && pair());
        const double covered = apart(rained, still);
        std::printf("    a lake in the rain: %zu impacts of a frame on it, %zu off its level; neighbouring pixels stand %.4f apart, %.4f without the switch; the switch changes %.4f of the light, %.2f of the sun's image, %.5f under a roof\n", on, off_level, rings, smooth, open, spread, covered);
        JAGE_CHECK(on > 20 && on == counted && off_level == 0);
        JAGE_CHECK(sun > 0 && spread > 1 && rings > smooth && covered < 0.02 * open);  // half of the image at least; under a brighter sky the lake's light hides it
    }
    jage::weather::detach_renderer(r);
    wa::detach_renderer(r);
}

// Bug: a world whose only Water entity was disabled still built the water pipelines and ran the cascades for it.
JAGE_TEST(material, a_disabled_lake_builds_no_water_pipelines_until_it_is_enabled_again) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-disabled-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    wa::link_water_components();
    add_camera(w);
    const e::Entity lake = w.create<Transform, wa::Water>();
    w.get<wa::Water>(lake)->size = {20, 2, 20};
    w.set_enabled(lake, false);
    rn::RenderSettings s;
    s.width = 96;
    s.height = 54;
    s.time_seconds = 3;
    std::vector<std::uint8_t> a;
    JAGE_CHECK(r.render_to_image(w, s, a, error) && r.render_to_image(w, s, a, error));
    JAGE_CHECK(!wa::render_stats(r).pipelines);
    w.set_enabled(lake, true);
    JAGE_CHECK(r.render_to_image(w, s, a, error) && r.render_to_image(w, s, a, error) && wa::render_stats(r).pipelines);
}

// Acceptance: the water takes the scene's spot and point lights: a Spot light pointing down at the sea brightens the water inside its cone, and
// the water outside it keeps the bits of the frame without the light; the same light with an empty layer mask leaves the frame's bits.
JAGE_TEST(lights, a_spot_light_lights_the_sea_inside_its_cone) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-lights-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    add_lights_camera(w);
    const rn::RenderSettings s = lights_settings();
    std::vector<std::uint8_t> dark, lit, masked;
    // the first frame makes the runtime materials
    JAGE_CHECK(r.render_to_image(w, s, dark, error) && r.render_to_image(w, s, dark, error));
    // 12 m above the point the centre ray meets, pointing straight down (JAGE's -z turned to -y): a 40 degree cone
    const e::Entity le = add_light(w, rn::LightKind::Spot, {0, 12, -20}, {-0.70710678f, 0, 0, 0.70710678f}, 400);
    w.get<rn::Light>(le)->range = 30;
    w.get<rn::Light>(le)->spot_angle = 40;
    JAGE_CHECK(r.render_to_image(w, s, lit, error));
    w.get<rn::Light>(le)->layers = 0;
    JAGE_CHECK(r.render_to_image(w, s, masked, error));
    JAGE_CHECK(dark.size() == lit.size() && dark.size() == std::size_t{s.width} * s.height * 4);
    if (dark.size() != lit.size() || dark.size() != std::size_t{s.width} * s.height * 4) return;
    // the frame's centre, inside the cone, and its top corners, the sea far outside it
    const double inside_dark = window_mean(dark, s.width, 56, 28, 16), inside_lit = window_mean(lit, s.width, 56, 28, 16);
    std::printf("centre: %.2f without the light, %.2f with it, %.2f with its layer mask empty\n", inside_dark, inside_lit, window_mean(masked, s.width, 56, 28, 16));
    JAGE_CHECK(inside_lit > inside_dark + 20);
    bool corners_same = true;
    for (std::uint32_t y = 0; y < 12; ++y)
        for (std::uint32_t x = 0; x < s.width; ++x)
            if (x < 12 || x >= s.width - 12)
                for (std::uint32_t c = 0; c < 4; ++c) corners_same = corners_same && dark[(std::size_t{y} * s.width + x) * 4 + c] == lit[(std::size_t{y} * s.width + x) * 4 + c];
    JAGE_CHECK(corners_same);
    JAGE_CHECK(masked == dark);
    wa::detach_renderer(r);
}

// Acceptance (review): the water takes a point light's shadow: a box 6 m over the sea under a shadowed Point light leaves the sea under
// it darker than the light leaves it without the box, the window seen past the box's front.
JAGE_TEST(lights, a_shadowed_point_light_leaves_the_sea_under_a_caster_dark) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-light-shadow-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    add_lights_camera(w);
    jage::csg::link_csg_components();
    const rn::RenderSettings s = lights_settings();
    std::vector<std::uint8_t> dark, lit, shadowed;
    JAGE_CHECK(r.render_to_image(w, s, dark, error) && r.render_to_image(w, s, dark, error));
    // 12 m above the point the centre ray meets; its shadow of the box below covers the sea 39.8 to 51.3 degrees under the camera's horizon
    const e::Entity le = add_light(w, rn::LightKind::Point, {0, 12, -20}, {0, 0, 0, 1}, 400);
    w.get<rn::Light>(le)->range = 30;
    w.get<rn::Light>(le)->shadows = true;
    JAGE_CHECK(r.render_to_image(w, s, lit, error));
    // a 4 m box from 6 to 8 m up: its front edge 37.9 degrees under the horizon, above the window at 45
    const e::Entity box = w.create<Transform, jage::csg::CsgBody>();
    w.get<Transform>(box)->position = {0, 7, -20};
    w.get<jage::csg::CsgBody>(box)->source.kind = jage::csg::CsgShapeKind::Box;
    w.get<jage::csg::CsgBody>(box)->source.size = {4, 2, 4};
    jage::csg::update(w, true);
    jage::csg::sync_render(r, w);
    JAGE_CHECK(r.render_to_image(w, s, shadowed, error) && r.render_to_image(w, s, shadowed, error));
    JAGE_CHECK(dark.size() == lit.size() && dark.size() == shadowed.size() && dark.size() == std::size_t{s.width} * s.height * 4);
    if (dark.size() != lit.size() || dark.size() != shadowed.size() || dark.size() != std::size_t{s.width} * s.height * 4) return;
    const double d = window_mean(dark, s.width, 60, 32, 8), l = window_mean(lit, s.width, 60, 32, 8), sh = window_mean(shadowed, s.width, 60, 32, 8);
    std::printf("under the box: %.2f without the light, %.2f lit, %.2f in the box's shadow\n", d, l, sh);
    JAGE_CHECK(l > d + 20);
    JAGE_CHECK(sh < d + 0.25 * (l - d));
    jage::csg::release(w);
    wa::detach_renderer(r);
}

// Acceptance (review): the sun's and an additional light's glint rise with Schlick's Fresnel over L.H from F0 0.02: mirrored into a camera 70 degrees
// from the vertical, a light glints by the direct light lobe's ratio (Zioma 2015: N.L over (L.H)^2, at least 1/4) times Schlick's rise over the one above.
JAGE_TEST(lights, the_glint_rises_by_schlicks_fresnel_at_grazing_angles) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-fresnel-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    rn::RenderSettings s;
    s.width = 64;
    s.height = 36;
    s.time_seconds = 4;
    constexpr double kGrazing = 70 * 3.14159265358979323846 / 180;
    // the mean over the frame of what a white light of intensity 1 mirrored about the calm sea into a camera at `theta` adds: its glint alone
    // on a sea without deep colour, scatter or foam; as an additional light the main light shines up from below and lights nothing
    auto glint = [&](double theta, bool sun) {
        e::World w;
        const e::Entity cam = w.create<Transform, rn::Camera>();
        w.get<Transform>(cam)->position = {0, static_cast<float>(60 * std::cos(theta)), static_cast<float>(-60 * std::sin(theta))};
        w.get<Transform>(cam)->rotation = look_along(0, -std::cos(theta), std::sin(theta));
        rn::Camera& c = *w.get<rn::Camera>(cam);
        c.main = true;
        c.fov = 4;
        c.near_plane = 1;
        const e::Entity oe = w.create<Transform, wa::Ocean>();
        wa::Ocean& oc = *w.get<wa::Ocean>(oe);
        oc.weather = wa::WeatherLink::Manual;
        oc.preset = wa::OceanPreset::Calm;
        oc.deep_color = {0, 0, 0, 1};
        oc.scatter_color = {0, 0, 0, 1};
        oc.foam = 0;
        oc.roughness = 0.5f;
        // no skybox: the reflection is the clear colour and the ambient flat, whatever the sun
        const e::Entity env = w.create<rn::Environment>();
        w.get<rn::Environment>(env)->ambient_mode = rn::AmbientMode::Flat;
        if (!sun) (void)add_light(w, rn::LightKind::Directional, {0, 0, 0}, look_along(0, 1, 0), 4);
        std::vector<float> base, lit;
        if (!r.render_to_float(w, s, base, error) || !r.render_to_float(w, s, base, error)) return 0.0;
        (void)add_light(w, rn::LightKind::Directional, {0, 0, 0}, look_along(0, -std::cos(theta), -std::sin(theta)), 1);
        if (!r.render_to_float(w, s, lit, error) || lit.size() != base.size()) return 0.0;
        double sum = 0;
        for (std::size_t i = 0; i < lit.size(); ++i) if ((i & 3) != 3) sum += static_cast<double>(lit[i] - base[i]);
        return sum / (static_cast<double>(lit.size()) * 0.75);
    };
    const double loh = std::cos(kGrazing), x = 1 - loh;
    const double lobe = loh / std::max(0.25, loh * loh), schlick = (0.02 + 0.98 * x * x * x * x * x) / 0.02;
    for (const bool sun : {true, false}) {
        const double above = glint(0, sun), grazing = glint(kGrazing, sun);
        std::printf("%s: glint %.4f from straight above, %.4f at 70 degrees: %.2f times, the lobe alone %.2f, with Schlick's Fresnel %.2f\n", sun ? "the sun" : "an additional light", above, grazing,
                    grazing / std::max(above, 1e-9), lobe, lobe * schlick);
        JAGE_CHECK(above > 0.01);
        JAGE_CHECK(std::fabs(grazing / std::max(above, 1e-9) / (lobe * schlick) - 1) < 0.15);
    }
    wa::detach_renderer(r);
}

// Bug: without light cells the open sea mirrored 0.65 of its sky at R.y 0.2 and half of it at the horizon; the diffuse keeps 1.
JAGE_TEST(material, the_open_sea_without_light_cells_mirrors_its_whole_sky) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-no-gi-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    // the mean colour of a calm, mirror-smooth sea seen at R.y `ry`, its body lit by the flat ambient, the sky reflected at `reflection` intensity
    const auto sea = [&](double ry, rn::SceneClipmapTier tier, float reflection) {
        e::World w;
        const double across = std::sqrt(1 - ry * ry);
        const e::Entity cam = w.create<Transform, rn::Camera>();
        w.get<Transform>(cam)->position = {0, static_cast<float>(60 * ry), static_cast<float>(60 * across)};
        w.get<Transform>(cam)->rotation = look_along(0, -ry, -across);
        rn::Camera& c = *w.get<rn::Camera>(cam);
        c.main = true; c.fov = 2; c.near_plane = 1;
        const e::Entity oe = w.create<Transform, wa::Ocean>();
        wa::Ocean& oc = *w.get<wa::Ocean>(oe);
        oc.weather = wa::WeatherLink::Manual;
        oc.preset = wa::OceanPreset::Custom;
        oc.wind_speed = 0.5f; oc.fetch_km = 1; oc.detail = 0;
        oc.deep_color = {0.2f, 0.3f, 0.4f, 1};
        oc.scatter_color = {0, 0, 0, 1};
        oc.foam = 0;
        oc.roughness = 0;
        const e::Entity env = w.create<rn::Environment>();
        r.bind_skybox(7001, rn::default_sky());
        rn::Environment& en = *w.get<rn::Environment>(env);
        en.skybox.id = 7001;
        en.ambient_mode = rn::AmbientMode::Flat;
        en.ambient_sky_color = {0.2f, 0.2f, 0.2f, 1};
        en.reflection_intensity = reflection;
        rn::RenderSettings s;
        s.width = 64; s.height = 36; s.time_seconds = 4; s.post = false;
        s.scene_clipmap = tier;
        std::vector<float> px;
        double sum = 0;
        for (int f = 0; f < 3; ++f) if (!r.render_to_float(w, s, px, error)) return -1.0;
        for (std::size_t i = 0; i < px.size(); ++i) if ((i & 3) != 3) sum += static_cast<double>(px[i]);
        return sum / (static_cast<double>(px.size()) * 0.75);
    };
    for (const double ry : {0.2, 0.02}) {
        const double off = sea(ry, rn::SceneClipmapTier::Off, 1), off_body = sea(ry, rn::SceneClipmapTier::Off, 0);
        const double no_gi = sea(ry, rn::SceneClipmapTier::High, 1), no_gi_body = sea(ry, rn::SceneClipmapTier::High, 0);
        const double visibility = (no_gi - no_gi_body) / (off - off_body);
        std::printf("sea at R.y %.2f: Off %.5f (body %.5f), no GI %.5f (body %.5f): sky reflection %.4f of Off's\n", ry, off, off_body, no_gi, no_gi_body, visibility);
        JAGE_CHECK(off > off_body && off_body > 0);
        JAGE_CHECK(no_gi_body == off_body);
        JAGE_CHECK(std::fabs(visibility - 1) < 0.01);
    }
    wa::detach_renderer(r);
}

// A lake under the open sky seen from a man's height, its bed 6 m down: the light cells around the camera end some 60 m out, and the lake shows
// no line there; it is the lake without cells at every distance, by the pixel and by the vertex. Under a roof its mirror stays dark.
JAGE_TEST(material, the_open_lake_keeps_its_sky_where_the_light_cells_end) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-cells-edge-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    rn::GpuMaterial grey;
    grey.sampler = r.textures().sampler();
    grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.3f;
    r.bind_mesh(42951, r.meshes().add_primitive("water-cells/box", rn::make_cube(1)));
    r.bind_material(42952, r.materials().add("water-cells/grey", grey, "Lit", false, false));
    r.bind_skybox(7001, rn::default_sky());
    constexpr std::uint32_t kW = 64, kH = 360;
    // the mean light of every row's middle, the lake lit by the sky alone
    const auto rows = [&](rn::WaterSurfaceDetail detail, bool cells, bool roof) {
        std::vector<double> out;
        e::World w;
        const auto box = [&](jage::schema::Vec3 at, jage::schema::Vec3 size) {
            const e::Entity b = w.create<Transform, rn::MeshRenderer>();
            w.get<Transform>(b)->position = at;
            w.get<Transform>(b)->scale = size;
            w.get<rn::MeshRenderer>(b)->mesh.id = 42951;
            w.get<rn::MeshRenderer>(b)->material.id = 42952;
        };
        box({0, -6.5f, 0}, {500, 1, 500});
        if (roof) box({0, 5, -24}, {80, 1, 80});
        const e::Entity cam = w.create<Transform, rn::Camera>();
        w.get<Transform>(cam)->position = {0, 1.7f, 0};
        w.get<Transform>(cam)->rotation = look_along(0.31, -0.06, -0.95);
        rn::Camera& c = *w.get<rn::Camera>(cam);
        c.main = true; c.fov = 12; c.near_plane = 0.1f;
        const e::Entity le = w.create<Transform, wa::Water>();
        w.get<Transform>(le)->position = {0, -3, 0};
        wa::Water& l = *w.get<wa::Water>(le);
        l.size = {480, 6, 480};
        l.ripple_strength = 0; l.foam = 0; l.flow_foam = 0; l.roughness = 0;
        rn::Environment& en = *w.get<rn::Environment>(w.create<rn::Environment>());
        en.skybox.id = 7001;
        en.ambient_mode = rn::AmbientMode::Flat;
        en.ambient_sky_color = {0.2f, 0.2f, 0.2f, 1};
        en.dynamic_gi = cells;
        rn::RenderSettings s;
        s.width = kW; s.height = kH; s.time_seconds = 4; s.post = false; s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
        s.water_weather_tier = rn::WaterWeatherTier::High;
        s.water_surface_detail = detail;
        s.scene_clipmap = cells ? rn::SceneClipmapTier::High : rn::SceneClipmapTier::Off;
        std::uint32_t settled = 0;
        if (cells && !rn::settle_clipmap(r, w, s, 1200, settled, error)) return out;
        std::vector<float> px;
        for (int f = 0; f < 3; ++f) if (!r.render_to_float(w, s, px, error)) return out;
        for (std::uint32_t y = 0; y < kH; ++y) {
            double sum = 0;
            for (std::uint32_t x = 0; x < kW; ++x) for (std::uint32_t k = 0; k < 3; ++k) sum += static_cast<double>(px[(static_cast<std::size_t>(y) * kW + x) * 4 + k]);
            out.push_back(sum / (3.0 * kW));
        }
        return out;
    };
    const double fl = kH * 0.5 / std::tan(6 * 3.14159265358979 / 180), pitch = std::atan(0.06 / std::hypot(0.31, 0.95));
    for (const rn::WaterSurfaceDetail detail : {rn::WaterSurfaceDetail::Full, rn::WaterSurfaceDetail::Low}) {
        const std::vector<double> open = rows(detail, false, false), lake = rows(detail, true, false), covered = rows(detail, true, true);
        JAGE_CHECK(open.size() == kH && lake.size() == kH && covered.size() == kH);
        if (open.size() != kH || lake.size() != kH || covered.size() != kH) break;
        double least = 9, most = 0, step = 0, last = 0, roof = 0;
        std::uint32_t count = 0;
        for (std::uint32_t y = 0; y < kH; ++y) {
            const double angle = std::atan((y + 0.5 - kH * 0.5) / fl) + pitch, distance = angle > 0 ? 1.7 / std::tan(angle) : 1e9;
            if (distance < 14 || distance > 140) continue;
            const double share = lake[y] / open[y];
            least = std::min(least, share);
            most = std::max(most, share);
            if (count++ != 0) step = std::max(step, std::fabs(share / last - 1));
            last = share;
            if (distance < 30) roof = std::max(roof, covered[y] / open[y]);
        }
        std::printf("    %s: from 14 to 140 m the lake with cells is %.4f to %.4f of the lake without, by %.4f from row to row at most (%u rows); under a roof %.3f at most\n",
                    detail == rn::WaterSurfaceDetail::Low ? "by the vertex" : "by the pixel", least, most, step, count, roof);
        JAGE_CHECK(count > 100 && least > 0.97 && most < 1.03 && step < 0.01 && roof < 0.6);
    }
    wa::detach_renderer(r);
}

namespace {
// the mean light of a narrow view `degrees` over (or under) the horizon across a lake without ripples, the sky mirrored at `reflection`
double lake_light(rn::Renderer& r, rn::WaterWeatherTier tier, rn::SceneClipmapTier cells, double degrees, float roughness, float reflection) {
    e::World w;
    const double a = degrees * 3.14159265358979 / 180, x = 0.31, z = -std::sqrt(1 - x * x);
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 1.7f, 0};
    w.get<Transform>(cam)->rotation = look_along(x * std::cos(a), std::sin(a), z * std::cos(a));
    rn::Camera& c = *w.get<rn::Camera>(cam);
    c.main = true; c.fov = 1; c.near_plane = 0.1f;
    const e::Entity le = w.create<Transform, wa::Water>();
    w.get<Transform>(le)->position = {0, -3, 0};
    wa::Water& l = *w.get<wa::Water>(le);
    l.size = {480, 6, 480};
    l.ripple_strength = 0; l.foam = 0; l.flow_foam = 0; l.roughness = roughness;
    rn::Environment& en = *w.get<rn::Environment>(w.create<rn::Environment>());
    en.skybox.id = 7001;
    en.ambient_mode = rn::AmbientMode::Flat;
    en.ambient_sky_color = {0.2f, 0.2f, 0.2f, 1};
    en.reflection_intensity = reflection;
    en.dynamic_gi = false;
    rn::RenderSettings s;
    s.width = 64; s.height = 36; s.time_seconds = 4; s.post = false; s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    s.water_weather_tier = tier;
    s.scene_clipmap = cells;
    std::string error;
    std::vector<float> px;
    for (int f = 0; f < 3; ++f) if (!r.render_to_float(w, s, px, error)) return -1.0;
    double sum = 0;
    for (std::size_t i = 0; i < px.size(); ++i) if ((i & 3) != 3) sum += static_cast<double>(px[i]);
    return sum / (static_cast<double>(px.size()) * 0.75);
}
// what the lake mirrors at an angle, its Fresnel share taken off
double lake_mirror(rn::Renderer& r, rn::WaterWeatherTier tier, rn::SceneClipmapTier cells, double degrees, float roughness) {
    const double grazing = 1 - std::sin(degrees * 3.14159265358979 / 180);
    return (lake_light(r, tier, cells, -degrees, roughness, 1) - lake_light(r, tier, cells, -degrees, roughness, 0)) / (0.02 + 0.98 * std::pow(grazing, 5));
}
}  // namespace

// Bug: a lake in a scene without light cells mirrored the low sky at half its brightness. Without the screen's mirror (Low) it still does:
// nothing there would show the bank and the trees that stand in that part of the sky.
JAGE_TEST(material, a_lake_without_light_cells_mirrors_the_low_sky_as_bright_as_it_is) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-no-cells-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    r.bind_skybox(7001, rn::default_sky());
    for (const auto& [tier, cells] : {std::pair{rn::WaterWeatherTier::Low, rn::SceneClipmapTier::Low}, std::pair{rn::WaterWeatherTier::High, rn::SceneClipmapTier::High}}) {
        for (const double degrees : {2.0, 5.0, 10.0}) {
            const double sky = lake_light(r, tier, cells, degrees, 0.05f, 1), lake = lake_mirror(r, tier, cells, degrees, 0.05f);
            std::printf("%s, %.0f degrees: the sky %.4f, the lake mirrors %.4f, %.3f of it\n", std::string(rn::water_weather_tier_name(tier)).c_str(), degrees, sky, lake, lake / sky);
            if (tier == rn::WaterWeatherTier::Low) JAGE_CHECK(sky > 0 && lake / sky > 0.4 && lake / sky < 0.7);
            else JAGE_CHECK(sky > 0 && lake / sky > 0.85 && lake / sky < 1.05);  // the smooth surface itself gives back 0.93
        }
    }
    wa::detach_renderer(r);
}

// A lake without ripples mirrors at every angle the sky that stands as high over the horizon, down to 3 degrees while it is smooth. A rough one
// reads no lower than 14.5 degrees, clear of the ground in the sky map's blurred mips.
JAGE_TEST(material, a_calm_lake_mirrors_the_low_sky_and_a_rough_one_no_ground) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-low-sky-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    r.bind_skybox(7001, rn::default_sky());
    constexpr auto kTier = rn::WaterWeatherTier::High;
    constexpr auto kNoCells = rn::SceneClipmapTier::Off;
    const auto light = [&](double degrees, float roughness, float reflection) { return lake_light(r, kTier, kNoCells, degrees, roughness, reflection); };
    const auto mirrored = [&](double degrees, float roughness) { return lake_mirror(r, kTier, kNoCells, degrees, roughness); };
    constexpr float kSmooth = 0.05f, kRough = 0.5f;
    const double sky[] = {light(3, kSmooth, 1), light(7, kSmooth, 1), light(20, kSmooth, 1)};
    const double smooth[] = {mirrored(3, kSmooth), mirrored(7, kSmooth), mirrored(20, kSmooth)}, rough[] = {mirrored(3, kRough), mirrored(7, kRough), mirrored(14, kRough)};
    const double at3 = smooth[0] / smooth[2] * sky[2] / sky[0], at7 = smooth[1] / smooth[2] * sky[2] / sky[1];
    std::printf("the sky %.4f %.4f %.4f at 3, 7 and 20 degrees; a smooth lake mirrors %.4f %.4f %.4f, %.3f and %.3f of what it should against 20 degrees; a rough one %.4f %.4f %.4f at 3, 7 and 14\n",
                sky[0], sky[1], sky[2], smooth[0], smooth[1], smooth[2], at3, at7, rough[0], rough[1], rough[2]);
    JAGE_CHECK(sky[0] > 0 && sky[2] > 0 && smooth[2] > 0);
    JAGE_CHECK(std::fabs(at3 - 1) < 0.08);
    JAGE_CHECK(std::fabs(at7 - 1) < 0.08);
    JAGE_CHECK(std::fabs(rough[0] / rough[2] - 1) < 0.03);
    JAGE_CHECK(std::fabs(rough[1] / rough[2] - 1) < 0.03);
    wa::detach_renderer(r);
}

// A red wall above the picture: the water's screen pass misses it, the traced reflections go on through the scene clipmap and find it.
JAGE_TEST(material, a_wall_outside_the_picture_shows_in_the_water_with_traced_reflections) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-traced-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    e::World w;
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 3, 0};
    w.get<Transform>(cam)->rotation = look_along(0, -std::sin(0.7), -std::cos(0.7));
    rn::Camera& c = *w.get<rn::Camera>(cam);
    c.main = true; c.fov = 20; c.near_plane = 0.1f;
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    wa::Ocean& oc = *w.get<wa::Ocean>(oe);
    oc.weather = wa::WeatherLink::Manual;
    oc.preset = wa::OceanPreset::Custom;
    oc.wind_speed = 0.5f; oc.fetch_km = 1; oc.detail = 0; oc.foam = 0; oc.roughness = 0;
    const e::Entity env = w.create<rn::Environment>();
    w.get<rn::Environment>(env)->ambient_mode = rn::AmbientMode::Flat;
    w.get<rn::Environment>(env)->dynamic_gi = true;
    rn::GpuMaterial red;
    red.sampler = r.textures().sampler();
    red.base_color[0] = 0.5f; red.base_color[1] = red.base_color[2] = 0;
    red.emission_color[0] = 4;
    const e::Entity wall = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(wall)->position = {0, 5.5f, -9};
    w.get<Transform>(wall)->scale = {12, 9, 0.5f};
    w.get<rn::MeshRenderer>(wall)->mesh.id = 58701;
    w.get<rn::MeshRenderer>(wall)->material.id = 58702;
    r.bind_mesh(58701, r.meshes().add_primitive("water-traced/wall", rn::make_cube(1)));
    r.bind_material(58702, r.materials().add("water-traced/red", red, "Lit", false, false));
    rn::RenderSettings s;
    s.width = 96; s.height = 64; s.time_seconds = 4; s.post = false;
    s.scene_clipmap = rn::SceneClipmapTier::High;
    s.reflections = rn::ReflectionsTier::Full;
    std::uint32_t settled = 0;
    JAGE_CHECK(rn::settle_clipmap(r, w, s, 1200, settled, error));
    const auto colour = [&](bool traced) {
        s.reflections_transparent = traced;
        std::vector<float> px;
        for (int f = 0; f < 4; ++f) if (!r.render_to_float(w, s, px, error)) return std::array<double, 2>{-1, -1};
        std::array<double, 2> sum{};
        for (std::size_t i = 0; i < px.size(); i += 4) { sum[0] += static_cast<double>(px[i]); sum[1] += static_cast<double>(px[i + 1]); }
        for (double& v : sum) v /= static_cast<double>(px.size() / 4);
        return sum;
    };
    if (r.stats().reflections.tier == rn::ReflectionsTier::Off) { std::printf("    no traced reflections here: %s\n", std::string(r.stats().reflections.reason).c_str()); wa::detach_renderer(r); return; }
    const std::array<double, 2> off = colour(false), on = colour(true);
    std::printf("    the water's red and green: %.4f %.4f without, %.4f %.4f with the trace\n", off[0], off[1], on[0], on[1]);
    JAGE_CHECK(on[0] > off[0] + 0.02 && std::fabs(on[1] - off[1]) < 0.25 * (on[0] - off[0]));
    wa::detach_renderer(r);
}

namespace {
// A valley along z, 40 m wide at the still water of y 0 and 6 m under it at its deepest, its sides rising 1.2 m a metre to 50 m.
float valley(std::int64_t qx, std::int64_t, const void*) { return static_cast<float>(std::clamp((std::fabs(static_cast<double>(qx) - 64) - 20) * 1.2, -6.0, 50.0)); }

// Its terrain, clay red, and a lake in it with a mirror's water, seen from 4 m up; a probe over the lake, its background blue.
struct ValleyTerrain {
    jage::terrain::WorldTiles tiles;
    std::unique_ptr<jage::terrain::TerrainRenderer> renderer;
    bool open(rn::Renderer& r, std::string& error) {
        jage::scene::WorldTerrain t;
        t.set = true; t.samples = 129; t.base = -10; t.quantum = 1.0 / 1024.0; t.layers = {"clay"};
        jage::scene::WorldGrid grid;
        grid.cell = 128; grid.count_x = 1; grid.count_z = 1;
        jage::terrain::TerrainMaterial clay;
        clay.color = {0.55f, 0.12f, 0.03f, 1};
        if (!tiles.open_function(t, grid, &valley, nullptr, error)) return false;
        renderer = jage::terrain::TerrainRenderer::create(r, tiles.terrain(), tiles.grid(), 1, clay, error);
        return renderer != nullptr;
    }
    bool rise(std::string& error) {
        jage::terrain::RenderTile tile;
        return tiles.bake(0, 0, tile, error) && renderer->add(std::move(tile), error);
    }
};
struct ValleyLake {
    e::World w;
    e::Entity cam, probe;
    explicit ValleyLake(bool dusk) {
        // at dusk along the valley, 4 degrees up
        (void)add_light(w, rn::LightKind::Directional, {}, dusk ? look_along(0.3, -0.07, -1) : look_along(0.6, -1, -0.3), dusk ? 0.3f : 2.0f);
        rn::Environment& en = *w.get<rn::Environment>(w.create<rn::Environment>());
        en.ambient_mode = rn::AmbientMode::Flat;
        en.ambient_sky_color = dusk ? jage::schema::Color{0.06f, 0.05f, 0.05f, 1} : jage::schema::Color{0.3f, 0.3f, 0.3f, 1};
        cam = w.create<Transform, rn::Camera>();
        w.get<Transform>(cam)->position = {64, 4, 64};
        w.get<Transform>(cam)->rotation = look_along(1, -std::tan(20 * 3.14159265 / 180), 0);
        rn::Camera& c = *w.get<rn::Camera>(cam);
        c.main = true; c.fov = 14; c.near_plane = 0.1f;
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {64, -3, 64};
        wa::Water& water = *w.get<wa::Water>(lake);
        water.size = {60, 6, 128};
        water.scatter = 0; water.foam = 0; water.roughness = 0; water.ripple_strength = 0;
        probe = w.create<Transform, rn::ReflectionProbe>();
        w.get<Transform>(probe)->position = {64, 3, 64};
        rn::ReflectionProbe& pr = *w.get<rn::ReflectionProbe>(probe);
        pr.type = rn::ReflectionProbeType::Realtime; pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing; pr.resolution = 128;
        pr.box_size = {200, 200, 200};
        pr.clear_flags = rn::ReflectionProbeClearFlags::SolidColor;
        pr.background = dusk ? jage::schema::Color{0, 0, 0.1f, 1} : jage::schema::Color{0, 0, 1, 1};
    }
};
rn::RenderSettings valley_settings(rn::WaterWeatherTier tier) {
    rn::RenderSettings s;
    s.width = 96; s.height = 54; s.msaa = 1; s.time_seconds = 4; s.post = false;
    s.water_weather_tier = tier;
    return s;
}
std::array<double, 3> mean_of(const std::vector<float>& px) {
    std::array<double, 3> sum{};
    for (std::size_t i = 0; i < px.size(); i += 4) for (std::size_t k = 0; k < 3; ++k) sum[k] += static_cast<double>(px[i + k]) / static_cast<double>(px.size() / 4);
    return sum;
}
}  // namespace

// Bug: a reflection probe's faces left the terrain out. A lake between two hills, seen from 4 m up so that every reflected ray meets the
// hill above the picture: the probe alone mirrors the hill and not its blue background, by day and at dusk, at Low and High.
JAGE_TEST(material, a_lake_between_two_hills_mirrors_them_from_its_probe) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-valley-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    {
        ValleyTerrain hills;
        JAGE_CHECK(hills.open(r, error) && hills.rise(error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); wa::detach_renderer(r); return; }
        for (const bool dusk : {false, true})
            for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::High}) {
                ValleyLake v(dusk);
                const rn::RenderSettings s = valley_settings(tier);
                rn::ReflectionProbeReadback read;
                std::vector<float> px;
                const auto seen = [&](std::uint32_t mask) {
                    v.w.get<rn::ReflectionProbe>(v.probe)->culling_mask = mask;
                    const auto request = r.render_reflection_probe(v.w, v.probe.id());
                    for (int f = 0; f < 4; ++f) JAGE_CHECK(r.render_to_float(v.w, s, px, error));
                    JAGE_CHECK(r.reflection_probe_finished(request) && r.read_reflection_probe(v.probe.id(), read) && read.has_content);
                    return mean_of(px);
                };
                const std::array<double, 3> bare = seen(0), full = seen(0xFFFFFFFFu);
                const std::array<float, 3> hill = rn::test::chain_texel(read, 1, 0.36f, 0), other = rn::test::chain_texel(read, -1, 0.36f, 0), sky = rn::test::chain_texel(read, 0, 1, 0);
                std::printf("    %s, %s: the water %.4f %.4f %.4f under the background alone, %.4f %.4f %.4f with the hills; the probe's hills %.3f %.3f %.3f and %.3f %.3f %.3f, above %.3f %.3f %.3f\n", dusk ? "dusk" : "day",
                            tier == rn::WaterWeatherTier::Low ? "Low" : "High", bare[0], bare[1], bare[2], full[0], full[1], full[2], double(hill[0]), double(hill[1]), double(hill[2]), double(other[0]), double(other[1]),
                            double(other[2]), double(sky[0]), double(sky[1]), double(sky[2]));
                JAGE_CHECK(sky[2] > 5 * sky[0] && hill[0] > 1.5f * hill[2] && other[0] > 1.5f * other[2]);
                JAGE_CHECK(bare[2] > 1.5 * bare[0] && full[2] < 0.5 * bare[2] && full[0] > bare[0] && full[0] > full[2]);
            }
    }
    wa::detach_renderer(r);
}

// A game writes the probe EveryFrame for one frame and Via Scripting from the next, and takes the picture as done fourteen frames later: the
// hills that stand are in it, those that come thirty frames later are in the water then, and a mask without their layer leaves them out.
JAGE_TEST(material, a_probe_begun_for_one_frame_mirrors_the_hills_that_stand_and_those_that_come) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-valley-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    const rn::RenderSettings s = valley_settings(rn::WaterWeatherTier::Low);
    const rn::local_shadows::Box ground{{0, -1000, 0}, {128, 1000, 128}};
    for (const bool late : {false, true}) {
        ValleyTerrain hills;
        JAGE_CHECK(hills.open(r, error) && (late || hills.rise(error)));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); break; }
        ValleyLake v(false);
        rn::ReflectionProbe& pr = *v.w.get<rn::ReflectionProbe>(v.probe);
        std::vector<float> px;
        std::vector<rn::local_shadows::Box> coming;
        if (late) coming.push_back(ground);
        // a host tells in every frame what is on its way
        const auto frames = [&](int n) { for (int f = 0; f < n; ++f) { r.set_scene_arrivals({}, {}, coming); JAGE_CHECK(r.render_to_float(v.w, s, px, error)); } };
        const auto course = [&](std::uint32_t mask) {
            pr.time_slicing = rn::ReflectionProbeTimeSlicing::IndividualFaces;
            pr.culling_mask = mask;
            pr.refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
            v.w.advance_tick();
            frames(1);
            pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
            v.w.advance_tick();
            frames(13);
            frames(1);  // the water draws with the picture from the frame after
            return mean_of(px);
        };
        std::array<double, 3> seen = course(~2u);
        if (late) {
            std::printf("    without the hills %.4f %.4f %.4f\n", seen[0], seen[1], seen[2]);
            JAGE_CHECK(seen[2] > 1.5 * seen[0]);
            frames(15);
            JAGE_CHECK(hills.rise(error));
            coming.clear();
            frames(15);
            seen = mean_of(px);
        }
        std::printf("    hills that %s: %.4f %.4f %.4f\n", late ? "come 30 frames after the begin" : "stand", seen[0], seen[1], seen[2]);
        JAGE_CHECK(seen[0] > seen[2]);
        if (late) continue;
        hills.renderer->set_rendering_layers(2);
        seen = course(~2u);
        std::printf("    hills on the layer the probe leaves out: %.4f %.4f %.4f\n", seen[0], seen[1], seen[2]);
        JAGE_CHECK(seen[2] > 1.5 * seen[0]);
    }
    wa::detach_renderer(r);
}

// A low sun ahead of the camera: a lake and a river start with the material's own scatter colour, and a brown one leaves no turquoise on the water, in the whole picture and in both halves of a split one.
JAGE_TEST(material, a_lakes_and_a_rivers_scatter_colour_is_their_own) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-scatter-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    jage::spline::link_spline_components();
    const jage::schema::Color own = wa::Water{}.scatter_color, turquoise{0.02f, 0.16f, 0.15f, 1}, brown{0.10f, 0.05f, 0.02f, 1}, black{0, 0, 0, 1};
    const rn::WaterSurfaceProperties of_material;
    JAGE_CHECK(std::memcmp(&own, &of_material.scatter_color, sizeof own) == 0 && wa::Water{}.scatter == of_material.scatter);
    constexpr std::uint32_t kW = 128, kH = 72;
    const auto draw = [&](wa::WaterKind kind, rn::WaterWeatherTier tier, const jage::schema::Color* colour, float strength, bool split) {
        e::World w;
        (void)add_light(w, rn::LightKind::Directional, {}, look_along(0, -0.14, 1), 1);
        rn::Environment& en = *w.get<rn::Environment>(w.create<rn::Environment>());
        en.ambient_mode = rn::AmbientMode::Flat;
        en.ambient_sky_color = {0.2f, 0.2f, 0.2f, 1};
        en.reflection_intensity = 0;
        for (int half = 0; half < (split ? 2 : 1); ++half) {
            const e::Entity cam = w.create<Transform, rn::Camera>();
            w.get<Transform>(cam)->position = {half == 0 ? 0.0f : 3.0f, 3, 30};
            w.get<Transform>(cam)->rotation = look_along(0, -0.25, -1);
            rn::Camera& c = *w.get<rn::Camera>(cam);
            c.main = half == 0;
            c.priority = -half;
            if (split) c.viewport = {half == 0 ? 0.0f : 0.5f, 0, 0.5f, 1};
        }
        e::Entity body;
        if (kind == wa::WaterKind::River) {
            body = w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
            jage::spline::Spline& s = *w.get<jage::spline::Spline>(body);
            s.points.clear();
            for (const jage::schema::Vec3 p : {jage::schema::Vec3{0, 0, 60}, jage::schema::Vec3{0, 0, 0}, jage::schema::Vec3{0, 0, -60}}) s.points.push_back(p);
            jage::spline::SplineSweep& sweep = *w.get<jage::spline::SplineSweep>(body);
            sweep.profile.clear();
            sweep.profile.push_back(jage::schema::Vec2{-20, 0});
            sweep.profile.push_back(jage::schema::Vec2{20, 0});
        } else {
            body = w.create<Transform, wa::Water>();
            w.get<Transform>(body)->position = {0, -1, 0};
            w.get<wa::Water>(body)->size = {80, 2, 80};
        }
        wa::Water& water = *w.get<wa::Water>(body);
        water.kind = kind;
        water.deep_color = black;
        water.foam = 0;
        if (colour != nullptr) { water.scatter_color = *colour; water.scatter = strength; }
        rn::RenderSettings s;
        s.width = kW; s.height = kH; s.msaa = 1; s.time_seconds = 4; s.post = false;
        s.water_weather_tier = tier;
        std::vector<float> px;
        for (int f = 0; f < 3; ++f) if (!r.render_to_float(w, s, px, error)) px.clear();
        jage::spline::release(w);
        return px;
    };
    (void)draw(wa::WaterKind::Lake, rn::WaterWeatherTier::High, nullptr, 1, false);
    for (const wa::WaterKind kind : {wa::WaterKind::Lake, wa::WaterKind::River})
        for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::High})
            for (const bool split : {false, true}) {
                const std::vector<float> as_made = draw(kind, tier, nullptr, 1, split), same = draw(kind, tier, &turquoise, 1, split);
                const std::vector<float> dark = draw(kind, tier, &brown, 1, split), none = draw(kind, tier, &black, 1, split), off = draw(kind, tier, &turquoise, 0, split);
                JAGE_CHECK(as_made.size() == std::size_t{kW} * kH * 4 && as_made == same && none == off && dark.size() == as_made.size() && none.size() == as_made.size());
                if (dark.size() != as_made.size() || none.size() != as_made.size()) return;
                std::size_t water[2] = {0, 0}, dim = 0, turned = 0, left = 0;
                for (std::size_t i = 0; i < as_made.size(); i += 4) {
                    if (as_made[i + 1] == none[i + 1]) continue;
                    ++water[(i / 4) % kW < kW / 2 ? 0 : 1];
                    // in the sun's glitter, from 2 on, a half float's step is as wide as the scatter colour
                    dim += none[i] < 2 ? 1u : 0u;
                    turned += none[i] < 2 && as_made[i + 1] > as_made[i] && as_made[i + 2] > as_made[i] ? 1u : 0u;
                    left += dark[i + 1] > dark[i] || dark[i + 2] > dark[i] ? 1u : 0u;
                }
                std::printf("    %s, %s, %s: %zu and %zu pixels of water, %zu of them in glitter, turquoise %zu by default, %zu in brown; default picture %016llx\n", kind == wa::WaterKind::Lake ? "lake" : "river", tier == rn::WaterWeatherTier::Low ? "low" : "high",
                            split ? "split" : "whole", water[0], water[1], water[0] + water[1] - dim, turned, left, static_cast<unsigned long long>(jage::core::xxh64(as_made.data(), as_made.size() * sizeof(float))));
                JAGE_CHECK(water[0] > 1000 && water[1] > 1000 && dim > 5000 && turned == dim && left == 0);
            }
    wa::detach_renderer(r);
}

// Bug: a crest's height was measured from the ocean's level for a lake and a mesh in the ocean's material too, so 200 m above it they
// scattered hundreds of times the light
JAGE_TEST(material, water_high_above_the_sea_scatters_as_at_its_level) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-high-lake-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wa::link_water_components();
    rn::link_renderer_components();
    constexpr std::uint32_t kW = 128, kH = 72;
    constexpr std::uint64_t kSheet = 9700401;
    r.bind_mesh(kSheet, r.meshes().add_primitive("water-high/sheet", rn::make_plane(1, 1)));
    const auto draw = [&](bool sheet, float level, float strength, rn::WaterWeatherTier tier) {
        e::World w;
        (void)add_light(w, rn::LightKind::Directional, {}, look_along(0, -0.14, 1), 1);
        rn::Environment& en = *w.get<rn::Environment>(w.create<rn::Environment>());
        en.ambient_mode = rn::AmbientMode::Flat;
        en.ambient_sky_color = {0, 0, 0, 1};
        en.reflection_intensity = 0;
        const e::Entity cam = w.create<Transform, rn::Camera>();
        w.get<Transform>(cam)->position = {0, level + 3, 30};
        w.get<Transform>(cam)->rotation = look_along(0, -0.25, -1);
        w.get<rn::Camera>(cam)->main = true;
        if (sheet) {
            rn::RuntimeMaterial m(rn::kJageWater);
            JAGE_CHECK(m.set_int("_Kind", 0) && m.set_color("_DeepColor", {0, 0, 0, 1}) && m.set_float("_Foam", 0) && m.set_float("_Scatter", strength));
            const e::Entity body = w.create<Transform, rn::MeshRenderer>();
            w.get<Transform>(body)->position = {0, level, 0};
            w.get<Transform>(body)->scale = {80, 1, 80};
            w.get<rn::MeshRenderer>(body)->mesh.id = kSheet;
            w.get<rn::MeshRenderer>(body)->material.id = r.create_material(strength > 0 ? "water-high/lit" : "water-high/dark", m);
        } else {
            const e::Entity body = w.create<Transform, wa::Water>();
            w.get<Transform>(body)->position = {0, level - 1, 0};
            wa::Water& water = *w.get<wa::Water>(body);
            water.size = {80, 2, 80};
            water.deep_color = {0, 0, 0, 1};
            water.foam = 0;
            water.scatter = strength;
        }
        rn::RenderSettings s;
        s.width = kW; s.height = kH; s.msaa = 1; s.time_seconds = 4; s.post = false;
        s.water_weather_tier = tier;
        std::vector<float> px;
        for (int f = 0; f < 3; ++f) if (!r.render_to_float(w, s, px, error)) px.clear();
        return px;
    };
    // the green the scatter adds to a pixel of water outside the sun's glitter
    const auto scattered = [&](bool sheet, float level, rn::WaterWeatherTier tier) {
        const std::vector<float> with = draw(sheet, level, 1, tier), without = draw(sheet, level, 0, tier);
        double sum = 0;
        std::size_t n = 0;
        for (std::size_t i = 0; i < with.size() && with.size() == without.size(); i += 4)
            if (with[i + 1] != without[i + 1] && without[i] < 2) { sum += static_cast<double>(with[i + 1] - without[i + 1]); ++n; }
        JAGE_CHECK(n > 1000);
        return n > 0 ? sum / static_cast<double>(n) : 0.0;
    };
    for (const bool sheet : {false, true})
        for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::High}) {
            const double at_sea = scattered(sheet, 0, tier), high = scattered(sheet, 200, tier);
            std::printf("    %s, %s: at the sea's level it scatters %.5f of green a pixel, 200 m above it %.5f\n", sheet ? "a mesh in the ocean's material" : "a lake", std::string(rn::water_weather_tier_name(tier)).c_str(), at_sea, high);
            JAGE_CHECK(at_sea > 0 && std::fabs(high - at_sea) < 0.1 * at_sea);
        }
    wa::detach_renderer(r);
}

// Acceptance: the open sea in calm, medium and rough weather from the same camera: three stills that differ, the rough sea higher.
JAGE_TEST(capture, calm_medium_and_rough_from_one_camera) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-capture-test");
    if (!dev) return;
    wa::CaptureOptions o;
    o.width = 96;
    o.height = 54;
    o.seconds = 1;
    o.timing_frames = 1;
    const jage::test::TempDir out_dir("ocean-capture-test", false);
    o.out_dir = out_dir.path();
    std::vector<wa::CaptureShot> shots;
    std::string error;
    JAGE_CHECK(wa::capture_open_sea(o, shots, error));
    JAGE_CHECK(shots.size() == 3);
    if (shots.size() != 3) return;
    std::vector<std::uint8_t> img[3];
    for (std::size_t i = 0; i < 3; ++i) {
        JAGE_CHECK(jage::platform::read_file(shots[i].path, img[i]));
        std::printf("%u: %s hs %.2f m cpu %.2f ms gpu %.2f ms water %.3f ms shading %.3f ms\n", shots[i].weather, shots[i].path.c_str(), static_cast<double>(shots[i].significant_wave_height), shots[i].cpu_ms, shots[i].gpu_ms, shots[i].water_gpu_ms, shots[i].shading_gpu_ms);
    }
    JAGE_CHECK(img[0] != img[1] && img[1] != img[2]);
    JAGE_CHECK(shots[0].significant_wave_height < shots[1].significant_wave_height && shots[1].significant_wave_height < shots[2].significant_wave_height);
}

namespace {
// The river-map game's sea (its Sea scene): Ocean Swell, seed 2026, following a Custom weather of 6 m/s (or `wind`) towards 40 degrees
e::Entity boat_sea(e::World& w, float wind = 6) {
    wa::link_water_components();
    jage::weather::link_weather_components();
    jage::weather::Weather& x = *w.get<jage::weather::Weather>(w.create<jage::weather::Weather>());
    x.preset = jage::weather::WeatherPreset::Custom;
    x.wind_speed = wind;
    x.wind_direction = 40;
    x.gustiness = 0.3f;
    x.cloud_coverage = 0.45f;
    x.fog_density = 0.0045f;
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    wa::Ocean& o = *w.get<wa::Ocean>(oe);
    o.preset = wa::OceanPreset::Swell;
    o.seed = 2026;
    o.weather = wa::WeatherLink::Follow;
    return oe;
}
// a rough edge zone: x from 100 to 500 m with a 60 m blend and the world's look, its wind 14 m/s (the boat's circle, x 8 to 180,
// crosses it)
void edge_zone(e::World& w) {
    namespace wk = jage::weather;
    const e::Entity z = w.create<Transform, wk::WeatherZone>();
    w.get<Transform>(z)->position = {300, 0, -120};
    wk::WeatherZone& zone = *w.get<wk::WeatherZone>(z);
    zone.size = {400, 200, 2000};
    zone.blend = 60;
    zone.preset = wk::WeatherPreset::Custom;
    zone.wind_speed = 14;
    zone.wind_direction = 40;
    zone.gustiness = 0.3f;
    zone.cloud_coverage = 0.45f;
    zone.fog_density = 0.0045f;
}

// Bug: turning the ocean normal from the anchored phase frame dropped the summed stretch, so fold whitecaps vanished even before a move.
JAGE_TEST(material, folded_whitecap_coverage_matches_the_unmoved_frame) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-whitecap-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    const e::Entity ocean = boat_sea(w, 16);
    w.get<wa::Ocean>(ocean)->preset = wa::OceanPreset::Storm;
    rn::link_renderer_components();
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 25, -120};
    w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    w.get<rn::Camera>(cam)->main = true;
    w.get<rn::Camera>(cam)->fov = 52;
    const e::Entity sun = w.create<Transform, rn::Light>();
    w.get<Transform>(sun)->rotation = {-0.5f, 0.2f, 0, 0.84f};
    w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*w.get<rn::Light>(sun), 3);
    w.get<rn::Light>(sun)->shadows = false;
    rn::RenderSettings settings;
    settings.width = 256;
    settings.height = 256;
    settings.time_seconds = 20;
    settings.post = false;
    settings.water_weather_tier = rn::WaterWeatherTier::High;
    // at home, then one patch 100 km east seen from the authored origin and from an origin moved there: the same foam on both
    const jage::core::Vec3d authored = jage::core::geo::to_ecef({54.5, 10.5, 0});
    const e::Entity origin = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(origin)->frame_ecef = {authored.x, authored.y, authored.z};
    const jage::core::geo::GeodesicDirect east = jage::core::geo::geodesic_direct(54.5, 10.5, 90, 100000);
    const jage::core::Vec3d away = jage::core::geo::to_ecef({east.lat2, east.lon2, 0});
    const jage::core::Vec3d far_view = jage::core::geo::transfer(jage::core::geo::enu_frame_at(away), jage::core::geo::enu_frame_at(authored), {0, 0, -120});
    const char* const kViews[3] = {"at home", "100 km east from the authored origin", "100 km east from an origin moved there"};
    double shares[3] = {}, means[3] = {};
    for (int view = 0; view < 3; ++view) {
        const jage::core::Vec3d at = view == 2 ? away : authored;
        w.get<Transform>(cam)->position = view == 1 ? jage::schema::Vec3{static_cast<float>(far_view.x), 25, static_cast<float>(far_view.z)} : jage::schema::Vec3{0, 25, -120};
        w.get<jage::scene::SceneOrigin>(origin)->ecef = {at.x, at.y, at.z};
        w.get<wa::Ocean>(ocean)->foam = 0;
        w.advance_tick();
        std::vector<float> clear, foamed;
        JAGE_CHECK(r.render_to_float(w, settings, clear, error) && r.render_to_float(w, settings, clear, error));
        w.get<wa::Ocean>(ocean)->foam = 1;
        w.advance_tick();
        JAGE_CHECK(r.render_to_float(w, settings, foamed, error) && r.render_to_float(w, settings, foamed, error));
        std::size_t covered = 0, water_pixels = 0;
        double mean = 0;
        for (std::size_t i = 0; i + 3 < clear.size() && clear.size() == foamed.size(); i += 4) {
            if (clear[i + 3] <= 0) continue;
            ++water_pixels;
            const double change = (std::fabs(static_cast<double>(foamed[i] - clear[i])) + std::fabs(static_cast<double>(foamed[i + 1] - clear[i + 1])) +
                                   std::fabs(static_cast<double>(foamed[i + 2] - clear[i + 2]))) / 3.0;
            mean += change;
            if (change > 0.002) ++covered;
        }
        shares[view] = water_pixels > 0 ? static_cast<double>(covered) / static_cast<double>(water_pixels) : 0;
        means[view] = water_pixels > 0 ? mean / static_cast<double>(water_pixels) : 0;
        std::printf("folded whitecaps %s: %zu of %zu water pixels, %.6f coverage, mean colour change %.6f\n", kViews[view], covered, water_pixels, shares[view], means[view]);
        JAGE_CHECK(water_pixels > 60000 && shares[view] > 0.01);
    }
    JAGE_CHECK(means[0] > 0.001);
    JAGE_CHECK(std::fabs(shares[2] - shares[1]) < 0.1 * shares[1] && std::fabs(means[2] - means[1]) < 0.1 * means[1]);
    wa::detach_renderer(r);
}

// the boat's six buoyancy points and its propeller in the hull's space, the hull at 3 m/s from (8, -120) turning 2 degrees a second
constexpr wa::Vec3 kBoatPoints[7] = {{-0.95f, -0.35f, -1.7f}, {0.95f, -0.35f, -1.7f}, {-0.95f, -0.35f, 0}, {0.95f, -0.35f, 0}, {-0.95f, -0.35f, 1.7f}, {0.95f, -0.35f, 1.7f}, {0, -0.4f, -2.4f}};
wa::Vec3 boat_point(std::uint64_t step, std::size_t i) {
    const double t = static_cast<double>(step % 10800) / 60.0, yaw = t * 2.0 * 3.14159265358979 / 180.0, radius = 3.0 / (2.0 * 3.14159265358979 / 180.0);
    const double c = std::cos(yaw), s = std::sin(yaw);
    const wa::Vec3 l = kBoatPoints[i];
    return {static_cast<float>(8.0 + radius * (1.0 - c) + static_cast<double>(l.x) * c + static_cast<double>(l.z) * s), l.y,
            static_cast<float>(-120.0 + radius * s - static_cast<double>(l.x) * s + static_cast<double>(l.z) * c)};
}
// the simulation clock's seconds at a step of 60 Hz (what sample_water and buoyancy use)
double clock_seconds(std::uint64_t step) {
    jage::sim::Clock clock;
    clock.base_hz = 60;
    return static_cast<double>(clock.elapsed_ns(step)) / static_cast<double>(jage::sim::kNanosecondsPerSecond);
}
// the rendered surface's displacement at a rest position: every cascade's mip 0 read bilinearly with wrap, as ocean_displacement does
// (texel centres on the lattice points)
void rendered_displacement(const std::vector<std::vector<std::uint16_t>>& tables, const std::vector<std::uint32_t>& sizes, const float tiles[3], double x, double z, double d[3]) {
    d[0] = d[1] = d[2] = 0;
    for (std::size_t c = 0; c < 3; ++c) {
        const std::uint32_t n = sizes[c];
        const double u = x * n / static_cast<double>(tiles[c]), v = z * n / static_cast<double>(tiles[c]);
        const double fu = std::floor(u), fv = std::floor(v), a = u - fu, b = v - fv;
        const auto wrap = [n](double q) { const auto i = static_cast<std::int64_t>(q) % static_cast<std::int64_t>(n); return static_cast<std::size_t>(i < 0 ? i + n : i); };
        const std::size_t i0 = wrap(fu), i1 = wrap(fu + 1), j0 = wrap(fv), j1 = wrap(fv + 1);
        for (std::size_t ch = 0; ch < 3; ++ch) {
            const auto at = [&](std::size_t i, std::size_t j) { return static_cast<double>(half(tables[c][(j * n + i) * 4 + ch])); };
            d[ch] += (at(i0, j0) * (1 - a) + at(i1, j0) * a) * (1 - b) + (at(i0, j1) * (1 - a) + at(i1, j1) * a) * b;
        }
    }
}
// the visible surface's height over a point through any displacement of the rest position, solved to convergence
using Displace = std::function<void(double, double, double[3])>;
double height_through(const Displace& displace, double x, double z) {
    double d[3], ux = x, uz = z;
    for (int i = 0; i < 20; ++i) {
        displace(ux, uz, d);
        ux = x - d[0];
        uz = z - d[2];
    }
    displace(ux, uz, d);
    return d[1];
}
// the visible surface's height over a point: the rest position whose displaced xz lands on it, solved to convergence
double rendered_height(const std::vector<std::vector<std::uint16_t>>& tables, const std::vector<std::uint32_t>& sizes, const float tiles[3], double x, double z) {
    double d[3], ux = x, uz = z;
    for (int i = 0; i < 20; ++i) {
        rendered_displacement(tables, sizes, tiles, ux, uz, d);
        ux = x - d[0];
        uz = z - d[2];
    }
    rendered_displacement(tables, sizes, tiles, ux, uz, d);
    return d[1];
}
// the drawn surface's height over a point: the tier's grid centred on the camera (snapped to its spacing), each vertex displaced at
// its rest position (`displace`: the cascades read back, or the sampler's modes they carry), the covering displaced triangle interpolated
double drawn_height(const Displace& displace, const wa::OceanGridShape& g, double cx, double cz, double x, double z) {
    const double snap = static_cast<double>(g.spacing), gx = std::floor(cx / snap + 0.5) * snap, gz = std::floor(cz / snap + 0.5) * snap;
    double d[3], ux = x, uz = z;
    for (int i = 0; i < 20; ++i) {
        displace(ux, uz, d);
        ux = x - d[0];
        uz = z - d[2];
    }
    const double qx = ux - gx, qz = uz - gz, rho = std::sqrt(qx * qx + qz * qz), turn = 2.0 * 3.14159265358979;
    double angle = std::atan2(qz, qx);
    if (angle < 0) angle += turn;
    const auto ring = static_cast<std::int64_t>(std::floor(std::log(1.0 + rho * g.growth / snap) / std::log(1.0 + g.growth)));
    const auto segs = static_cast<std::int64_t>(g.segments);
    const auto seg = static_cast<std::int64_t>(std::floor(angle / (turn / static_cast<double>(segs))));
    // a vertex: ring 0 the centre, ring r segment s at the ring's radius and angle 2 pi s / segments, displaced
    const auto vertex = [&](std::int64_t r, std::int64_t s, double out[3]) {
        const double rad = r == 0 ? 0.0 : wa::ocean_grid_ring_radius(g, static_cast<std::uint32_t>(r));
        const double a = turn * static_cast<double>((s % segs + segs) % segs) / static_cast<double>(segs);
        const double vx = gx + rad * std::cos(a), vz = gz + rad * std::sin(a);
        double v[3];
        displace(vx, vz, v);
        out[0] = vx + v[0]; out[1] = v[1]; out[2] = vz + v[2];
    };
    // the triangles of the quad around the rest point and its neighbours (the centre's fan, then (a s, a s+1, b s), (a s+1, b s+1, b s)):
    // the one whose displaced corners cover the point, else the nearest
    double best = -1e30, height = 0;
    for (std::int64_t r = std::max<std::int64_t>(0, ring - 1); r <= ring + 1; ++r) {
        for (std::int64_t s = seg - 1; s <= seg + 1; ++s) {
            double t[2][3][3];
            if (r == 0) { vertex(0, 0, t[0][0]); vertex(1, s + 1, t[0][1]); vertex(1, s, t[0][2]); }
            else { vertex(r, s, t[0][0]); vertex(r, s + 1, t[0][1]); vertex(r + 1, s, t[0][2]); vertex(r, s + 1, t[1][0]); vertex(r + 1, s + 1, t[1][1]); vertex(r + 1, s, t[1][2]); }
            for (int k = 0; k < (r == 0 ? 1 : 2); ++k) {
                const double* p0 = t[k][0]; const double* p1 = t[k][1]; const double* p2 = t[k][2];
                const double det = (p1[0] - p0[0]) * (p2[2] - p0[2]) - (p2[0] - p0[0]) * (p1[2] - p0[2]);
                if (std::fabs(det) < 1e-12) continue;
                const double l1 = ((x - p0[0]) * (p2[2] - p0[2]) - (p2[0] - p0[0]) * (z - p0[2])) / det;
                const double l2 = ((p1[0] - p0[0]) * (z - p0[2]) - (x - p0[0]) * (p1[2] - p0[2])) / det;
                const double l0 = 1.0 - l1 - l2, inside = std::min({l0, l1, l2});
                if (inside > best) { best = inside; height = l0 * p0[1] + l1 * p1[1] + l2 * p2[1]; }
            }
        }
    }
    return height;
}
}  // namespace

JAGE_TEST(agreement, the_floating_hull_and_its_waterline_share_the_drawn_moment) {
    const auto dev = jage::test::create_native_device("water-hull-clock");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    rn::link_renderer_components();
    e::World w;
    const auto sea = boat_sea(w, 10);
    w.get<wa::Ocean>(sea)->tier = wa::OceanTier::High;
    const auto grid = wa::ocean_grid_shape(wa::OceanTier::High, w.get_read<wa::Ocean>(sea)->render_distance);
    const auto ocean = wa::ocean_at(w, 361, 30);
    const auto cam = w.create<Transform, rn::Camera>();
    w.get<rn::Camera>(cam)->main = true;
    w.get<Transform>(cam)->position = {0, 4, 8};
    w.get<Transform>(cam)->rotation = look_along(0, -4, -8);
    rn::GpuMaterial grey;
    grey.sampler = r.textures().sampler();
    r.bind_mesh(42951, r.meshes().add_primitive("waterline/hull", rn::make_cube(1)));
    r.bind_material(42952, r.materials().add("waterline/grey", grey, "Lit", false, false));
    const auto hull = w.create<Transform, rn::MeshRenderer>();
    w.get<rn::MeshRenderer>(hull)->mesh.id = 42951;
    w.get<rn::MeshRenderer>(hull)->material.id = 42952;
    rn::RenderSettings s;
    s.width = 96;
    s.height = 54;
    s.post = false;
    std::vector<std::uint8_t> pixels;
    const auto waterline = [&](double& height) {
        std::vector<std::vector<std::uint16_t>> tables;
        std::vector<std::uint32_t> sizes;
        if (!r.render_to_image(w, s, pixels, error) || !wa::read_cascades(r, tables, sizes) || tables.size() != 3) return false;
        const Displace waves = [&](double x, double z, double d[3]) { rendered_displacement(tables, sizes, ocean.state.tiles, x, z, d); };
        height = drawn_height(waves, grid, 0, 8, 0, 0);
        return true;
    };
    // Measure the wave independently at both step boundaries and three times along the arc.
    double water[5]{};
    for (int i = 0; i <= 4; ++i) {
        s.time_seconds = (12e9 + 33'333'333.0 * (0.25 * i)) / 1e9;
        JAGE_CHECK(waterline(water[i]));
    }
    s.sim_step = 361;
    s.sim_base_hz = 30;
    double whole_gap = 0;
    for (const int i : {4, 1, 2, 3}) {
        s.sim_alpha = 0.25 * i;
        const double centre = std::lerp(water[0], water[4], s.sim_alpha);
        w.get<Transform>(hull)->position.y = static_cast<float>(centre);
        w.advance_tick();
        double surface = 0;
        JAGE_CHECK(waterline(surface));
        const auto& instances = r.extracted();
        const auto it = std::find_if(instances.begin(), instances.end(), [&](const auto& item) { return item.entity == hull; });
        JAGE_CHECK(it != instances.end());
        if (it == instances.end()) break;
        const double gap = static_cast<double>(it->world.m[13]) - surface;
        if (i == 4) whole_gap = gap;
        const double curvature = std::fabs(centre - water[i]);
        std::printf("    share %.2f: hull gap change %.6f m, wave curvature %.6f m\n", s.sim_alpha, gap - whole_gap, curvature);
        JAGE_CHECK(std::fabs(gap - whole_gap) <= curvature + 1e-6);
        JAGE_CHECK(std::fabs(surface - water[i]) < 1e-6);
    }
    wa::detach_renderer(r);
}

// The sea takes the camera's pre-exposure once (manual 15, "Where pre-exposure applies"): at EV100 14 every pixel is twice the one at 15.
JAGE_TEST(material, the_sea_doubles_from_ev100_15_to_14) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-exposure-test");
    if (!dev) return;
    wa::link_water_components();
    e::World w;
    (void)boat_sea(w, 6);
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<rn::Camera>(cam)->main = true;
    w.get<rn::Camera>(cam)->fov = 58;
    w.get<rn::Camera>(cam)->msaa = 1;
    w.get<Transform>(cam)->position = {0, 8, -120};
    w.get<Transform>(cam)->rotation = {-0.5f, 0, 0, 0.8660254f};
    rn::RenderSettings s;
    s.width = 160; s.height = 90; s.msaa = 1;
    s.time_seconds = 20.0;
    std::vector<float> a, b;
    JAGE_CHECK(r.render_to_float(w, s, a, error) && r.render_to_float(w, s, a, error));
    w.get<rn::Camera>(cam)->ev100 = 14;
    w.advance_tick();
    JAGE_CHECK(r.render_to_float(w, s, b, error));
    wa::detach_renderer(r);
    std::size_t other = 0;
    for (std::size_t i = 0; i < a.size() && a.size() == b.size(); ++i) if ((i & 3) != 3 && std::fabs(b[i] - 2 * a[i]) > 2e-3f * std::fabs(a[i]) + 2e-6f) ++other;
    double sa = 0, sb = 0;
    for (std::size_t i = 0; i < a.size() && a.size() == b.size(); ++i) if ((i & 3) != 3) { sa += static_cast<double>(a[i]); sb += static_cast<double>(b[i]); }
    std::printf("    %zu of %zu channels not doubled, the sums' ratio %.4f\n", other, a.size() / 4 * 3, sa > 0 ? sb / sa : 0.0);
    JAGE_CHECK(!a.empty() && other == 0);
}

// Acceptance (the river-map game's sea, manual 37 "Quality tiers and the sampled sea"): at every tier the cascades and the drawn grid are the sampler's
// height at the boat within 2 cm RMS and 5 cm worst inside 25 m of the camera and a pixel beyond; Low from 60 m densely on the CPU.
JAGE_TEST(agreement, the_sampler_is_the_rendered_surface_at_the_boat) {
    e::World w;
    const e::Entity origin = w.create<jage::scene::SceneOrigin>();
    const jage::core::Vec3d authored = jage::core::geo::to_ecef({54.5, 10.5, 0});
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {authored.x, authored.y, authored.z};
    w.get<jage::scene::SceneOrigin>(origin)->frame_ecef = {authored.x, authored.y, authored.z};
    jage::scene::OriginWatch origin_watch(w);
    (void)origin_watch.moved();
    const e::Entity oe = boat_sea(w);
    const double fov = 58.0 * 3.14159265358979 / 180.0;
    {
        const wa::OceanBinding ocean = wa::ocean_at(w, 0, 60);
        const wa::Sampler& sm = *ocean.sampler;
        const wa::OceanGridShape low = wa::ocean_grid_shape(wa::OceanTier::Low, w.get_read<wa::Ocean>(oe)->render_distance);
        const double pixel = 2.0 * std::tan(fov / 2) / 800.0;
        for (const std::uint64_t start : {std::uint64_t{0}, std::uint64_t{1296000}}) {
            double worst = 0;
            std::uint32_t count = 0;
            for (std::uint64_t k = 0; k < 600; k += 20) {
                const std::uint64_t step = start + k;
                const std::vector<double> ph = sm.phase(clock_seconds(step));
                const Displace modes = [&](double x, double z, double d[3]) { const wa::Vec3 v = sm.displacement(ph, x, z); d[0] = static_cast<double>(v.x); d[1] = static_cast<double>(v.y); d[2] = static_cast<double>(v.z); };
                const wa::Vec3 port = boat_point(step, 2), starboard = boat_point(step, 3), bow = boat_point(step, 4), stern = boat_point(step, 0);
                const double mx = static_cast<double>(port.x + starboard.x) / 2, mz = static_cast<double>(port.z + starboard.z) / 2;
                const double cx = mx - static_cast<double>(bow.x - stern.x) / 3.4 * 60, cz = mz - static_cast<double>(bow.z - stern.z) / 3.4 * 60;
                for (std::size_t i = 0; i < 7; ++i) {
                    const wa::Vec3 p = boat_point(step, i);
                    const double wx = static_cast<double>(p.x), wz = static_cast<double>(p.z), h = static_cast<double>(sm.sample(ph, wx, wz).height);
                    const double dist = std::sqrt((wx - cx) * (wx - cx) + (h - 15) * (h - 15) + (wz - cz) * (wz - cz));
                    worst = std::max(worst, std::fabs(h - drawn_height(modes, low, cx, cz, wx, wz)) / (pixel * dist));
                    ++count;
                }
            }
            std::printf("Low from 60 m over 30 steps from step %llu: %.3f pixels worst over %u\n", static_cast<unsigned long long>(start), worst, count);
            JAGE_CHECK(count == 210 && worst < 1.0);
        }
    }
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-agreement-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    rn::link_renderer_components();
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<rn::Camera>(cam)->main = true;
    w.get<rn::Camera>(cam)->fov = 58;
    rn::RenderSettings s;
    s.width = 64;
    s.height = 36;
    // the Sea scene's follow camera (9.5 m behind, 3.4 m up), then farther: metres behind the hull and up
    constexpr double kViews[4][2] = {{9.5, 3.4}, {20, 6}, {40, 12}, {60, 15}};
    for (const wa::OceanTier tier : {wa::OceanTier::High, wa::OceanTier::Medium, wa::OceanTier::Low}) {
        w.get<wa::Ocean>(oe)->tier = tier;
        const wa::OceanGridShape grid = wa::ocean_grid_shape(tier, w.get_read<wa::Ocean>(oe)->render_distance);
        const double rows = tier == wa::OceanTier::Low ? 800.0 : 1080.0, pixel = 2.0 * std::tan(fov / 2) / rows;
        for (const std::uint64_t start : {std::uint64_t{0}, std::uint64_t{1296000}}) {
            double sum = 0, worst = 0, near_sum = 0, near_worst = 0, far_pixels = 0;
            std::uint32_t count = 0, near = 0, far = 0;
            for (std::uint64_t k = 0; k < 600; k += 120) {
                const std::uint64_t step = start + k;
                const wa::Vec3 hull = boat_point(step, 2);
                w.get<Transform>(cam)->position = {hull.x, 8, hull.z - 14};
                w.get<Transform>(cam)->rotation = {0.2588f, 0, 0, 0.9659f};
                s.time_seconds = clock_seconds(step);
                std::vector<std::uint8_t> px;
                std::vector<std::vector<std::uint16_t>> tables;
                std::vector<std::uint32_t> sizes;
                if (!r.render_to_image(w, s, px, error) || !wa::read_cascades(r, tables, sizes) || tables.size() != 3) { JAGE_CHECK(false); break; }
                const wa::OceanBinding ocean = wa::ocean_at(w, step, 60);
                const Displace cascades = [&](double x, double z, double d[3]) { rendered_displacement(tables, sizes, ocean.state.tiles, x, z, d); };
                const wa::Vec3 port = boat_point(step, 2), starboard = boat_point(step, 3), bow = boat_point(step, 4), stern = boat_point(step, 0);
                const double mx = static_cast<double>(port.x + starboard.x) / 2, mz = static_cast<double>(port.z + starboard.z) / 2;
                const double fx = static_cast<double>(bow.x - stern.x) / 3.4, fz = static_cast<double>(bow.z - stern.z) / 3.4;
                for (std::size_t i = 0; i < 7; ++i) {
                    const wa::Vec3 p = boat_point(step, i);
                    wa::SurfaceSample cpu;
                    JAGE_CHECK(wa::sample_water(w, p, step, 60, cpu));
                    const double h = static_cast<double>(cpu.height - ocean.level), wx = static_cast<double>(p.x), wz = static_cast<double>(p.z);
                    const double e = h - rendered_height(tables, sizes, ocean.state.tiles, wx, wz);
                    sum += e * e;
                    worst = std::max(worst, std::fabs(e));
                    ++count;
                    for (const auto& v : kViews) {
                        const double cx = mx - fx * v[0], cz = mz - fz * v[0];
                        const double de = std::fabs(h - drawn_height(cascades, grid, cx, cz, wx, wz));
                        const double dist = std::sqrt((wx - cx) * (wx - cx) + (h - v[1]) * (h - v[1]) + (wz - cz) * (wz - cz));
                        if (dist <= 25) { near_sum += de * de; near_worst = std::max(near_worst, de); ++near; }
                        else { far_pixels = std::max(far_pixels, de / (pixel * dist)); ++far; }
                    }
                }
            }
            const double rms = count > 0 ? std::sqrt(sum / count) : 1.0, near_rms = near > 0 ? std::sqrt(near_sum / near) : 1.0;
            const wa::RenderStats rs = wa::render_stats(r);
            std::printf("tier %u (tables %u, smallest %u) from step %llu: cascades %.4f m rms, %.4f m worst over %u; drawn within 25 m %.4f m rms, %.4f m worst over %u; beyond %.2f pixels worst over %u\n",
                        static_cast<unsigned>(tier), rs.table_size, rs.small_table_size, static_cast<unsigned long long>(start), rms, worst, count, near_rms, near_worst, near, far_pixels, far);
            JAGE_CHECK(count == 35 && rms <= 0.02 && worst <= 0.05);
            JAGE_CHECK(near >= 70 && near_rms <= 0.02 && near_worst <= 0.05);
            JAGE_CHECK(far >= 70 && far_pixels < 1.0);
            // the sampled sea's cascades stay on the reference lattice; the tier sizes only the smallest
            JAGE_CHECK(rs.table_size == 256 && rs.small_table_size == (tier == wa::OceanTier::Low ? 64u : tier == wa::OceanTier::Medium ? 128u : 256u));
        }
    }
    // frames of the cascades against sample_water at the seven points: across the evolve's 64 s rebase (63.983 and 64.0 s), and a
    // Storm sea a day, three and thirty days in, the renderer on the clock's seconds as the sampler is
    const auto cascades_error = [&](std::initializer_list<std::uint64_t> steps, const char* what) {
        double sum = 0, worst = 0;
        std::uint32_t count = 0;
        for (const std::uint64_t step : steps) {
            s.time_seconds = clock_seconds(step);
            std::vector<std::uint8_t> px;
            std::vector<std::vector<std::uint16_t>> tables;
            std::vector<std::uint32_t> sizes;
            if (!r.render_to_image(w, s, px, error) || !wa::read_cascades(r, tables, sizes) || tables.size() != 3) { JAGE_CHECK(false); return; }
            const wa::OceanBinding ocean = wa::ocean_at(w, step, 60);
            for (std::size_t i = 0; i < 7; ++i, ++count) {
                const wa::Vec3 p = boat_point(step, i);
                wa::SurfaceSample cpu;
                JAGE_CHECK(wa::sample_water(w, p, step, 60, cpu));
                const double e = static_cast<double>(cpu.height - ocean.level) - rendered_height(tables, sizes, ocean.state.tiles, static_cast<double>(p.x), static_cast<double>(p.z));
                sum += e * e;
                worst = std::max(worst, std::fabs(e));
            }
        }
        const double rms = count > 0 ? std::sqrt(sum / count) : 1.0;
        std::printf("%s: cascades %.4f m rms, %.4f m worst over %u\n", what, rms, worst, count);
        JAGE_CHECK(count == 7 * steps.size() && rms <= 0.02 && worst <= 0.05);
    };
    w.get<wa::Ocean>(oe)->tier = wa::OceanTier::High;
    cascades_error({3839}, "step 3839 (63.983 s)");
    cascades_error({3840}, "step 3840 (64.0 s, the next epoch)");
    w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Storm;
    w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
    for (const std::uint64_t start : {std::uint64_t{5184000}, std::uint64_t{15552000}, std::uint64_t{155520000}}) {
        cascades_error({start, start + 120, start + 240, start + 360, start + 480},
                       start == 5184000 ? "Storm a day in" : start == 15552000 ? "Storm three days in" : "Storm thirty days in");
    }
    const std::uint64_t moved_step = 155520000;
    const jage::core::geo::LocalFrame authored_frame = jage::core::geo::enu_frame_at(authored);
    for (const double metres : {9000.0, 100000.0}) {
        const jage::core::geo::GeodesicDirect east = jage::core::geo::geodesic_direct(54.5, 10.5, 90, metres);
        const jage::core::Vec3d moved_ecef = jage::core::geo::to_ecef({east.lat2, east.lon2, 0});
        w.advance_tick();
        w.get<jage::scene::SceneOrigin>(origin)->ecef = {moved_ecef.x, moved_ecef.y, moved_ecef.z};
        JAGE_CHECK(origin_watch.moved());
        const jage::core::geo::LocalFrame current_frame = jage::core::geo::enu_frame_at(moved_ecef);
        const jage::core::Vec3d camera64 = jage::core::geo::transfer(authored_frame, current_frame, {0, 0, -120});
        w.get<Transform>(cam)->position = {static_cast<float>(camera64.x), 8, static_cast<float>(camera64.z)};
        s.time_seconds = clock_seconds(moved_step);
        std::vector<std::uint8_t> moved_pixels;
        std::vector<std::vector<std::uint16_t>> moved_tables;
        std::vector<std::uint32_t> moved_sizes;
        JAGE_CHECK(r.render_to_image(w, s, moved_pixels, error) && wa::read_cascades(r, moved_tables, moved_sizes));
        const wa::OceanBinding moved_ocean = wa::ocean_at(w, moved_step, 60);
        const rn::WaterFrame frame = r.water_frame();
        const jage::schema::Vec3 render_origin = r.render_origin();
        const Displace renderer_path = [&](double x, double z, double d[3]) {
            const jage::core::Vec3d phase = rn::water_phase_position(frame, {x - static_cast<double>(render_origin.x), 0, z - static_cast<double>(render_origin.z)});
            double raw[3];
            rendered_displacement(moved_tables, moved_sizes, moved_ocean.state.tiles, phase.x, phase.z, raw);
            const jage::core::Vec3d current = rn::water_phase_direction_to_current(frame, {raw[0], raw[1], raw[2]});
            d[0] = current.x; d[1] = current.y; d[2] = current.z;
        };
        double moved_error = 0;
        for (int i = 0; i < 16; ++i) {
            const double angle = 2.0 * 3.14159265358979 * static_cast<double>(i) / 16.0;
            const jage::core::Vec3d query64{camera64.x + 25.0 * std::cos(angle), camera64.y, camera64.z + 25.0 * std::sin(angle)};
            const wa::Vec3 query{static_cast<float>(query64.x), static_cast<float>(query64.y), static_cast<float>(query64.z)};
            wa::SurfaceSample moved_cpu;
            JAGE_CHECK(wa::sample_water(w, query, moved_step, 60, moved_cpu));
            const double rendered = height_through(renderer_path, query64.x, query64.z);
            moved_error = std::max(moved_error, std::fabs(static_cast<double>(moved_cpu.height - moved_ocean.level) - rendered));
        }
        std::printf("water CPU/render agreement %.0f km east at 54.5 N: %.4f m worst within 25 m\n", metres / 1000.0, moved_error);
        JAGE_CHECK(moved_error <= 0.05);
    }
    wa::detach_renderer(r);
}

namespace {
// The drawn sea a camera 8 m up sees looking 60 degrees down (all of it within 14 m) at x, in the Sea scene's world at `wind` with or without
// the edge zone: a fresh renderer, three frames, linear floats.
std::vector<float> zone_picture(jage::rhi::Device& dev, wa::OceanTier tier, float wind, bool zone, float x) {
    e::World w;
    const e::Entity oe = boat_sea(w, wind);
    if (zone) edge_zone(w);
    w.get<wa::Ocean>(oe)->tier = tier;
    rn::Renderer r(dev);
    std::string error;
    std::vector<float> out;
    if (!r.init(error)) return out;
    wa::attach_renderer(r);
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<rn::Camera>(cam)->main = true;
    w.get<rn::Camera>(cam)->fov = 58;
    w.get<Transform>(cam)->position = {x, 8, -120};
    w.get<Transform>(cam)->rotation = {-0.5f, 0, 0, 0.8660254f};
    rn::RenderSettings s;
    s.width = 160;
    s.height = 90;
    for (int frame = 0; frame < 3; ++frame) {
        s.time_seconds = 20.0 + frame / 60.0;
        if (!r.render_to_float(w, s, out, error)) out.clear();
    }
    wa::detach_renderer(r);
    return out;
}
// the largest difference of two pictures' colours relative to the brightest colour of the first
double picture_difference(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.empty() || a.size() != b.size()) return 1e30;
    double worst = 0, top = 1e-6;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (i % 4 == 3) continue;
        worst = std::max(worst, std::fabs(static_cast<double>(a[i]) - static_cast<double>(b[i])));
        top = std::max(top, std::fabs(static_cast<double>(a[i])));
    }
    return worst / top;
}
}  // namespace

// Acceptance (manual 37, "The sea in weather zones"): the Sea scene's 6 m/s sea with an edge zone of 14 m/s, at every tier outside, across and
// inside it: the cascades 2 cm RMS and 5 cm worst from the sampler, the drawn grid the same within 25 m and a pixel beyond; the picture.
JAGE_TEST(agreement_zones, the_sampler_is_the_rendered_surface_across_a_weather_zone) {
    e::World w;
    const e::Entity oe = boat_sea(w);
    edge_zone(w);
    // the steps the hull is outside the zone, in its blend and past it, 5 s apart at least, three in each
    std::vector<std::uint64_t> steps[3];
    for (std::uint64_t k = 0; k < 10800; k += 30) {
        const double x = static_cast<double>(boat_point(k, 2).x);
        const int region = x < 95 ? 0 : x > 105 && x < 155 ? 1 : x > 165 ? 2 : -1;
        if (region >= 0 && steps[region].size() < 3 && (steps[region].empty() || k - steps[region].back() >= 300)) steps[region].push_back(k);
    }
    JAGE_CHECK(steps[0].size() == 3 && steps[1].size() == 3 && steps[2].size() == 3);
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-agreement-zones-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    rn::link_renderer_components();
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<rn::Camera>(cam)->main = true;
    w.get<rn::Camera>(cam)->fov = 58;
    rn::RenderSettings s;
    s.width = 64;
    s.height = 36;
    const double fov = 58.0 * 3.14159265358979 / 180.0;
    constexpr double kViews[4][2] = {{9.5, 3.4}, {20, 6}, {40, 12}, {60, 15}};
    constexpr const char* kRegions[3] = {"outside the zone", "across its blend", "inside it"};
    for (const wa::OceanTier tier : {wa::OceanTier::High, wa::OceanTier::Medium, wa::OceanTier::Low}) {
        w.get<wa::Ocean>(oe)->tier = tier;
        const wa::OceanGridShape grid = wa::ocean_grid_shape(tier, w.get_read<wa::Ocean>(oe)->render_distance);
        const double rows = tier == wa::OceanTier::Low ? 800.0 : 1080.0, pixel = 2.0 * std::tan(fov / 2) / rows;
        for (int region = 0; region < 3; ++region) {
            double sum = 0, worst = 0, near_sum = 0, near_worst = 0, far_pixels = 0, share_lo = 1, share_hi = 0;
            std::uint32_t count = 0, near = 0, far = 0;
            bool zone_sea = true;
            for (const std::uint64_t step : steps[region]) {
                const wa::Vec3 hull = boat_point(step, 2);
                w.get<Transform>(cam)->position = {hull.x, 8, hull.z - 14};
                w.get<Transform>(cam)->rotation = {0.2588f, 0, 0, 0.9659f};
                s.time_seconds = clock_seconds(step);
                std::vector<std::uint8_t> px;
                std::vector<std::vector<std::uint16_t>> tables[2];
                std::vector<std::uint32_t> sizes[2];
                if (!r.render_to_image(w, s, px, error) || !wa::read_cascades(r, tables[0], sizes[0], 0) || !wa::read_cascades(r, tables[1], sizes[1], 1) || tables[1].size() != 3) { JAGE_CHECK(false); break; }
                zone_sea = zone_sea && wa::render_stats(r).zone_sea;
                const wa::OceanBinding ocean = wa::ocean_at(w, step, 60);
                JAGE_CHECK(ocean.seas.size() == 2);
                if (ocean.seas.size() != 2) break;
                // the drawn sea: each sea's cascades at the rest position, mixed by the zone's share there
                const Displace blended = [&](double x, double z, double d[3]) {
                    double share[2], a[3], b[3];
                    wa::sea_weights(ocean, x, z, share);
                    rendered_displacement(tables[0], sizes[0], ocean.state.tiles, x, z, a);
                    rendered_displacement(tables[1], sizes[1], ocean.state.tiles, x, z, b);
                    for (int k = 0; k < 3; ++k) d[k] = a[k] * share[0] + b[k] * share[1];
                };
                const wa::Vec3 port = boat_point(step, 2), starboard = boat_point(step, 3), bow = boat_point(step, 4), stern = boat_point(step, 0);
                const double mx = static_cast<double>(port.x + starboard.x) / 2, mz = static_cast<double>(port.z + starboard.z) / 2;
                const double fx = static_cast<double>(bow.x - stern.x) / 3.4, fz = static_cast<double>(bow.z - stern.z) / 3.4;
                for (std::size_t i = 0; i < 7; ++i) {
                    const wa::Vec3 p = boat_point(step, i);
                    wa::SurfaceSample cpu;
                    JAGE_CHECK(wa::sample_water(w, p, step, 60, cpu));
                    const double h = static_cast<double>(cpu.height - ocean.level), wx = static_cast<double>(p.x), wz = static_cast<double>(p.z);
                    double share[2];
                    wa::sea_weights(ocean, wx, wz, share);
                    share_lo = std::min(share_lo, share[1]);
                    share_hi = std::max(share_hi, share[1]);
                    const double e = h - height_through(blended, wx, wz);
                    sum += e * e;
                    worst = std::max(worst, std::fabs(e));
                    ++count;
                    for (const auto& v : kViews) {
                        const double cx = mx - fx * v[0], cz = mz - fz * v[0];
                        const double de = std::fabs(h - drawn_height(blended, grid, cx, cz, wx, wz));
                        const double dist = std::sqrt((wx - cx) * (wx - cx) + (h - v[1]) * (h - v[1]) + (wz - cz) * (wz - cz));
                        if (dist <= 25) { near_sum += de * de; near_worst = std::max(near_worst, de); ++near; }
                        else { far_pixels = std::max(far_pixels, de / (pixel * dist)); ++far; }
                    }
                }
            }
            const double rms = count > 0 ? std::sqrt(sum / count) : 1.0, near_rms = near > 0 ? std::sqrt(near_sum / near) : 1.0;
            std::printf("tier %u %s (the zone's share %.2f to %.2f): cascades %.4f m rms, %.4f m worst over %u; drawn within 25 m %.4f m rms, %.4f m worst over %u; beyond %.2f pixels worst over %u\n",
                        static_cast<unsigned>(tier), kRegions[region], share_lo, share_hi, rms, worst, count, near_rms, near_worst, near, far_pixels, far);
            JAGE_CHECK(zone_sea && count >= 21 && rms <= 0.02 && worst <= 0.05);
            JAGE_CHECK(near >= 28 && near_rms <= 0.02 && near_worst <= 0.05);
            JAGE_CHECK(far >= 28 && far_pixels < 1.0);
            JAGE_CHECK(region == 0 ? share_hi == 0.0 : region == 2 ? share_lo == 1.0 : share_lo > 0.0 && share_hi < 1.0);
        }
    }
    wa::detach_renderer(r);
    // the vertices and fragments mix the seas by the zones' share: deep inside the zone the picture is a 14 m/s world's, outside a 6 m/s one's
    // (at High; water.render.zone_seas draws every tier's zone seas)
    for (const wa::OceanTier tier : {wa::OceanTier::High}) {
        const std::vector<float> calm = zone_picture(*dev, tier, 6, false, 300), rough = zone_picture(*dev, tier, 14, false, 300);
        const double inside = picture_difference(rough, zone_picture(*dev, tier, 6, true, 300));
        const double outside = picture_difference(zone_picture(*dev, tier, 6, false, 20), zone_picture(*dev, tier, 6, true, 20));
        const double seas = picture_difference(rough, calm);
        std::printf("tier %u drawn: inside the zone %.6f off a 14 m/s world's picture, outside it %.6f off a 6 m/s one's; the two worlds %.4f apart\n",
                    static_cast<unsigned>(tier), inside, outside, seas);
        JAGE_CHECK(seas > 0.05 && inside < 0.002 && outside < 0.002);
    }
}

namespace {
// The drawn sea against sample_water through the depth pre-pass of a camera 20 m above (x, z) looking straight down: per point its
// pixel's depth turned back into the point its ray hit, less sample_water's height there. False when a frame or a read failed.
struct DrawnErrors { double sum = 0, worst = 0; std::uint32_t count = 0; };
bool drawn_errors(rn::Renderer& r, e::World& w, e::Entity cam, double x, double z, std::uint64_t step, const std::vector<wa::Vec3>& points, DrawnErrors& out) {
    constexpr std::uint32_t kSize = 128;
    constexpr double kUp = 20;
    w.get<Transform>(cam)->position = {static_cast<float>(x), static_cast<float>(kUp), static_cast<float>(z)};
    w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    rn::RenderSettings s;
    s.width = s.height = kSize;
    s.time_seconds = clock_seconds(step);
    std::vector<std::uint8_t> px;
    std::string error;
    std::vector<float> depth;
    std::uint32_t dw = 0, dh = 0;
    // the first frame of a renderer makes the pipelines and the pre-pass's targets: the heights are the second's
    if (!r.render_to_image(w, s, px, error) || !r.render_to_image(w, s, px, error) || !wa::read_front_depth(r, depth, dw, dh) || dw != kSize || dh != kSize) return false;
    const double t = std::tan(29.0 * 3.14159265358979 / 180.0);
    for (const wa::Vec3& p : points) {
        wa::SurfaceSample at;
        if (!wa::sample_water(w, p, step, 60, at)) return false;
        const double d0 = kUp - static_cast<double>(at.height);
        const double nx = (static_cast<double>(p.x) - x) / (d0 * t), ny = -(static_cast<double>(p.z) - z) / (d0 * t);
        const int ix = static_cast<int>(std::floor((nx + 1.0) / 2.0 * kSize)), iy = static_cast<int>(std::floor((1.0 - ny) / 2.0 * kSize));
        if (ix < 0 || iy < 0 || ix >= static_cast<int>(kSize) || iy >= static_cast<int>(kSize)) return false;
        const double d = static_cast<double>(depth[static_cast<std::size_t>(iy) * kSize + static_cast<std::size_t>(ix)]);
        const double cx = (ix + 0.5) / kSize * 2.0 - 1.0, cy = 1.0 - (iy + 0.5) / kSize * 2.0;
        wa::SurfaceSample hit;
        if (!wa::sample_water(w, {static_cast<float>(x + cx * t * d), 0, static_cast<float>(z - cy * t * d)}, step, 60, hit)) return false;
        const double e = (kUp - d) - static_cast<double>(hit.height);
        out.sum += e * e;
        out.worst = std::max(out.worst, std::fabs(e));
        ++out.count;
    }
    return true;
}
double rms_of(const DrawnErrors& d) { return d.count > 0 ? std::sqrt(d.sum / d.count) : 1.0; }
// a zone of the edge zone's shape at x with its own wind
void wind_zone(e::World& w, float x, float wind) {
    namespace wk = jage::weather;
    const e::Entity z = w.create<Transform, wk::WeatherZone>();
    w.get<Transform>(z)->position = {x, 0, -120};
    wk::WeatherZone& zone = *w.get<wk::WeatherZone>(z);
    zone.size = {400, 200, 2000};
    zone.blend = 60;
    zone.preset = wk::WeatherPreset::Custom;
    zone.wind_speed = wind;
    zone.wind_direction = 40;
    zone.gustiness = 0.3f;
    zone.cloud_coverage = 0.45f;
    zone.fog_density = 0.0045f;
}
// a renderer of a world with a main camera of 58 degrees
struct SeaView {
    rn::Renderer r;
    e::Entity cam;
    SeaView(jage::rhi::Device& dev, e::World& w) : r(dev) {
        std::string error;
        if (r.init(error)) wa::attach_renderer(r);
        rn::link_renderer_components();
        cam = w.create<Transform, rn::Camera>();
        w.get<rn::Camera>(cam)->main = true;
        w.get<rn::Camera>(cam)->fov = 58;
    }
    bool require_stopped = false;
    ~SeaView() {
        if (require_stopped) JAGE_CHECK(!jage::jobs::started() && jage::jobs::outstanding() == 0);
        wa::detach_renderer(r);
    }
    SeaView(const SeaView&) = delete;
    SeaView& operator=(const SeaView&) = delete;
};
}  // namespace

namespace {
// a Storm sea of its own at the high tier, no weather: the sea with the most modes above the exact reduction's 1e6 thirty days in
e::Entity storm_sea(e::World& w, wa::OceanPreset preset = wa::OceanPreset::Storm) {
    wa::link_water_components();
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    w.get<wa::Ocean>(oe)->preset = preset;
    w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
    w.get<wa::Ocean>(oe)->tier = wa::OceanTier::High;
    return oe;
}
// one frame of a view at a time, then the uploaded spectrum of the world's sea; empty when the frame or the read failed
std::vector<float> spectrum_at(SeaView& v, e::World& w, double seconds) {
    rn::RenderSettings s;
    s.width = 64;
    s.height = 36;
    s.time_seconds = seconds;
    std::vector<std::uint8_t> px;
    std::vector<float> spectrum;
    std::string error;
    if (!v.r.render_to_image(w, s, px, error) || !wa::read_ocean_buffer(v.r, wa::OceanBuffer::Spectrum, spectrum)) spectrum.clear();
    return spectrum;
}
// what a renderer without any lead uploads at that time: its first frame turns the spectrum itself
std::vector<float> fresh_spectrum(jage::rhi::Device& dev, wa::OceanPreset preset, double seconds) {
    e::World w;
    storm_sea(w, preset);
    SeaView v(dev, w);
    std::vector<float> spectrum = spectrum_at(v, w, seconds);
    const wa::RenderStats rs = wa::render_stats(v.r);
    if (rs.epoch_uploads != 1 || rs.epoch_uploads_ahead != 0) spectrum.clear();
    return spectrum;
}
// the jobs between two frames get the time seconds of play give them
bool settle_jobs() {
    for (const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(60); jage::jobs::outstanding() != 0 && std::chrono::steady_clock::now() < limit;)
        if (!jage::jobs::help_once()) jage::platform::yield_thread();
    return jage::jobs::outstanding() == 0;
}
// The outer guard also covers a failed device creation.
struct StopJobs {
    StopJobs() = default;
    ~StopJobs() { if (jage::jobs::started()) jage::jobs::stop(); }
    StopJobs(const StopJobs&) = delete;
    StopJobs& operator=(const StopJobs&) = delete;
};
}  // namespace

// Acceptance (manual 37, "The epoch's cost"): with workers the next epoch's spectrum is turned and uploaded before the epoch's first frame,
// which turns nothing, bit for bit what a frame turns itself; a jump in time and a new sea state turn it in the frame.
JAGE_TEST(agreement, the_next_epochs_spectrum_is_made_ahead_of_its_first_frame) {
    jage::jobs::start(4);
    const StopJobs stop_early;
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-epoch-ahead-test");
    if (!dev) return;
    e::World w;
    const e::Entity oe = storm_sea(w);
    SeaView v(*dev, w);
    v.require_stopped = true;
    const StopJobs stop_first;
    constexpr double kStart = 2592000;  // thirty days in, the start of an epoch
    const auto uploads = [&] { const wa::RenderStats rs = wa::render_stats(v.r); return std::pair<std::uint32_t, std::uint32_t>(rs.epoch_uploads, rs.epoch_uploads_ahead); };
    using Counts = std::pair<std::uint32_t, std::uint32_t>;
    // the bits against a renderer that turns its own, where no sanitizer builds; under one the paths run and the counts are checked
    const bool compared = !jage::test::sanitized();
    const auto own = [&](const std::vector<float>& made, double seconds) { return !made.empty() && (!compared || made == fresh_spectrum(*dev, w.get_read<wa::Ocean>(oe)->preset, seconds)); };
    // the first frame turns its own; the next one makes the buffer for the epoch to come and binds none of it
    const std::vector<float> first = spectrum_at(v, w, kStart + 10);
    JAGE_CHECK(!first.empty() && uploads() == Counts(1, 0) && settle_jobs());
    JAGE_CHECK(spectrum_at(v, w, kStart + 11) == first && uploads() == Counts(1, 0));
    const std::vector<float> staged = spectrum_at(v, w, kStart + 64);
    JAGE_CHECK(uploads() == Counts(2, 1) && staged != first && own(staged, kStart + 64));
    // no frame between the job's end and the epoch: its first frame uploads the job's data
    JAGE_CHECK(settle_jobs());
    const std::vector<float> turned = spectrum_at(v, w, kStart + 128);
    JAGE_CHECK(uploads() == Counts(3, 2) && turned != staged && own(turned, kStart + 128));
    // the frame after it makes the next buffer; a jump past the epoch whose buffer waits, then past one whose data waits: the frame turns its own
    JAGE_CHECK(settle_jobs() && spectrum_at(v, w, kStart + 129) == turned && uploads() == Counts(3, 2));
    JAGE_CHECK(own(spectrum_at(v, w, kStart + 640), kStart + 640) && uploads() == Counts(4, 2) && settle_jobs());
    JAGE_CHECK(own(spectrum_at(v, w, kStart + 1280), kStart + 1280) && uploads() == Counts(5, 2));
    // another sea state while the next epoch's turn is under way: the turn is dropped and the frame turns the new spectrum
    w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Hurricane;
    const std::vector<float> hurricane = spectrum_at(v, w, kStart + 1281);
    JAGE_CHECK(own(hurricane, kStart + 1281) && uploads() == Counts(6, 2) && settle_jobs());
    // another sea state on the first frame of the epoch whose buffer waits: the buffer is the old sea's and is dropped
    JAGE_CHECK(spectrum_at(v, w, kStart + 1282) == hurricane && uploads() == Counts(6, 2));
    w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Storm;
    const std::vector<float> storm = spectrum_at(v, w, kStart + 1344);
    JAGE_CHECK(own(storm, kStart + 1344) && storm != hurricane && uploads() == Counts(7, 2) && settle_jobs());
    // and the epoch after it is made ahead again
    JAGE_CHECK(spectrum_at(v, w, kStart + 1345) == storm && uploads() == Counts(7, 2));
    const std::vector<float> later = spectrum_at(v, w, kStart + 1408);
    JAGE_CHECK(own(later, kStart + 1408) && later != storm && uploads() == Counts(8, 3) && settle_jobs());
    // time going backwards with the buffer of the epoch to come waiting: it is dropped and the frame turns the earlier epoch itself
    JAGE_CHECK(spectrum_at(v, w, kStart + 1409) == later && uploads() == Counts(8, 3));
    const std::vector<float> back = spectrum_at(v, w, kStart + 1300);
    JAGE_CHECK(own(back, kStart + 1300) && back != later && uploads() == Counts(9, 3) && settle_jobs());
    // and from there the epoch after it is made ahead as well
    JAGE_CHECK(spectrum_at(v, w, kStart + 1301) == back && uploads() == Counts(9, 3));
    JAGE_CHECK(own(spectrum_at(v, w, kStart + 1344), kStart + 1344) && uploads() == Counts(10, 4));
}

// Bug (manual 37, "The world sea's next stair"): a weather transition's stairs made the world sea's spectra in the frame (14 ms on the
// Mac mini); the next stair is made on a job while the one before draws, and its frame uploads that, bit for bit what a frame makes itself
JAGE_TEST(agreement, the_world_seas_next_stair_is_made_ahead_bit_for_bit) {
    jage::jobs::start(4);
    const StopJobs stop_early;
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-next-stair-test");
    if (!dev) return;
    constexpr double kStart = 2592031;  // thirty days and 31 s in, inside an epoch of 64 s
    const auto transition = [&](e::World& w) {
        boat_sea(w);
        e::Entity at{};
        (void)jage::weather::find_weather(w, &at);
        jage::weather::Weather& we = *w.get<jage::weather::Weather>(at);
        we.target = jage::weather::WeatherPreset::Storm;
        we.transition_seconds = 48;  // a stair every 2 s, the 17th starting a second after the next epoch
        we.transition_start = static_cast<std::uint64_t>(kStart * jage::sim::kDefaultBaseHz);
    };
    e::World w;
    transition(w);
    SeaView v(*dev, w);
    v.require_stopped = true;
    const StopJobs stop_first;
    std::uint32_t same = 0, frames = 0;
    for (int stair = 0; stair < 7; ++stair) {
        const double seconds = kStart + 2 * stair + 0.5;
        const std::vector<float> drawn = spectrum_at(v, w, seconds);
        JAGE_CHECK(!drawn.empty() && settle_jobs());
        e::World fresh_world;
        transition(fresh_world);
        SeaView fresh(*dev, fresh_world);
        const std::vector<float> own = spectrum_at(fresh, fresh_world, seconds);
        ++frames;
        if (!drawn.empty() && drawn == own) ++same;
    }
    const wa::RenderStats rs = wa::render_stats(v.r);
    std::printf("    seven stairs: %u of %u spectra the bits a fresh renderer makes; %u new sea states, %u of them made ahead\n", same, frames, rs.sea_stairs, rs.sea_stairs_ahead);
    JAGE_CHECK(same == frames && rs.sea_stairs == 6 && rs.sea_stairs_ahead == 6);
    // a jump to stair 16 (made in the frame), the next epoch on that stair (its next stair's build turned again), stair 17 taken from
    // the build at that epoch, then a jump of five stairs
    const auto agrees = [&](double seconds) {
        const std::vector<float> drawn = spectrum_at(v, w, seconds);
        e::World fresh_world;
        transition(fresh_world);
        SeaView fresh(*dev, fresh_world);
        return !drawn.empty() && drawn == spectrum_at(fresh, fresh_world, seconds);
    };
    JAGE_CHECK(agrees(kStart + 32.5) && settle_jobs());
    JAGE_CHECK(agrees(kStart + 33.5) && settle_jobs());
    const wa::RenderStats turned = wa::render_stats(v.r);
    JAGE_CHECK(agrees(kStart + 34.5) && settle_jobs());
    const wa::RenderStats taken = wa::render_stats(v.r);
    JAGE_CHECK(agrees(kStart + 44.5) && settle_jobs());
    const wa::RenderStats jump = wa::render_stats(v.r);
    std::printf("    jump, epoch, stair: %u new sea states, %u made ahead; the stair's %u uploads, %u of them made ahead; the jump %u, %u made ahead\n", taken.sea_stairs - rs.sea_stairs,
                taken.sea_stairs_ahead - rs.sea_stairs_ahead, taken.epoch_uploads - turned.epoch_uploads, taken.epoch_uploads_ahead - turned.epoch_uploads_ahead,
                jump.sea_stairs - taken.sea_stairs, jump.sea_stairs_ahead - taken.sea_stairs_ahead);
    JAGE_CHECK(taken.sea_stairs - rs.sea_stairs == 2 && taken.sea_stairs_ahead - rs.sea_stairs_ahead == 1);
    JAGE_CHECK(taken.epoch_uploads > turned.epoch_uploads && taken.epoch_uploads_ahead - turned.epoch_uploads_ahead == taken.epoch_uploads - turned.epoch_uploads);
    JAGE_CHECK(jump.sea_stairs - taken.sea_stairs == 1 && jump.sea_stairs_ahead == taken.sea_stairs_ahead);
}

// Bug (manual 37, "The sea in weather zones"): across a zone's border the drawn grid is the sampled sea: the depth pre-pass's heights at
// the boat's points in the blend are sample_water's within 2 cm RMS and 5 cm worst at every tier.
JAGE_TEST(zone_depth, the_drawn_sea_across_a_zones_border_is_the_sampled_sea) {
    e::World w;
    const e::Entity oe = boat_sea(w);
    edge_zone(w);
    std::vector<std::uint64_t> steps;
    for (std::uint64_t k = 0; k < 10800 && steps.size() < 6; k += 30) {
        const double x = static_cast<double>(boat_point(k, 2).x);
        if (x > 105 && x < 155 && (steps.empty() || k - steps.back() >= 300)) steps.push_back(k);
    }
    JAGE_CHECK(steps.size() >= 4);
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-zone-depth-test");
    if (!dev) return;
    SeaView v(*dev, w);
    for (const wa::OceanTier tier : {wa::OceanTier::High, wa::OceanTier::Medium, wa::OceanTier::Low}) {
        w.get<wa::Ocean>(oe)->tier = tier;
        DrawnErrors d;
        double share_lo = 1, share_hi = 0;
        for (const std::uint64_t step : steps) {
            std::vector<wa::Vec3> points;
            const wa::OceanBinding ocean = wa::ocean_at(w, step, 60);
            for (std::size_t i = 0; i < 7; ++i) {
                points.push_back(boat_point(step, i));
                double share[2];
                wa::sea_weights(ocean, static_cast<double>(points.back().x), static_cast<double>(points.back().z), share);
                share_lo = std::min(share_lo, share[1]);
                share_hi = std::max(share_hi, share[1]);
            }
            const wa::Vec3 hull = boat_point(step, 2);
            if (!drawn_errors(v.r, w, v.cam, static_cast<double>(hull.x), static_cast<double>(hull.z), step, points, d)) { JAGE_CHECK(false); break; }
        }
        std::printf("tier %u, the boat in the blend (the zone's share %.2f to %.2f): the depth pre-pass %.4f m rms, %.4f m worst from sample_water over %u points\n",
                    static_cast<unsigned>(tier), share_lo, share_hi, rms_of(d), d.worst, d.count);
        JAGE_CHECK(d.count == 7 * steps.size() && share_lo > 0 && share_hi < 1);
        JAGE_CHECK(rms_of(d) <= 0.02 && d.worst <= 0.05);
    }
}

// Acceptance (manual 37, "The sea in weather zones"): three zones of three winds in the drawn range evolve a sea set each, and buoyancy
// points deep in each and in each blend read the drawn sea (the depth pre-pass) within 2 cm RMS and 5 cm worst at every tier.
JAGE_TEST(zone_seas, every_zone_sea_in_the_drawn_range_draws_its_own_sea) {
    e::World w;
    const e::Entity oe = boat_sea(w);
    constexpr float kCentres[3] = {300, 1100, 1900}, kWinds[3] = {10, 14, 18};
    for (int k = 0; k < 3; ++k) wind_zone(w, kCentres[k], kWinds[k]);
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-zone-seas-test");
    if (!dev) return;
    SeaView v(*dev, w);
    for (const wa::OceanTier tier : {wa::OceanTier::High, wa::OceanTier::Medium, wa::OceanTier::Low}) {
        w.get<wa::Ocean>(oe)->tier = tier;
        for (int k = 0; k < 3; ++k) {
            DrawnErrors d;
            std::uint32_t seas = 0, records = 0;
            // deep inside, then in the blend 30 m inside the zone's left face
            for (const double x : {static_cast<double>(kCentres[k]), static_cast<double>(kCentres[k]) - 170.0}) {
                for (const std::uint64_t step : {std::uint64_t{600}}) {
                    std::vector<wa::Vec3> points;
                    for (int i = 0; i < 7; ++i) points.push_back({static_cast<float>(x + 1.3 * (i % 3) - 1.3), -0.35f, static_cast<float>(-120.0 + 1.7 * (i / 3) - 1.7)});
                    if (!drawn_errors(v.r, w, v.cam, x, -120.0, step, points, d)) { JAGE_CHECK(false); break; }
                    seas = std::max(seas, wa::render_stats(v.r).zone_seas);
                    records = std::max(records, wa::render_stats(v.r).zone_sea_zones);
                }
            }
            std::printf("tier %u, the %.0f m/s zone (%u zone seas evolved, %u records): the depth pre-pass %.4f m rms, %.4f m worst from sample_water over %u points\n",
                        static_cast<unsigned>(tier), static_cast<double>(kWinds[k]), seas, records, rms_of(d), d.worst, d.count);
            JAGE_CHECK(seas == 3 && records == 3 && d.count == 14);
            JAGE_CHECK(rms_of(d) <= 0.02 && d.worst <= 0.05);
        }
    }
    // seas whose zones are in view are made in the frame that first draws them, at every tier, none on a job
    JAGE_CHECK(wa::render_stats(v.r).zone_sea_builds == 9 && wa::render_stats(v.r).zone_sea_jobs == 0);
}

// Acceptance (manual 37, "The sea in weather zones"): a zone sea is made on a job within the pre-roll, so the frame its zone enters the
// range makes nothing, and the picture outside the range is the zone-less world's; the frame times across the entry, on the job system.
JAGE_TEST(zone_entry, a_zone_sea_is_made_before_its_zone_enters_the_drawn_range) {
    jage::jobs::start();
    const StopJobs stop_early;
    e::World w, bare;
    const e::Entity oe = boat_sea(w), be = boat_sea(bare);
    wind_zone(w, 0, 14);  // faces at x -200 and 200
    w.get<wa::Ocean>(oe)->render_distance = 1000;
    bare.get<wa::Ocean>(be)->render_distance = 1000;
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-zone-entry-test");
    if (!dev) return;
    SeaView v(*dev, w), b(*dev, bare);
    b.require_stopped = true;
    const StopJobs stop_first;
    constexpr double kReach = 1000, kPreRoll = 250;
    rn::RenderSettings s;
    s.width = 96;
    s.height = 54;
    std::vector<double> ms;
    int built_at = -1, entered_at = -1, released_at = -1;
    std::uint32_t builds = 0, jobs = 0;
    bool same_outside = true;
    std::string error;
    // in from 1300 m beyond the zone's face (the pre-roll ends at 1250 m) to 600 m inside the range, then out again, 25 m a frame, the camera 30 m up facing the zone
    std::vector<double> path;
    for (double d = 1300; d >= 600; d -= 25) path.push_back(d);
    for (double d = 600; d <= 1800; d += 25) path.push_back(d);
    for (std::size_t f = 0; f < path.size(); ++f) {
        const double distance = path[f];
        for (e::World* x : {&w, &bare}) {
            const e::Entity cam = x == &w ? v.cam : b.cam;
            x->get<Transform>(cam)->position = {static_cast<float>(200.0 + distance), 30, -120};
            x->get<Transform>(cam)->rotation = {-0.18301270f, 0.68301270f, 0.18301270f, 0.68301270f};
        }
        s.time_seconds = 20.0 + static_cast<double>(f) / 60.0;
        std::vector<float> zoned, plain;
        const auto t0 = std::chrono::steady_clock::now();
        if (!v.r.render_to_float(w, s, zoned, error)) { JAGE_CHECK(false); return; }
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        // before the entry the job gets the time it needs between frames (this thread runs it when the pool has no other), so the frame that takes its spectra is the same on every host
        if (distance > kReach) {
            for (const auto settled = std::chrono::steady_clock::now() + std::chrono::seconds(60); jage::jobs::outstanding() != 0 && std::chrono::steady_clock::now() < settled;)
                if (!jage::jobs::help_once()) jage::platform::yield_thread();
            const bool jobs_settled_between_frames = jage::jobs::outstanding() == 0;
            if (!jobs_settled_between_frames) { JAGE_CHECK(jobs_settled_between_frames); return; }
        }
        // the zone-less world is read outside the range only
        if (distance > kReach && !b.r.render_to_float(bare, s, plain, error)) { JAGE_CHECK(false); return; }
        const wa::RenderStats rs = wa::render_stats(v.r);
        if (rs.zone_sea_builds > builds && built_at < 0) built_at = static_cast<int>(f);
        builds = rs.zone_sea_builds;
        jobs = rs.zone_sea_jobs;
        if (f > 0 && path[f] < path[f - 1] && distance <= kReach && entered_at < 0) entered_at = static_cast<int>(f);
        if (f > 0 && path[f] > path[f - 1] && rs.zone_seas == 0 && released_at < 0) released_at = static_cast<int>(f);
        if (distance > kReach && zoned != plain && zoned.size() == plain.size()) {
            same_outside = false;
            std::size_t first = 0, count = 0;
            double most = 0;
            for (std::size_t i = 0; i < zoned.size(); ++i) {
                const double e = std::fabs(static_cast<double>(zoned[i]) - static_cast<double>(plain[i]));
                if (e > 0 && count++ == 0) first = i;
                most = std::max(most, e);
            }
            std::printf("  at %.0f m (%u zone seas, %u records) %zu values differ, worst %.6f, the first at row %zu column %zu\n", distance, rs.zone_seas,
                        rs.zone_sea_zones, count, most, first / 4 / s.width, first / 4 % s.width);
        }
    }
    std::vector<double> sorted = ms;
    std::sort(sorted.begin(), sorted.end());
    const double median = sorted[sorted.size() / 2];
    const auto around = [&](int at) {
        double most = 0;
        for (int f = std::max(0, at - 2); f <= std::min(static_cast<int>(ms.size()) - 1, at + 2); ++f) most = std::max(most, ms[static_cast<std::size_t>(f)]);
        return most;
    };
    double pre_roll_most = 0;
    for (std::size_t f = 0; f < path.size() && static_cast<int>(f) <= entered_at; ++f) if (path[f] <= kReach + kPreRoll) pre_roll_most = std::max(pre_roll_most, ms[f]);
    std::printf("zone sea made %.0f m from the zone (the range %.0f m, its pre-roll %.0f m), entering the range at frame %d: frame time median %.2f ms, %.2f ms the frame that made it, at most %.2f ms from the pre-roll to the entry and %.2f ms within two frames of the entry; released at %.0f m; %u builds, %u of them on a job; outside the range the world's picture: %s\n",
                built_at >= 0 ? path[static_cast<std::size_t>(built_at)] : -1.0, kReach, kPreRoll, entered_at, median, built_at >= 0 ? ms[static_cast<std::size_t>(built_at)] : -1.0, pre_roll_most,
                entered_at >= 0 ? around(entered_at) : -1.0, released_at >= 0 ? path[static_cast<std::size_t>(released_at)] : -1.0, builds, jobs, same_outside ? "yes" : "no");
    if (entered_at >= 2) std::printf("  frame times around the entry: %.2f %.2f [%.2f] %.2f %.2f ms\n", ms[static_cast<std::size_t>(entered_at) - 2], ms[static_cast<std::size_t>(entered_at) - 1],
                                     ms[static_cast<std::size_t>(entered_at)], ms[static_cast<std::size_t>(entered_at) + 1], ms[static_cast<std::size_t>(entered_at) + 2]);
    // the spectra come from a job: the frame that reserves the slot makes none of them
    JAGE_CHECK(built_at >= 0 && entered_at > built_at && builds == 1 && jobs == 1);
    // and the job turned them to the epoch: of the two seas' uploads the frames turned the world's alone
    JAGE_CHECK(wa::render_stats(v.r).epoch_uploads_ahead > 0 && wa::render_stats(v.r).epoch_uploads == 2 * wa::render_stats(v.r).epoch_uploads_ahead);
    if (built_at < 0 || released_at < 0) { JAGE_CHECK(false); return; }
    JAGE_CHECK(path[static_cast<std::size_t>(built_at)] <= kReach + kPreRoll && path[static_cast<std::size_t>(built_at)] > kReach);
    JAGE_CHECK(released_at > entered_at && path[static_cast<std::size_t>(released_at)] > kReach + 2 * kPreRoll);
    JAGE_CHECK(same_outside);
}

// Bug (manual 37, "The epoch's cost"): thirty days in, the spectra a zone sea's job hands over are the bits a frame that makes the sea uploads.
JAGE_TEST(zone_entry, a_zone_sea_made_on_a_job_thirty_days_in_has_the_spectrum_a_frame_turns) {
    jage::jobs::start(4);
    const StopJobs stop_early;
    e::World pre_roll, inside;
    const e::Entity pe = boat_sea(pre_roll), ie = boat_sea(inside);
    wind_zone(pre_roll, 0, 14);  // faces at x -200 and 200
    wind_zone(inside, 0, 14);
    pre_roll.get<wa::Ocean>(pe)->render_distance = 1000;
    inside.get<wa::Ocean>(ie)->render_distance = 1000;
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-zone-epoch-test");
    if (!dev) return;
    SeaView job(*dev, pre_roll), frame(*dev, inside);
    frame.require_stopped = true;
    const StopJobs stop_first;
    // 1200 m beyond the zone's face is in its pre-roll (the range 1000 m, the pre-roll 250 m): a job makes the sea; 600 m is in the range: the frame does
    const auto place = [](e::World& world, const SeaView& view, double distance) {
        world.get<Transform>(view.cam)->position = {static_cast<float>(200.0 + distance), 30, -120};
        world.get<Transform>(view.cam)->rotation = {-0.18301270f, 0.68301270f, 0.18301270f, 0.68301270f};
    };
    place(pre_roll, job, 1200);
    place(inside, frame, 600);
    constexpr double kStart = 2592000;  // thirty days in, the start of an epoch
    rn::RenderSettings s;
    s.width = 96;
    s.height = 54;
    s.time_seconds = kStart + 10;
    std::vector<float> px;
    std::string error;
    // the job's world: the first frame starts the job, the next one takes its spectra; the other world's first frame makes the sea
    JAGE_CHECK(job.r.render_to_float(pre_roll, s, px, error) && settle_jobs());
    s.time_seconds = kStart + 10 + 1.0 / 60;
    JAGE_CHECK(job.r.render_to_float(pre_roll, s, px, error));
    s.time_seconds = kStart + 10;
    JAGE_CHECK(frame.r.render_to_float(inside, s, px, error));
    const wa::RenderStats made_on_job = wa::render_stats(job.r), made_in_frame = wa::render_stats(frame.r);
    JAGE_CHECK(made_on_job.zone_sea_builds == 1 && made_on_job.zone_sea_jobs == 1 && made_on_job.epoch_uploads_ahead > 0 && made_on_job.epoch_uploads == 2 * made_on_job.epoch_uploads_ahead);
    JAGE_CHECK(made_in_frame.zone_sea_builds == 1 && made_in_frame.zone_sea_jobs == 0 && made_in_frame.epoch_uploads_ahead == 0 && made_in_frame.epoch_uploads == made_on_job.epoch_uploads);
    // the zone sea is slot 1: the spectrum of each of its table sets, the job's turn against the frame's
    for (std::uint32_t set = 0; set < 2; ++set) {
        std::vector<float> from_job, from_frame;
        const bool read_job = wa::read_ocean_buffer(job.r, wa::OceanBuffer::Spectrum, from_job, set, 1);
        const bool read_frame = wa::read_ocean_buffer(frame.r, wa::OceanBuffer::Spectrum, from_frame, set, 1);
        JAGE_CHECK(read_job == read_frame && (set > 0 || read_job));
        JAGE_CHECK(from_job == from_frame);
    }
}

// Acceptance (manual 38, "The fog layer"): a lake at 1000 m, above the layer, with a white body keeps the clear day's colour within 3 percent; a sun without the layer gives about 0.6 of it.
JAGE_TEST(fog_layer, a_lake_above_the_layer_is_lit_by_the_clear_days_sun) {
    namespace wk = jage::weather;
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-fog-layer-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    wk::attach_renderer(r);
    wa::link_water_components();
    rn::RenderSettings s;
    s.width = 128;
    s.height = 72;
    s.msaa = 1;
    s.post = false;
    s.shadow_distance = 200;
    s.time_seconds = 4;
    // the stage at 10:00 over the layer or the clear day, a camera 15 m over a lake whose surface is at 1000 m looking 45 degrees down at it
    const auto frame = [&](float density) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(r, w, 10, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.rain = 0;
        we.fog_density = 0.0002f;
        we.fog_layer_density = density;
        we.fog_layer_height = 150;
        w.get<Transform>(st.camera)->position = {0, 1015, 0};
        w.get<Transform>(st.camera)->rotation = look_along(0, -1, -1);
        w.get<rn::Camera>(st.camera)->far_plane = 20000;
        const e::Entity oe = w.create<Transform, wa::Ocean>();
        w.get<Transform>(oe)->position = {0, -1, 0};
        w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {0, 995, 0};
        wa::Water& water = *w.get<wa::Water>(lake);
        water.size = {200, 10, 200};
        water.deep_color = {1, 1, 1, 1};
        water.foam = 0;
        std::vector<float> px;
        if (!r.render_to_float(w, s, px, error) || !r.render_to_float(w, s, px, error) || px.size() != std::size_t{s.width} * s.height * 4) return -1.0;
        return static_cast<double>(px[(std::size_t{s.height / 2} * s.width + s.width / 2) * 4 + 1]);
    };
    const double clear = frame(0), layer = frame(0.0039f);
    std::printf("a lake at 1000 m from 15 m over it: green %.4f on the clear day, %.5f of it over the layer's day\n", clear, layer / std::max(clear, 1e-9));
    JAGE_CHECK(clear > 0.01 && layer > 0);
    JAGE_CHECK(std::fabs(layer / std::max(clear, 1e-9) - 1) < 0.03);
    wk::detach_renderer(r);
    wa::detach_renderer(r);
}

// a tower's dark face before a low sun: the scene shadows' jitter leaves no blotches in the haze before it
JAGE_TEST(world_stage, a_towers_face_in_the_haze_has_no_blotches) {
    namespace wk = jage::weather;
    wa::link_world_stage();
    if (jage::test::create_native_device("jage-shaft-blotches") == nullptr) return;
    wk::CaptureOptions o;
    o.world = true; o.post = true;
    o.width = 1920; o.height = 1080; o.timing_frames = 1;
    wk::CaptureTime low;
    JAGE_CHECK(wk::capture_time_from("low", low));
    o.times = {low};
    o.weathers = {wk::CaptureWeather::Scattered};
    o.cameras = {wk::CaptureCamera::Sun};
    o.qualities = {wk::WaterWeatherTier::High, wk::WaterWeatherTier::Medium};
    o.off = {wk::CaptureOff::Shafts};
    const jage::test::TempDir dir("jage-shaft-blotches", false);
    o.out_dir = dir.path();
    std::vector<wk::CaptureShot> shots;
    std::string error;
    JAGE_CHECK(wk::capture_sky(o, shots, error) && shots.size() == 4);
    if (shots.size() != 4) { std::printf("    %s\n", error.c_str()); return; }
    constexpr int kX = 862, kY = 385, kW = 54, kH = 170, kR = 20;
    for (std::size_t i = 0; i < 4; i += 2) {
        std::vector<double> d(static_cast<std::size_t>(kW * kH), 0.0);
        for (std::size_t j = 0; j < 2; ++j) {
            jage::assets::Image img;
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(jage::platform::read_file(shots[i + j].path, bytes) && jage::assets::decode_image(bytes, img, error) && img.width == o.width);
            if (img.width != o.width) return;
            for (int y = 0; y < kH; ++y) for (int x = 0; x < kW; ++x) {
                const std::uint8_t* p = img.pixels.data() + (static_cast<std::size_t>(kY + y) * o.width + static_cast<std::size_t>(kX + x)) * img.channels;
                d[static_cast<std::size_t>(y * kW + x)] += (shots[i + j].off.empty() ? 1.0 : -1.0) * (0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]);
            }
        }
        double worst = 0;
        for (int y = kR / 2; y < kH - kR / 2; y += 2) for (int x = kR / 2; x < kW - kR / 2; x += 2) {
            const int rx = std::min({kR, x, kW - 1 - x}), ry = std::min({kR, y, kH - 1 - y});
            double sum = 0;
            for (int v = y - ry; v <= y + ry; ++v) for (int u = x - rx; u <= x + rx; ++u) sum += d[static_cast<std::size_t>(v * kW + u)];
            worst = std::max(worst, std::abs(d[static_cast<std::size_t>(y * kW + x)] - sum / ((2 * rx + 1) * (2 * ry + 1))));
        }
        std::printf("    %s: the shafts' largest step from the face around a pixel %.2f of 255\n", i == 0 ? "high" : "medium", worst);
        JAGE_CHECK(worst < 2.5);
    }
}

// Acceptance (manual 38, "The world stage"): two builds alike, counts and placements within 1e-4 m of the reference; 16 room lights stand.
JAGE_TEST(world_stage, the_world_stage_is_the_same_on_every_build) {
    namespace wk = jage::weather;
    wa::link_world_stage();
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("world-stage-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wk::attach_renderer(r);
    wk::WorldStage stages[2];
    for (wk::WorldStage& ws : stages) {
        e::World w;
        wk::StageEntities st;
        JAGE_CHECK(wk::build_world_stage(r, w, 1, 12, wk::WeatherPreset::Overcast, wk::CloudTier::Layer, st, ws, error));
        wk::release_world_stage(r, w);
    }
    std::printf("the world stage: hash %016llx, %u entities, %u trees, %u room lights\n", static_cast<unsigned long long>(stages[0].hash), stages[0].entities, stages[0].trees, stages[0].lights);
    JAGE_CHECK(stages[0].hash == stages[1].hash && stages[0].entities == stages[1].entities);
    JAGE_CHECK(stages[0].trees >= 300 && stages[0].lights == 16);
    // counts and the hash's integer words exact in .u32, every float the hash takes within 1e-4 m in .f32
    std::vector<std::uint32_t> words = {stages[0].entities, stages[0].trees, stages[0].lights};
    words.insert(words.end(), stages[0].codes.begin(), stages[0].codes.end());
    const std::string stem = std::string(JAGE_STAGE_REFS) + "/world_stage";
    std::vector<std::uint32_t> ref_words;
    if (jage::test::read_u32_reference(stem + ".u32", words, ref_words)) JAGE_CHECK(jage::test::check_within("world stage counts and kinds", words, ref_words, 0));
    std::vector<float> ref_placements;
    if (jage::test::read_f32_reference(stem + ".f32", stages[0].placements, ref_placements)) {
        JAGE_CHECK(ref_placements.size() == stages[0].placements.size());
        JAGE_CHECK(jage::test::check_within("world stage placements", stages[0].placements, ref_placements, jage::test::Tolerance{1e-4, 0, 0}));
    }
    wk::detach_world_stage(r);
    wk::detach_renderer(r);
}

// Acceptance: looking straight up from the meadow the camera sees no ground, the clear zenith blue, and the overcast deck over most of the picture.
JAGE_TEST(world_lookup, the_look_up_camera_sees_sky_and_cloud_and_no_ground) {
    namespace wk = jage::weather;
    wa::link_world_stage();
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("world-lookup-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wk::attach_renderer(r);
    e::World w;
    wk::StageEntities st;
    wk::WorldStage ws;
    JAGE_CHECK(wk::build_world_stage(r, w, 1, 12, wk::WeatherPreset::Clear, wk::CloudTier::Auto, st, ws, error));
    JAGE_CHECK(wk::place_camera(w, st, &ws, wk::CaptureCamera::LookUp90, wk::kKeepAngle, wk::kKeepAngle, 0));
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_coverage = 0;
    we.cirrus = 0;
    rn::RenderSettings s;
    s.width = 160;
    s.height = 90;
    s.msaa = 1;
    s.post = false;
    s.time_seconds = 40;
    s.water_weather_tier = rn::WaterWeatherTier::High;
    const auto frames = [&](std::uint32_t n, std::vector<float>& px) {
        jage::scene::TransformSystem transforms;
        wk::reset_cloud_history(r);
        for (std::uint32_t f = 0; f < n; ++f) {
            if (!r.render_to_float(w, s, px, error)) return false;
            if (f == 0) (void)transforms.update(w);
        }
        return px.size() == std::size_t{s.width} * s.height * 4;
    };
    const auto lum = [](const std::vector<float>& px, std::size_t i) { return 0.2126f * px[i * 4] + 0.7152f * px[i * 4 + 1] + 0.0722f * px[i * 4 + 2]; };
    std::vector<float> ground, clear, deck;
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.clear_flags = rn::CameraClearFlags::SolidColor;
    cam.clear_color = {0, 0, 0, 1};
    JAGE_CHECK(frames(2, ground));
    cam.clear_flags = rn::CameraClearFlags::Skybox;
    JAGE_CHECK(frames(2, clear));
    wk::apply_capture_weather(we, wk::CaptureWeather::Overcast);
    JAGE_CHECK(frames(wk::kCloudConvergedFrames, deck));
    wk::release_world_stage(r, w);
    wk::detach_world_stage(r);
    wk::detach_renderer(r);
    if (ground.empty() || clear.empty() || deck.empty()) return;
    const std::size_t n = std::size_t{s.width} * s.height, centre = (std::size_t{s.height / 2} * s.width + s.width / 2);
    std::size_t geometry = 0, clouded = 0;
    for (std::size_t i = 0; i < n; ++i) {
        geometry += lum(ground, i) > 1e-4f ? 1u : 0u;
        // a grey deck as bright as the blue sky it covers is still the deck: any channel 10 percent off
        bool changed = false;
        for (std::size_t c = 0; c < 3; ++c) changed = changed || std::fabs(deck[i * 4 + c] - clear[i * 4 + c]) > 0.1f * std::max(clear[i * 4 + c], 1e-4f);
        clouded += changed ? 1u : 0u;
    }
    std::printf("looking up from the meadow: %zu of %zu pixels hold geometry, the zenith rgb %.4f %.4f %.4f, the overcast deck changes %zu pixels\n", geometry, n,
                static_cast<double>(clear[centre * 4]), static_cast<double>(clear[centre * 4 + 1]), static_cast<double>(clear[centre * 4 + 2]), clouded);
    JAGE_CHECK(geometry == 0);
    JAGE_CHECK(clear[centre * 4 + 2] > clear[centre * 4] && lum(clear, centre) > 0.01f);
    JAGE_CHECK(clouded * 2 >= n);
}

// A project without water: its census asks no stage of the water sets and makes none of their pipelines; one with a Water entity asks and lists them.
JAGE_TEST(material, a_project_without_water_asks_and_lists_no_water) {
    namespace r = jage::rhi;
    const jage::test::TempDir tmp("water-census-content", false);
    const jage::jobs::ScopedStart own_jobs;  // the two censuses compile side by side
    enum class Has { Nothing, Road, Pond, River };
    std::size_t fall_stages = 0;  // of the last one: a waterfall's
    std::size_t plain_stages = 0;  // of all: forward stages of the water no pipeline draws with, its surfaces being blended
    const auto water_listed = [&](Has has, std::size_t& listed, std::size_t& recorded, std::size_t& stages, bool& known) {
        const bool with_water = has == Has::Pond || has == Has::River;
        bool start_hdr = false, start_ldr = false;
        fall_stages = 0;
        const std::string dir = jage::platform::join(tmp.path(), has == Has::River ? "river" : has == Has::Road ? "road" : with_water ? "with" : "without");
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(dir, "WaterCensus", error));
        jage::scene::Project project;
        JAGE_CHECK(project.open(dir, error));
        if (has != Has::Nothing) {
            std::string scene;
            JAGE_CHECK(project.scene_path("main", "", scene, error));
            jage::scene::Document doc;
            std::vector<jage::scene::Issue> issues;
            JAGE_CHECK(doc.load(scene, issues));
            jage::core::json::Value water;
            jage::core::json::ParseError perr;
            JAGE_CHECK(jage::core::json::parse(has == Has::River ? R"({ "kind": "River" })" : R"({ "kind": "Lake" })", water, perr));
            jage::scene::Entity& body = doc.create("Pond", {});
            if (with_water) body.components["Water"] = water;
            if (has != Has::Pond) body.components["Spline"] = body.components["SplineSweep"] = jage::core::json::Value(jage::core::json::Object{});
            JAGE_CHECK(doc.save());
        }
        rn::ShaderCensus census;
        rn::scan_census_content(project, census);
        known = census.content_known && census.content_components.contains("Water") == with_water;
        // the scan finds what a set names and nothing else: the falls' set asks for both
        JAGE_CHECK(census.content_components.contains("SplineSweep") == (has == Has::Road || has == Has::River));
        std::unique_ptr<r::Device> dev = jage::test::create_native_device("water-census-content");
        if (!dev) return false;
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        wa::attach_renderer(rnd);
        r::record_pipelines(true);
        rn::RenderSettings s;
        s.width = 64; s.height = 36; s.msaa = 1; s.scene_clipmap = rn::SceneClipmapTier::Off;
        // a release build stops at a stage the census asks for and water.slang does not have
        struct Failed { std::size_t water = 0; jage::core::DiagnosticSink prev = nullptr; void* prev_user = nullptr; } failed;
        failed.prev = jage::core::diagnostic_sink(&failed.prev_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
            auto* f = static_cast<Failed*>(user);
            if (d.severity == jage::core::Severity::Error && d.message.contains("water.slang")) ++f->water;
            if (f->prev != nullptr) f->prev(d, f->prev_user);
        }, &failed);
        stages = 0;
        const rn::CensusReport report{.stage = [&](const jage::shaders::CompileRequest& req, const jage::shaders::CompileResult&) {
                                          const std::string_view file = jage::platform::file_name(req.source_path);
                                          if (file == "water_fall.slang") ++fall_stages;
                                          if (file == "water.slang" && req.entry == "fsMain4") {
                                              const auto has_define = [&](const char* name) { return std::ranges::find(req.defines, name) != req.defines.end(); };
                                              if (has_define("JAGE_SCENE_LDR=1")) start_ldr = true;
                                              else if (!has_define("JAGE_FORWARD_MOTION=1") && !has_define("JAGE_FORWARD_DEPTH=1")) start_hdr = true;
                                          }
                                          if (file == "water.slang" && req.entry.starts_with("fsMain") && std::find(req.defines.begin(), req.defines.end(), "JAGE_BLENDED=1") == req.defines.end()) ++plain_stages;
                                          if (file == "water.slang" || file == "ocean.slang" || file == "wake.slang" || file == "water_shore.slang") ++stages;
                                      },
                                      .next = [](std::size_t) { return true; }};
        census.report = &report;
        const std::size_t asked = rnd.census(s, census);
        jage::core::set_diagnostic_sink(failed.prev, failed.prev_user);
        JAGE_CHECK(asked > 0 && failed.water == 0);
        JAGE_CHECK(start_hdr == with_water && start_ldr == with_water);
        const std::vector<std::uint8_t> list = r::recorded_pipelines_without(rnd.census_unlisted_groups());
        const std::vector<std::uint8_t> all = r::recorded_pipelines();
        r::record_pipelines(false);
        wa::detach_renderer(rnd);
        // the water material's programs (fsMain0 to fsMain40) and the wake
        const auto water = [](const std::vector<std::uint8_t>& l) {
            std::size_t n = 0;
            for (const r::ListedPipeline& p : r::describe_pipeline_list(l))
                if (p.second_entry == "fsWake" || (p.second_entry.size() >= 7 && p.second_entry.size() <= 8 && p.second_entry.starts_with("fsMain") && p.second_entry[6] >= '0' && p.second_entry[6] <= '9')) ++n;
            return n;
        };
        listed = water(list);
        recorded = water(all);
        return true;
    };
    std::size_t without_listed = 0, without_recorded = 0, without_stages = 0, with_listed = 0, with_recorded = 0, with_stages = 0;
    bool without_known = false, with_known = false;
    if (!water_listed(Has::Nothing, without_listed, without_recorded, without_stages, without_known)) return;
    JAGE_CHECK(fall_stages == 0);
    // a road is swept as a river is, and has no water
    std::size_t road_listed = 0, road_recorded = 0, road_stages = 0;
    bool road_known = false;
    JAGE_CHECK(water_listed(Has::Road, road_listed, road_recorded, road_stages, road_known) && road_known && fall_stages == 0 && road_stages == 0 && road_recorded == 0);
    JAGE_CHECK(water_listed(Has::Pond, with_listed, with_recorded, with_stages, with_known));
    // only a river falls
    const std::size_t pond_falls = fall_stages;
    std::size_t river_listed = 0, river_recorded = 0, river_stages = 0;
    bool river_known = false;
    JAGE_CHECK(water_listed(Has::River, river_listed, river_recorded, river_stages, river_known));
    std::printf("    a waterfall's stages: %zu with a pond, %zu with a river; %zu plain ones of the water\n", pond_falls, fall_stages, plain_stages);
    JAGE_CHECK(plain_stages == 0);
    JAGE_CHECK(pond_falls == 0 && fall_stages >= 9 && river_recorded > with_recorded && river_listed == river_recorded);
    std::printf("    without water: %zu water stages asked, %zu of %zu water pipelines listed; with a Water entity: %zu stages, %zu of %zu\n", without_stages, without_listed, without_recorded,
                with_stages, with_listed, with_recorded);
    JAGE_CHECK(without_known && with_known);
    JAGE_CHECK(without_stages == 0 && without_recorded == 0 && without_listed == 0);
    JAGE_CHECK(with_stages > 0 && with_recorded > 0 && with_listed == with_recorded);
}

// A start without water ends with no water pipeline made or waited for. After it the stand-ins' own thread makes one, and a lake draws with it at once.
JAGE_TEST(material, a_start_without_water_leaves_one_plain_water_pipeline_for_after_it_and_a_lake_draws_with_it_at_once) {
    namespace r = jage::rhi;
    const jage::jobs::ScopedStart own_jobs;
    const auto dev = jage::test::create_native_device("water-start");
    if (!dev) return;
    const std::uint64_t self = jage::platform::current_thread_id();
    for (const bool beside : {false, true}) {  // a player's start, and a renderer's on a thread of its own
        std::size_t on_frame = 0, off_frame = 0;
        const auto count = [&] {
            for (const r::NotedObject& o : r::take_noted_objects())
                if (o.kind == "pipeline" && o.name == "renderer-" + std::string(rn::kJageWater)) ++(o.thread == self ? on_frame : off_frame);
        };
        r::note_objects(true);
        (void)r::take_noted_objects();
        rn::Renderer rnd(*dev);
        std::string error;
        if (!beside) (void)rnd.shader_maker();
        JAGE_CHECK(rnd.init(error));
        if (beside) rnd.run_start_work();
        count();
        JAGE_CHECK(on_frame == 0 && off_frame == 0);
        wa::attach_renderer(rnd);
        wa::link_water_components();
        rn::link_renderer_components();
        e::World w;
        const auto cam = w.create<Transform, rn::Camera>();
        w.get<Transform>(cam)->position = {0, 6, 0};
        w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
        w.get<rn::Camera>(cam)->main = true;
        w.advance_tick();
        rn::RenderSettings s;
        s.width = 48; s.height = 48; s.msaa = 1; s.post = false;
        s.water_surface_detail = rn::WaterSurfaceDetail::Full;
        s.scene_clipmap = rn::SceneClipmapTier::Off;
        std::vector<std::uint8_t> px;
        const auto draw = [&] { return rnd.render_to_image(w, s, px, error); };
        rnd.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        JAGE_CHECK(wa::tests::draws_until_rest(rnd, draw));
        count();
        JAGE_CHECK(on_frame == 0 && off_frame == 0 && rnd.threaded_jobs_unfinished() == 0 && !rnd.plain_water_comes());
        // a player that makes only what is drawn leaves it alone
        rnd.set_plain_water_ahead(false);
        rnd.start_is_over();
        JAGE_CHECK(wa::tests::draws_until_rest(rnd, draw));
        count();
        JAGE_CHECK(on_frame == 0 && off_frame == 0);
        rnd.set_plain_water_ahead(true);
        const std::uint64_t asked = rnd.threaded_jobs_asked();
        JAGE_CHECK(wa::tests::draws_until_rest(rnd, draw));
        count();
        JAGE_CHECK(on_frame == 0 && off_frame == 1);
        JAGE_CHECK(rnd.threaded_jobs_asked() == asked);  // nothing that waits for programs sees it
        std::size_t forms = 1;
        if (r::supported_samples(dev->capabilities(), 4) == 4) {
            s.msaa = 4;
            do JAGE_CHECK(wa::tests::draws_until_rest(rnd, draw)); while (rnd.stats().held_settings);
            JAGE_CHECK(wa::tests::draws_until_rest(rnd, draw));
            forms = 2;
        }
        count();
        JAGE_CHECK(on_frame == 0 && off_frame == forms);
        const auto dry = px;
        const auto lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {0, -1, 0};
        w.get<wa::Water>(lake)->size = {100, 2, 100};
        w.advance_tick();
        JAGE_CHECK(draw() && px != dry && wa::render_stats(rnd).surfaces == 1 && rnd.stats().stand_in_draws == 1);
        count();
        std::printf("    %s: %zu plain water pipelines on the frame's thread, %zu beside it, the lake's first frame with %u\n", beside ? "a renderer beside the window" : "a player", on_frame, off_frame, rnd.stats().stand_in_draws);
        JAGE_CHECK(on_frame == 0 && off_frame == forms && rnd.threaded_waits() == 0);
        r::note_objects(false);
        rnd.set_threaded_pipelines(false);
        wa::detach_renderer(rnd);
    }
}

// A lake in the first frame of a start asks for its plain surface, and the count of the work in the making holds it.
JAGE_TEST(material, a_lake_in_the_first_frame_of_a_start_asks_for_its_plain_surface_and_is_waited_for) {
    namespace r = jage::rhi;
    const jage::jobs::ScopedStart own_jobs;
    const auto dev = jage::test::create_native_device("water-first-frame");
    if (!dev) return;
    rn::Renderer rnd(*dev);
    std::string error;
    (void)rnd.shader_maker();
    JAGE_CHECK(rnd.init(error));
    wa::attach_renderer(rnd);
    wa::link_water_components();
    rn::link_renderer_components();
    e::World w;
    const auto cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 6, 0};
    w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    w.get<rn::Camera>(cam)->main = true;
    const auto lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, -1, 0};
    w.get<wa::Water>(lake)->size = {100, 2, 100};
    w.advance_tick();
    rn::RenderSettings s;
    s.width = 48; s.height = 48; s.msaa = 1; s.post = false;
    s.water_surface_detail = rn::WaterSurfaceDetail::Full;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    const std::uint64_t self = jage::platform::current_thread_id();
    std::size_t on_frame = 0, off_frame = 0;
    std::vector<std::uint8_t> px;
    r::note_objects(true);
    (void)r::take_noted_objects();
    rnd.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);  // the lake's own program is held
    int frames = 0;
    bool drawn = false;
    for (const jage::test::HangDeadline limit(120.0); limit.open() && !drawn;) {
        if (!rnd.render_to_image(w, s, px, error)) break;
        ++frames;
        JAGE_CHECK(rnd.threaded_jobs_unfinished() != 0);
        drawn = rnd.stats().stand_in_draws == 1;
    }
    for (const r::NotedObject& o : r::take_noted_objects())
        if (o.kind == "pipeline" && o.name == "renderer-" + std::string(rn::kJageWater)) ++(o.thread == self ? on_frame : off_frame);
    r::note_objects(false);
    std::printf("    the lake stands plain after %d frames, %zu pipelines on the frame's thread, %zu beside it, %llu counted\n", frames, on_frame, off_frame, static_cast<unsigned long long>(rnd.threaded_pipelines_made()));
    JAGE_CHECK(drawn && wa::render_stats(rnd).surfaces == 1 && on_frame == 0 && off_frame == 1);
    JAGE_CHECK(rnd.threaded_pipelines_made() == 1 && rnd.threaded_stages_made() != 0 && rnd.threaded_waits() == 0);
    rnd.set_threaded_pipelines(false);
    wa::detach_renderer(rnd);
}

// Bug: a lake that was not in view when play began asked for its surface with the turn that showed it, and stood plain until the driver had made it.
JAGE_TEST(material, a_lake_out_of_view_has_its_own_surface_in_the_first_frame_that_shows_it) {
    const jage::jobs::ScopedStart own_jobs;
    const auto dev = jage::test::create_native_device("water-out-of-view");
    if (!dev) return;
    for (const bool ahead : {false, true}) {
        rn::Renderer rnd(*dev);
        std::string error;
        JAGE_CHECK(rnd.init(error));
        rnd.run_start_work();
        rnd.set_world_programs_ahead(ahead);
        wa::attach_renderer(rnd);
        wa::link_water_components();
        rn::link_renderer_components();
        const jage::schema::Quat down{-0.70710678f, 0, 0, 0.70710678f}, up{0.70710678f, 0, 0, 0.70710678f};
        e::World w;
        const auto cam = w.create<Transform, rn::Camera>();
        w.get<Transform>(cam)->position = {0, 6, 0};
        w.get<Transform>(cam)->rotation = down;
        w.get<rn::Camera>(cam)->main = true;
        w.advance_tick();
        rn::RenderSettings s;
        s.width = 48; s.height = 48; s.msaa = 1; s.post = false;
        s.water_surface_detail = rn::WaterSurfaceDetail::Full;
        s.scene_clipmap = rn::SceneClipmapTier::Off;
        std::vector<std::uint8_t> dry, px;
        const auto draw = [&] { return rnd.render_to_image(w, s, px, error); };
        rnd.set_threaded_pipelines(true, 0, 0);
        JAGE_CHECK(wa::tests::draws_until_world_is_made(rnd, draw));
        dry = px;
        w.get<Transform>(cam)->rotation = up;
        const auto lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {0, -1, 0};
        w.get<wa::Water>(lake)->size = {100, 2, 100};
        w.advance_tick();
        rnd.start_is_over();
        JAGE_CHECK(wa::tests::draws_until_world_is_made(rnd, draw));
        JAGE_CHECK(rnd.stats().water_draws == 0);
        const std::uint64_t named = rnd.world_programs().asked, counted = rnd.threaded_jobs_asked();
        w.get<Transform>(cam)->rotation = down;
        w.advance_tick();
        JAGE_CHECK(draw() && px != dry && rnd.stats().water_draws == 1);
        std::printf("    %s: %llu draws named, the first frame of the lake shows %u plain surfaces, %llu jobs counted before it\n", ahead ? "with what the world holds" : "with what is in view alone",
                    static_cast<unsigned long long>(named), rnd.stats().stand_in_draws, static_cast<unsigned long long>(counted));
        JAGE_CHECK((named != 0) == ahead && rnd.stats().stand_in_draws == (ahead ? 0u : 1u));
        rnd.set_threaded_pipelines(false);
        wa::detach_renderer(rnd);
    }
}

// Bug: the plain surface of water waited until a frame found nothing else in the making, so a lake shown early in play was missing instead of plain.
JAGE_TEST(material, a_lake_out_of_view_has_its_plain_surface_while_a_drawn_program_is_still_in_the_making) {
    namespace r = jage::rhi;
    const jage::jobs::ScopedStart own_jobs;
    const auto dev = jage::test::create_native_device("water-plain-early");
    if (!dev) return;
    rn::Renderer rnd(*dev);
    std::string error;
    JAGE_CHECK(rnd.init(error));
    rnd.run_start_work();
    rnd.set_world_programs_ahead(true);
    wa::attach_renderer(rnd);
    wa::link_water_components();
    rn::link_renderer_components();
    rnd.bind_mesh(0x9f01, rnd.meshes().add_primitive("water/held", rn::make_cube(1)));
    e::World w;
    const auto cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 6, 0};
    w.get<Transform>(cam)->rotation = {0.70710678f, 0, 0, 0.70710678f};
    w.get<rn::Camera>(cam)->main = true;
    const auto box = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(box)->position = {0, 10, 0};
    w.get<rn::MeshRenderer>(box)->mesh.id = 0x9f01;
    const auto lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, -1, 0};
    w.get<wa::Water>(lake)->size = {100, 2, 100};
    w.advance_tick();
    rn::RenderSettings s;
    s.width = 48; s.height = 48; s.msaa = 1; s.post = false;
    s.water_surface_detail = rn::WaterSurfaceDetail::Full;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    std::vector<std::uint8_t> px;
    r::note_objects(true);
    (void)r::take_noted_objects();
    rnd.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);  // the box's program is held for the whole test
    rnd.start_is_over();
    std::size_t plain = 0;
    int frames = 0;
    for (const jage::test::HangDeadline limit(120.0); limit.open() && plain == 0; ++frames) {
        JAGE_CHECK(rnd.render_to_image(w, s, px, error));
        for (const r::NotedObject& o : r::take_noted_objects()) plain += o.kind == "pipeline" && o.name == "renderer-" + std::string(rn::kJageWater) ? 1u : 0u;
    }
    r::note_objects(false);
    std::printf("    %zu plain water pipelines after %d frames, %llu drawn jobs held, %llu draws of the world to come\n", plain, frames,
                static_cast<unsigned long long>(rnd.threaded_jobs_unfinished()), static_cast<unsigned long long>(rnd.world_programs().unfinished));
    JAGE_CHECK(plain == 1 && rnd.threaded_jobs_unfinished() != 0);
    JAGE_CHECK(rnd.world_programs().unfinished != 0);  // what is drawn comes first: the lake's own surface waits for the box
    rnd.set_threaded_pipelines(false);
    wa::detach_renderer(rnd);
}

// A sea first seen in play draws over the dry picture while the worker makes its waves.
JAGE_TEST(material, water_first_seen_in_play_is_built_off_the_frame) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device("water-off-frame");
    if (!dev) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    rn::Renderer rnd(*dev);
    std::string error;
    (void)rnd.shader_maker();
    JAGE_CHECK(rnd.init(error));
    wa::attach_renderer(rnd);
    wa::link_water_components();
    rn::link_renderer_components();
    e::World w;
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 8, -14};
    w.get<Transform>(cam)->rotation = {-0.2588f, 0, 0, 0.9659f};
    w.get<rn::Camera>(cam)->main = true;
    w.advance_tick();
    rn::RenderSettings s;
    s.width = 64; s.height = 36; s.msaa = 1; s.time_seconds = 100; s.scene_clipmap = rn::SceneClipmapTier::Off;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(rnd.render_to_image(w, s, px, error) && error.empty());
    const auto dry = px;
    rnd.set_threaded_pipelines(true, 0, 0);
    rnd.start_is_over();
    JAGE_CHECK(wa::tests::draws_until_rest(rnd, [&] { return rnd.render_to_image(w, s, px, error); }));
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    w.get<wa::Ocean>(oe)->tier = wa::OceanTier::Low;
    w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
    w.advance_tick();
    const std::uint64_t self = jage::platform::current_thread_id();
    r::note_objects(true);
    (void)r::take_noted_objects();
    std::uint32_t frames = 0, first_surfaces = 0, dry_frames = 0;
    bool pending = false;
    do {
        s.time_seconds += 1.0 / 60.0;
        JAGE_CHECK(rnd.render_to_image(w, s, px, error) && error.empty());
        if (++frames == 1) first_surfaces = wa::render_stats(rnd).surfaces;
        dry_frames += px == dry ? 1u : 0u;
        pending = pending || rnd.programs_in_making() != 0;
        JAGE_CHECK(wa::render_stats(rnd).pipelines || rnd.unsettled());  // a view at rest draws on until the waves are there
    } while ((!wa::render_stats(rnd).pipelines || rnd.programs_in_making() != 0) && frames < 100000);
    std::size_t water_on_frame = 0, water_off = 0;
    for (const r::NotedObject& o : r::take_noted_objects()) {
        if ((o.kind != "pipeline" && o.kind != "compute pipeline") || !(o.name.starts_with("water-") || o.name == "fullscreen-fsReflect")) continue;
        if (o.thread == self) { ++water_on_frame; std::printf("    water pipeline on the frame: %s\n", o.name.c_str()); }
        else ++water_off;
    }
    r::note_objects(false);
    std::printf("    the sea ready after %u frames (first frame %u surfaces); %zu water pipelines off the frame, %zu on it\n", frames, first_surfaces, water_off, water_on_frame);
    const std::uint32_t surfaces = wa::render_stats(rnd).surfaces;
    rnd.set_threaded_pipelines(false);
    if (own_jobs) jage::jobs::stop();
    wa::detach_renderer(rnd);
    JAGE_CHECK(first_surfaces == 1 && dry_frames == 0 && surfaces > 0);
    JAGE_CHECK(pending && rnd.programs_in_making() == 0 && !rnd.unsettled() && frames < 100000);
    JAGE_CHECK(water_off > 0 && water_on_frame == 0);
}

JAGE_TEST(material, a_refused_first_water_program_keeps_plain_water_and_reports_once) {
    const jage::jobs::ScopedStart own_jobs;
    auto dev = jage::test::create_native_device("water-refused");
    if (!dev) return;
    rn::Renderer rnd(*dev);
    std::string error;
    JAGE_CHECK(rnd.init(error));
    rnd.run_start_work();
    rnd.start_is_over();
    wa::attach_renderer(rnd);
    wa::link_water_components();
    rn::link_renderer_components();
    e::World w;
    const auto cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 6, 0};
    w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    w.get<rn::Camera>(cam)->main = true;
    rn::RenderSettings s;
    s.width = 48; s.height = 48; s.msaa = 1; s.post = false;
    s.water_surface_detail = rn::WaterSurfaceDetail::Full;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    std::vector<std::uint8_t> px;
    w.advance_tick();
    JAGE_CHECK(rnd.render_to_image(w, s, px, error));
    const auto dry = px;
    rnd.set_threaded_pipelines(true, 0);
    JAGE_CHECK(wa::tests::draws_until_rest(rnd, [&] { return rnd.render_to_image(w, s, px, error); }));
    rnd.set_threaded_pipelines(false);
    const auto lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, -1, 0};
    w.get<wa::Water>(lake)->size = {100, 2, 100};
    w.advance_tick();
    // Seed a refused pipeline in the cache before starting the worker.
    rnd.refuse_pipelines("material JAGE/Water");
    for (int i = 0; i < 3; ++i) JAGE_CHECK(rnd.render_to_image(w, s, px, error));
    JAGE_CHECK(!rnd.failed_pipelines().empty());
    rnd.refuse_pipelines({});
    rnd.set_threaded_pipelines(true, 0);
    const auto before = jage::core::errors_emitted();
    for (int i = 0; i < 8; ++i) {
        JAGE_CHECK(rnd.render_to_image(w, s, px, error));
        JAGE_CHECK(px != dry && rnd.stats().stand_in_draws == 1 && !rnd.unsettled());  // a refused program keeps no view drawing
    }
    JAGE_CHECK(jage::core::errors_emitted() == before + 1);
    rnd.set_threaded_pipelines(false);
    wa::detach_renderer(rnd);
}

// Global pass enumerator: water census lists ocean compute, depth/normal prepasses, screen-space reflection, wake and shore field pipelines.
JAGE_TEST(material, the_census_lists_water_prepass_reflection_and_wake_pipelines) {
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        std::unique_ptr<r::Device> dev = jage::test::create_native_device("water-census-rec");
        if (!dev) return;
        rn::Renderer rnd(*dev);
        std::string error;
        JAGE_CHECK(rnd.init(error));
        wa::attach_renderer(rnd);
        r::record_pipelines(true);
        rn::RenderSettings s;
        s.width = 64; s.height = 36; s.msaa = 1; s.scene_clipmap = rn::SceneClipmapTier::Off;
        JAGE_CHECK(rnd.census(s, rn::ShaderCensus{}) > 0);
        list = r::recorded_pipelines();
        r::record_pipelines(false);
        wa::detach_renderer(rnd);
    }
    {
        std::unique_ptr<r::Device> dev = jage::test::create_native_device("water-census-play");
        if (!dev) return;
        rn::Renderer rnd(*dev);
        std::string error;
        JAGE_CHECK(rnd.init(error));
        wa::attach_renderer(rnd);
        const std::size_t replayed = r::replay_pipelines(*dev, list);
        JAGE_CHECK(replayed > 0);
        e::World w;
        wa::link_water_components();
        rn::link_renderer_components();
        const e::Entity oe = w.create<Transform, wa::Ocean>();
        w.get<wa::Ocean>(oe)->tier = wa::OceanTier::High;
        w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
        w.get<wa::Ocean>(oe)->surf_height = 1;
        const e::Entity cam = w.create<Transform, rn::Camera>();
        w.get<Transform>(cam)->position = {0, 8, -14};
        w.get<Transform>(cam)->rotation = {-0.2588f, 0, 0, 0.9659f};
        w.get<rn::Camera>(cam)->main = true;
        const std::uint32_t cube_mesh = rnd.meshes().add_primitive("water-census-cube", rn::make_cube(2));
        rnd.bind_mesh(9100, cube_mesh);
        rnd.bind_material(9101, rnd.materials().default_material());
        const e::Entity tower = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(tower)->position = {0, 2, -26};
        w.get<rn::MeshRenderer>(tower)->mesh.id = 9100;
        w.get<rn::MeshRenderer>(tower)->material.id = 9101;
        wa::submit_wake(w, wa::steady_wake(0, 0, 90, 4.0f, 0, 60, 100, 12, 3.5f, 0.5f, 0.5f));
        w.advance_tick();
        rn::RenderSettings s;
        s.width = 64; s.height = 36; s.msaa = 1; s.time_seconds = 100; s.scene_clipmap = rn::SceneClipmapTier::Off;
        s.water_weather_tier = rn::WaterWeatherTier::High;
        std::vector<std::uint8_t> px;
        r::note_objects(true);
        (void)r::take_noted_objects();
        JAGE_CHECK(rnd.render_to_image(w, s, px, error) && error.empty());
        s.time_seconds += 1.0 / 60.0;
        JAGE_CHECK(rnd.render_to_image(w, s, px, error) && error.empty());
        const std::vector<r::NotedObject> noted = r::take_noted_objects();
        r::note_objects(false);
        std::size_t water_made = 0;
        for (const r::NotedObject& o : noted) {
            if (o.kind != "pipeline" && o.kind != "compute pipeline") continue;
            if (o.name.starts_with("water-") || o.name == "fullscreen-fsReflect" || o.name.starts_with("fullscreen-fsShore")) {
                ++water_made;
                std::printf("    water pipeline built in play: %s\n", o.name.c_str());
            }
        }
        const wa::RenderStats ws = wa::render_stats(rnd);
        const bool shore = dev->capabilities().binding != r::BindingModel::TextureSlots;
        std::printf("    [water] replayed %zu, reflection_passes %u, wake_passes %u, shore_fields %u, water built in play: %zu\n", replayed, ws.reflection_passes, ws.wake_passes, ws.shore_fields, water_made);
        wa::detach_renderer(rnd);
        JAGE_CHECK(ws.reflection_passes > 0 && ws.wake_passes > 0 && (ws.shore_fields > 0 || !shore) && water_made == 0);
    }
}

// Rendered ocean + weather zone + wake across a 1 km flat SceneOrigin shift at 700 km: frame stays continuous with no pop.
JAGE_TEST(origin_shift, rendered_ocean_and_wake_stay_invariant_across_1km_flat_shift) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-origin-shift-test");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    rn::link_renderer_components();

    e::World w;
    const e::Entity origin_e = w.create<jage::scene::SceneOrigin>();
    jage::scene::SceneOrigin* origin = w.get<jage::scene::SceneOrigin>(origin_e);
    origin->space = jage::scene::WorldSpace::Flat;
    origin->ecef = {700'000.0, 0.0, 700'000.0};

    const e::Entity we = w.create<jage::weather::Weather>();
    w.get<jage::weather::Weather>(we)->preset = jage::weather::WeatherPreset::Clear;
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Swell;
    w.get<wa::Ocean>(oe)->tier = wa::OceanTier::Low;
    w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Follow;
    const e::Entity ze = w.create<jage::scene::WorldPosition, Transform, jage::weather::WeatherZone>();
    w.get<jage::scene::WorldPosition>(ze)->ecef = {700'000.0, 0.0, 700'040.0};
    w.get<Transform>(ze)->position = {0.0f, 0.0f, 40.0f};
    w.get<jage::weather::WeatherZone>(ze)->shape = jage::weather::ZoneShape::Sphere;
    w.get<jage::weather::WeatherZone>(ze)->radius = 80.0f;
    w.get<jage::weather::WeatherZone>(ze)->blend = 20.0f;
    w.get<jage::weather::WeatherZone>(ze)->preset = jage::weather::WeatherPreset::Storm;
    const e::Entity light = w.create<Transform, rn::Light>();
    w.get<rn::Light>(light)->kind = rn::LightKind::Directional;
    w.get<rn::Light>(light)->intensity = 3.0f;
    w.get<Transform>(light)->rotation = {-0.35f, 0.2f, 0.0f, 0.915f};
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<rn::Camera>(cam)->main = true;
    w.get<rn::Camera>(cam)->fov = 58.0f;
    w.get<Transform>(cam)->position = {0.0f, 8.0f, -14.0f};
    w.get<Transform>(cam)->rotation = {-0.5f, 0.0f, 0.0f, 0.8660254f};

    wa::submit_wake(w, wa::steady_wake(700'000.0, 700'000.0, 0.0f, 10.0f, 0.0f, 30.0f, 12.0, 12.0f, 3.5f, 0.5f, 0.6f, 1.0f));
    rn::RenderSettings s;
    s.width = 96;
    s.height = 54;
    s.time_seconds = 12.0;

    // Warm up cascades, wake field and exposure at the initial origin, then capture before and after a 1 km flat shift.
    std::vector<float> px_before, px_after;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(r.render_to_float(w, s, px_before, error));

    // Rebase the local transforms with the flat origin so the world camera and zone stay put.
    const auto shift = [&](float metres) {
        origin->ecef.x += static_cast<double>(metres);
        w.get<Transform>(cam)->position.x -= metres;
        w.get<Transform>(ze)->position.x -= metres;
        JAGE_CHECK(r.render_to_float(w, s, px_after, error));
        const double diff = picture_difference(px_before, px_after);
        std::printf("  water.render.origin_shift: %.0f m flat shift at 700 km picture diff %.6f\n", static_cast<double>(metres), diff);
        return diff;
    };
    // The camera starts 416 m west of the grid point. A westward shift keeps it in the same local cell.
    s.rain_density = 0;
    const float grid = r.render_origin().x;
    JAGE_CHECK(r.render_to_float(w, s, px_before, error) && shift(-1024.0f) < 0.005);
    JAGE_CHECK(r.render_origin().x == grid);
    // Start back at the first grid point. A two-cell shift snaps to the same world texel even for fine streaks.
    s.rain_density = 1;
    origin->ecef.x += 1024.0;
    w.get<Transform>(cam)->position.x -= 1024.0f;
    w.get<Transform>(ze)->position.x -= 1024.0f;
    JAGE_CHECK(r.render_to_float(w, s, px_before, error));
    const double world_grid = r.world_origin_double().x;
    JAGE_CHECK(r.render_origin().x == grid && shift(2048.0f) < 0.005);
    JAGE_CHECK(r.world_origin_double().x == world_grid);
    wa::detach_renderer(r);
}

// Ocean waves and shore foam stay invariant across a non-grid horizontal and vertical Flat SceneOrigin shift (manual 18).
JAGE_TEST(origin_shift, shore_foam_and_ocean_stay_invariant_across_non_grid_flat_shift) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-flat-shore-origin-shift");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    rn::link_renderer_components();
    const std::uint32_t box_mesh = r.meshes().add_primitive("water-flat-shore/box", rn::make_cube(1.0f));
    rn::GpuMaterial mat{};
    mat.sampler = r.textures().sampler();
    mat.base_color[0] = 0.6f; mat.base_color[1] = 0.55f; mat.base_color[2] = 0.45f; mat.base_color[3] = 1.0f;
    const std::uint32_t sand_mat = r.materials().add("water-flat-shore/sand", mat, "Lit", false, false);
    r.bind_mesh(99401, box_mesh);
    r.bind_material(99402, sand_mat);

    e::World w;
    const e::Entity origin_e = w.create<jage::scene::SceneOrigin>();
    jage::scene::SceneOrigin* origin = w.get<jage::scene::SceneOrigin>(origin_e);
    origin->space = jage::scene::WorldSpace::Flat;
    origin->ecef = {0.0, 0.0, 0.0};
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Swell;
    w.get<wa::Ocean>(oe)->tier = wa::OceanTier::Low;
    w.get<wa::Ocean>(oe)->foam = 1.5f;
    // A sloped shoreline ramp crossing y = 0 right in front of the camera so shore foam draws across the edge.
    const e::Entity shore = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(shore)->position = {0.0f, -0.4f, 6.0f};
    w.get<Transform>(shore)->rotation = {-0.1045285f, 0.0f, 0.0f, 0.9945219f};
    w.get<Transform>(shore)->scale = {40.0f, 1.0f, 30.0f};
    w.get<rn::MeshRenderer>(shore)->mesh.id = 99401;
    w.get<rn::MeshRenderer>(shore)->material.id = 99402;
    const e::Entity light = w.create<Transform, rn::Light>();
    w.get<rn::Light>(light)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*w.get<rn::Light>(light), 3);
    w.get<Transform>(light)->rotation = {-0.35f, 0.2f, 0.0f, 0.915f};
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<rn::Camera>(cam)->main = true;
    w.get<rn::Camera>(cam)->fov = 58.0f;
    w.get<Transform>(cam)->position = {0.0f, 6.0f, -12.0f};
    w.get<Transform>(cam)->rotation = {-0.45f, 0.0f, 0.0f, 0.893f};

    rn::RenderSettings s;
    s.width = 96;
    s.height = 54;
    s.time_seconds = 12.0;
    s.rain_density = 0;
    s.post = false;
    std::vector<float> px_before, px_after;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(r.render_to_float(w, s, px_before, error));

    const double sx = 517.0, sy = 15.0, sz = -313.0;
    origin->ecef = {sx, sy, sz};
    for (const e::Entity ent : {oe, shore, cam}) {
        Transform* t = w.get<Transform>(ent);
        t->position.x -= static_cast<float>(sx);
        t->position.y -= static_cast<float>(sy);
        t->position.z -= static_cast<float>(sz);
    }
    w.advance_tick();
    JAGE_CHECK(r.render_to_float(w, s, px_after, error));
    const double diff = picture_difference(px_before, px_after);
    std::printf("  water.render.origin_shift: non-grid shift (517, 15, -313) picture diff %.6f\n", diff);
    JAGE_CHECK(diff < 0.005);
    wa::detach_renderer(r);
}
