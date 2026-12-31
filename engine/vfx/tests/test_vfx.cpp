// VFX (manual chapter 31): one test per acceptance line of the row, one per bug found.
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/tolerance.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/scene.hpp"
#include "jage/vfx/sprites.hpp"
#include "jage/vfx/vfx.hpp"
#include "../src/cpu_records.hpp"

#if defined(__APPLE__)
#include "../../rhi/src/metal/metal_faults.hpp"
#endif

namespace v = jage::vfx;
namespace sc = jage::schema;
using jage::ecs::Entity;

namespace {
bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

// one emitter entity with a Transform at `at`
Entity emitter(jage::ecs::World& w, const sc::Vec3& at = {}) {
    v::link_vfx_components();
    const Entity e = w.create<jage::scene::Transform, v::ParticleEmitter>();
    w.get<jage::scene::Transform>(e)->position = at;
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.auto_random_seed = false;
    m.seed = 7;
    return e;
}
void run(jage::ecs::World& w, float seconds, float dt = 1.0f / 60.0f) {
    jage::scene::TransformSystem t;
    v::System& s = v::system_for(w);
    for (float done = 0; done + 1e-5f < seconds; done += dt) { (void)t.update(w); s.update(dt, 1); }
}
std::size_t count(const jage::ecs::World& w, Entity e) { const auto* d = w.get_read<v::ParticleData>(e); return d != nullptr ? d->particles.size() : 0; }
// The form the renderer's particles take on its device (manual 31, "Drawing"); the CPU form says so in one line.
bool gpu_form(jage::renderer::Renderer& rn, bool say = true) {
    const bool gpu = v::gpu_simulates(rn);
    if (!gpu && say) std::printf("    %s simulates no particle on the GPU: every emitter takes the CPU path and expands by vertex capture\n", rn.device().capabilities().device_name.c_str());
    return gpu;
}
// One side of state_values, one snapshot after another in the order written; false when the words or floats run out.
struct StateReader {
    struct Points { std::vector<std::uint32_t> ids; std::vector<std::span<const float>> floats; };
    struct Part { std::uint32_t id = 0, seed = 0; std::span<const float> floats; };
    struct Emitter {
        std::vector<Part> particles;
        std::vector<std::uint32_t> state_words;
        std::span<const float> state;
        bool has_state = false, has_trail = false;
        Points trail;
    };
    std::span<const std::uint32_t> w;
    std::span<const float> f;
    std::size_t wi = 0, fi = 0;
    std::vector<Emitter> emitters;
    std::vector<std::pair<std::span<const float>, Points>> renderers;
    bool word(std::uint32_t& out) { if (wi >= w.size()) return false; out = w[wi++]; return true; }
    bool floats(std::size_t n, std::span<const float>& out) { if (f.size() - fi < n) return false; out = f.subspan(fi, n); fi += n; return true; }
    bool points(Points& out) {
        std::uint32_t n = 0;
        if (!word(n)) return false;
        for (std::uint32_t k = 0; k < n; ++k) {
            out.ids.emplace_back();
            out.floats.emplace_back();
            if (!word(out.ids.back()) || !floats(v::kStatePointFloats, out.floats.back())) return false;
        }
        return true;
    }
    void start(const v::StateValues& sv) { w = sv.words; f = sv.values; }
    [[nodiscard]] bool at_end() const { return wi == w.size() && fi == f.size(); }
    bool next() {
        emitters.clear();
        renderers.clear();
        std::uint32_t ne = 0, nr = 0, flag = 0;
        if (!word(ne) || !word(nr)) return false;
        for (std::uint32_t e = 0; e < ne; ++e) {
            Emitter& em = emitters.emplace_back();
            std::uint32_t n = 0;
            if (!word(n)) return false;
            for (std::uint32_t k = 0; k < n; ++k) {
                Part& pt = em.particles.emplace_back();
                if (!word(pt.id) || !word(pt.seed) || !floats(v::kStateParticleFloats, pt.floats)) return false;
            }
            if (!word(flag)) return false;
            em.has_state = flag != 0;
            if (em.has_state) {
                std::uint32_t x = 0;
                for (int k = 0; k < 8; ++k) { if (!word(x)) return false; em.state_words.push_back(x); }
                for (std::uint32_t c = 0; c < em.state_words.back(); ++c) { if (!word(x)) return false; em.state_words.push_back(x); }
                if (!floats(v::kStateFloats, em.state)) return false;
            }
            if (!word(flag)) return false;
            em.has_trail = flag != 0;
            if (em.has_trail && !points(em.trail)) return false;
        }
        for (std::uint32_t r = 0; r < nr; ++r) {
            auto& [clock, pts] = renderers.emplace_back();
            if (!floats(1, clock) || !points(pts)) return false;
        }
        return true;
    }
};

// Which emitters' particles a comparison holds, by index and both sides' live particles; an emitter left out keeps its state past the
// serial. `counts` holds live and trail point counts alone and no trail renderer: two worlds with other entity ids, so other seeds.
struct StatePart {
    std::function<bool(std::size_t, std::size_t, std::size_t)> emitter;
    bool counts = false;
};

// state_values against its reference: words exact, counts within 1 per emitter and trail, kinematics relative 1e-4, colours one level
bool state_within(const char* name, const v::StateValues& got, const v::StateValues& reference, double floor = 1e-5, const StatePart& part = {}) {
    StateReader a, b;
    a.start(got);
    b.start(reference);
    std::vector<std::uint32_t> words_a, words_b;
    std::vector<float> kin_a, kin_b, col_a, col_b;
    bool counts = true;
    const auto floats = [&](std::span<const float> x, std::span<const float> y, std::size_t colours) {
        kin_a.insert(kin_a.end(), x.begin(), x.end() - static_cast<std::ptrdiff_t>(colours));
        kin_b.insert(kin_b.end(), y.begin(), y.end() - static_cast<std::ptrdiff_t>(colours));
        col_a.insert(col_a.end(), x.end() - static_cast<std::ptrdiff_t>(colours), x.end());
        col_b.insert(col_b.end(), y.end() - static_cast<std::ptrdiff_t>(colours), y.end());
    };
    // points oldest first: either side may drop one oldest or newest point; the shift that leaves the most particle ids alike wins
    const auto points = [&](const std::string& what, const StateReader::Points& x, const StateReader::Points& y) {
        const std::size_t nx = x.ids.size(), ny = y.ids.size();
        if (nx > ny + 1 || ny > nx + 1) {
            std::printf("    %s: %zu points against %zu in the reference\n", what.c_str(), nx, ny);
            counts = false;
            return;
        }
        std::size_t best_x = 0, best_y = 0, best_n = std::min(nx, ny), best_same = 0;
        bool first = true;
        for (std::size_t sx = 0; sx <= 1 && sx <= nx; ++sx)
            for (std::size_t sy = 0; sy <= 1 && sy <= ny; ++sy) {
                const std::size_t n = std::min(nx - sx, ny - sy);
                if (n + 1 < std::max(nx, ny)) continue;
                std::size_t same = 0;
                for (std::size_t k = 0; k < n; ++k) same += x.ids[sx + k] == y.ids[sy + k] ? 1u : 0u;
                if (first || same > best_same) { best_x = sx; best_y = sy; best_n = n; best_same = same; first = false; }
            }
        for (std::size_t k = 0; k < best_n; ++k) {
            words_a.push_back(x.ids[best_x + k]);
            words_b.push_back(y.ids[best_y + k]);
            floats(x.floats[best_x + k], y.floats[best_y + k], 4);
        }
    };
    std::size_t live = 0, snapshots = 0;
    while (!a.at_end() || !b.at_end()) {
        if (!a.next() || !b.next() || a.emitters.size() != b.emitters.size() || a.renderers.size() != b.renderers.size()) {
            std::printf("    %s snapshot %zu: the state does not parse alike (%zu and %zu emitters, %zu and %zu trail renderers)\n", name, snapshots, a.emitters.size(), b.emitters.size(),
                        a.renderers.size(), b.renderers.size());
            return false;
        }
        ++snapshots;
        for (std::size_t e = 0; e < a.emitters.size(); ++e) {
            const StateReader::Emitter &x = a.emitters[e], &y = b.emitters[e];
            if (part.emitter && !part.emitter(e, x.particles.size(), y.particles.size())) {
                if (part.counts) continue;
                if (x.has_state != y.has_state) { std::printf("    %s emitter %zu: its state is on one side only\n", name, e); counts = false; continue; }
                if (!x.has_state) continue;
                words_a.insert(words_a.end(), x.state_words.begin() + 1, x.state_words.end());
                words_b.insert(words_b.end(), y.state_words.begin() + 1, y.state_words.end());
                floats(x.state, y.state, 0);
                continue;
            }
            std::unordered_map<std::uint32_t, std::size_t> at;
            for (std::size_t k = 0; k < y.particles.size(); ++k) at.emplace(y.particles[k].id, k);
            std::size_t matched = 0;
            for (const StateReader::Part& pt : x.particles) {
                const auto it = at.find(pt.id);
                if (it == at.end()) continue;
                ++matched;
                if (part.counts) break;
                const StateReader::Part& other = y.particles[it->second];
                words_a.push_back(pt.seed);
                words_b.push_back(other.seed);
                floats(pt.floats, other.floats, 4);
            }
            live += x.particles.size();
            const std::size_t nx = x.particles.size(), ny = y.particles.size();
            if (part.counts ? std::max(nx, ny) - std::min(nx, ny) > 1 : nx - matched > 1 || ny - matched > 1) {
                std::printf("    %s emitter %zu: %zu live against %zu in the reference, %zu alike\n", name, e, x.particles.size(), y.particles.size(), matched);
                counts = false;
            }
            if (x.has_state != y.has_state || x.has_trail != y.has_trail) {
                std::printf("    %s emitter %zu: its state or trail is on one side only\n", name, e);
                counts = false;
                continue;
            }
            if (part.counts) {
                const std::size_t tx = x.trail.ids.size(), ty = y.trail.ids.size();
                if (std::max(tx, ty) - std::min(tx, ty) > 1) { std::printf("    %s emitter %zu: %zu trail points against %zu in the reference\n", name, e, tx, ty); counts = false; }
                continue;
            }
            words_a.insert(words_a.end(), x.state_words.begin(), x.state_words.end());
            words_b.insert(words_b.end(), y.state_words.begin(), y.state_words.end());
            if (x.has_state) floats(x.state, y.state, 0);
            if (x.has_trail) points(std::string(name) + " emitter " + std::to_string(e) + " trail", x.trail, y.trail);
        }
        for (std::size_t r = 0; r < a.renderers.size() && !part.counts; ++r) {
            floats(a.renderers[r].first, b.renderers[r].first, 0);
            points(std::string(name) + " trail renderer " + std::to_string(r), a.renderers[r].second, b.renderers[r].second);
        }
    }
    const bool exact = jage::test::check_within(std::string(name) + " words", words_a, words_b, 0);
    double worst_abs = 0, worst_rel = 0, beyond = 0;
    for (std::size_t i = 0; i < kin_a.size() && i < kin_b.size(); ++i) {
        const double d = std::abs(static_cast<double>(kin_a[i]) - static_cast<double>(kin_b[i])), ref = std::abs(static_cast<double>(kin_b[i]));
        worst_abs = std::max(worst_abs, d);
        if (d > floor) worst_rel = std::max(worst_rel, d / ref);
        if (d > 1e-4 * ref) beyond = std::max(beyond, d);
    }
    std::printf("    %s kinematics: worst absolute error %.3g, worst relative %.3g above the floor, largest absolute beyond relative 1e-4 %.3g (floor %.3g)\n", name, worst_abs,
                worst_rel, beyond, floor);
    const bool kin = jage::test::check_within(std::string(name) + " kinematics, sizes and clocks", kin_a, kin_b, jage::test::Tolerance{floor, 1e-4, 0});
    const bool col = jage::test::check_within(std::string(name) + " colours", col_a, col_b, jage::test::Tolerance{1, 0, 0});
    if (part.emitter) std::printf("    %s: %zu snapshots, %zu particles, %zu words and %zu values compared\n", name, snapshots, live, words_a.size(), kin_a.size() + col_a.size());
    else std::printf("    %s: %zu snapshots, %zu particles, %zu words, %zu values against the reference\n", name, snapshots, live, got.words.size(), got.values.size());
    JAGE_CHECK(counts);
    return counts && exact && kin && col;
}

}  // namespace

// a noise scroll's whole cells go to the lattice: the same field near the origin, and 1/60 of a cell still moves it 2^19 cells out
JAGE_TEST(curves, a_noise_scrolled_by_whole_cells_keeps_its_fraction) {
    JAGE_CHECK(v::noise3(0.3f, 0.7f, 0.75f, 5, 0.0f, 9u) == v::noise3(0.3f, 0.7f, 5.75f, 9u));
    JAGE_CHECK(v::noise3(0.3f, 0.7f, 0.5f, 5, 0.25f, 9u) == v::noise3(0.3f, 0.7f, 5.75f, 9u));
    int moved = 0;
    for (int k = 1; k <= 10; ++k)
        if (v::noise3(0.3f, 0.7f, 0.0f, 524288, static_cast<float>(k) / 60.0f, 9u) != v::noise3(0.3f, 0.7f, 0.0f, 524288, static_cast<float>(k - 1) / 60.0f, 9u)) ++moved;
    JAGE_CHECK(moved == 10);
    // a particle 8 km out at frequency 8: z 65536 cells, where a scroll added to z in float stepped by 1/128 of a cell
    int far_moved = 0;
    for (int k = 1; k <= 60; ++k)
        if (v::noise3(0.3f, 0.7f, 65536.0f, 3, static_cast<float>(k) / 600.0f, 9u) != v::noise3(0.3f, 0.7f, 65536.0f, 3, static_cast<float>(k - 1) / 600.0f, 9u)) ++far_moved;
    std::printf("noise scroll at z 65536: %d of 60 steps of 1/600 cell move the field\n", far_moved);
    JAGE_CHECK(far_moved == 60);
    // lattice indices from any double: modulo 2^32, NaN and infinity 0, never an undefined cast
    JAGE_CHECK(v::lattice_index(-1.0) == -1 && v::lattice_index(4294967301.0) == 5 && v::lattice_index(-4294967297.0) == -1 && v::lattice_index(1e300) == 0 && v::lattice_index(4503599627370501.0) == 5 && v::lattice_index(2147483648.0) == -2147483647 - 1);
    JAGE_CHECK(v::lattice_index(std::numeric_limits<double>::quiet_NaN()) == 0 && v::lattice_index(std::numeric_limits<double>::infinity()) == 0);
    JAGE_CHECK(std::isfinite(v::noise3(3e9f, -3e9f, 1e30f, 0, 0.5f, 9u)));
}

// the turbulence's three channels share their cell work: within 4 ulps of three noise3 calls, and the field of the lattice as it was
JAGE_TEST(curves, the_noise_channels_lie_within_four_ulps_of_three_noise_calls) {
    auto bits = [](float f) { std::uint32_t u = 0; std::memcpy(&u, &f, 4); return u; };
    const jage::test::Tolerance four{0, 0, 4};
    const float lattice[] = {v::noise3(0.3f, 0.7f, 0.75f, 5, 0.0f, 9u), v::noise3(-12.25f, 3.5f, 1e6f, -3, 0.5f, 0xdeadbeefu), v::noise3(3e9f, -3e9f, 1e30f, 0, 0.5f, 9u),
                             v::noise3(1.5f, -2.5f, 0.125f, 2147483647, 0.875f, 1u)};
    const float pinned[] = {std::bit_cast<float>(0x3ef6a76cu), std::bit_cast<float>(0x3f034e06u), std::bit_cast<float>(0x3df0e8d0u), std::bit_cast<float>(0x3e78c488u)};
    JAGE_CHECK(jage::test::check_within("noise3 at four lattice points", lattice, pinned, four));
    std::vector<float> channels, calls;
    const float coords[] = {-1e30f, -3e9f, -40.75f, -1.0f, -0.25f, 0.0f, 0.3f, 0.999f, 1.0f, 17.5f, 65536.0f, 2147483520.0f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
    int compared = 0;
    for (const float x : coords)
        for (const float y : coords)
            for (const float z : coords) {
                const std::uint32_t seed = v::hash32(bits(x) ^ (bits(y) << 1), bits(z));
                const std::int32_t cells = static_cast<std::int32_t>(seed >> 12) - 524288;
                const float scroll = static_cast<float>(seed & 0xffu) / 256.0f;
                const sc::Vec3 n = v::noise3_channels(x, y, z, cells, scroll, seed);
                channels.insert(channels.end(), {n.x, n.y, n.z});
                calls.insert(calls.end(), {v::noise3(x, y, z, cells, scroll, seed ^ 0x1u), v::noise3(x + 31.4f, y, z, cells, scroll, seed ^ 0x2u), v::noise3(x, y + 17.3f, z, cells, scroll, seed ^ 0x3u)});
                ++compared;
            }
    const jage::test::Mismatch m = jage::test::compare_within(channels, calls, four);
    std::printf("    %d coordinates, %zu channels beyond 4 ulps of three noise3 calls, worst %.0f ulps\n", compared, m.count, m.worst_error);
    JAGE_CHECK(compared == 2744 && jage::test::check_within("noise channels against three noise3 calls", channels, calls, four));
}

// the turbulence batch gives each point the bits of its own call, on the eight-wide path, at the int32 edge of the lattice and past it
JAGE_TEST(curves, the_batched_noise_channels_lie_within_four_ulps_of_one_call_per_point) {
    auto bits = [](float f) { std::uint32_t u = 0; std::memcpy(&u, &f, 4); return u; };
    const float coords[] = {-1e30f, -3e9f, -2147483648.0f, -40.75f, -1.0f, -0.25f, 0.0f, 0.3f, 0.999f, 1.0f, 17.5f, 65536.0f, 2147483520.0f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
    std::vector<sc::Vec3> points;
    std::vector<std::int32_t> cells;
    std::vector<float> scroll;
    for (const float x : coords)
        for (const float y : coords)
            for (const float z : coords) points.push_back(sc::Vec3{x, y, z});
    std::uint32_t r = 7;
    auto next = [&] { r = v::hash32(r); return static_cast<float>(r >> 8) / 16777216.0f; };
    for (int i = 0; i < 4093; ++i) {
        const float scale = i % 3 == 0 ? 4.0f : i % 3 == 1 ? 600.0f : 2e6f;
        points.push_back(sc::Vec3{(next() - 0.5f) * scale, (next() - 0.5f) * scale, (next() - 0.5f) * scale});
    }
    for (std::size_t i = 0; i < points.size(); ++i) {
        const std::uint32_t h = v::hash32(static_cast<std::uint32_t>(i));
        cells.push_back(static_cast<std::int32_t>((h >> 12) - 524288u + (i % 5 == 0 ? 2147000000u : 0u)));
        scroll.push_back(i % 7 == 0 ? 0.99999994f : static_cast<float>(h & 0xffu) / 256.0f);
    }
    std::vector<sc::Vec3> out(points.size());
    v::noise3_channels(points, cells, scroll, 0x5eedu, out);
    std::size_t apart = 0;
    std::vector<float> batched, single;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const sc::Vec3 one = v::noise3_channels(points[i].x, points[i].y, points[i].z, cells[i], scroll[i], 0x5eedu);
        if (bits(one.x) != bits(out[i].x) || bits(one.y) != bits(out[i].y) || bits(one.z) != bits(out[i].z)) ++apart;
        batched.insert(batched.end(), {out[i].x, out[i].y, out[i].z});
        single.insert(single.end(), {one.x, one.y, one.z});
    }
    const jage::test::Mismatch worst = jage::test::compare_within(batched, single, jage::test::Tolerance{});
    std::printf("    %zu points (%s), %zu apart from one call each, worst %.0f ulps\n", points.size(), v::noise_batch_vectorised() ? "eight-wide" : "one at a time",
                apart, worst.worst_error);
    JAGE_CHECK(points.size() == 7468);
    // 4 ulps, or 4 ulps of 1 (the channels' scale) near zero, where the single call's contraction moves a cancelling sum
    JAGE_CHECK(jage::test::check_within("batched noise channels", batched, single, jage::test::Tolerance{4.0 / 8388608.0, 0, 4}));
}

// the draw record's colour comes from a table of the sRGB curve's steps: the formula's byte at each step, the floats beside it and any input
JAGE_TEST(curves, the_record_colour_gives_the_srgb_formula_s_bytes) {
    auto formula = [](float c) {
        const float x = std::clamp(c, 0.0f, 1.0f);
        const float l = x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
        return static_cast<std::uint32_t>(std::clamp(l, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    auto table = [](float c) { return v::record_color(sc::Color{c, 0, 0, 0}) & 0xffu; };
    auto at = [](std::uint32_t b) { float f = 0; std::memcpy(&f, &b, 4); return f; };
    // every 4096th float in [0, 1], and at each change of the byte the float where it steps and four on either side
    int steps = 0, checked = 0, apart = 0;
    for (std::uint32_t b = 0; b < 0x3f800000u; b += 4096) {
        const std::uint32_t e = std::min(b + 4096, 0x3f800000u);
        if (formula(at(b)) != table(at(b))) ++apart;
        ++checked;
        if (formula(at(b)) == formula(at(e))) continue;
        std::uint32_t lo = b, hi = e;
        while (hi - lo > 1) { const std::uint32_t mid = lo + (hi - lo) / 2; (formula(at(mid)) == formula(at(b)) ? lo : hi) = mid; }
        ++steps;
        for (std::uint32_t k = hi - 4; k <= hi + 4; ++k) { if (formula(at(k)) != table(at(k))) ++apart; ++checked; }
    }
    for (const float c : {-1.0f, -0.0f, 1.0f, 1.5f, 1e30f, -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()}) { if (formula(c) != table(c)) ++apart; ++checked; }
    // the lower end of each of the table's 1024 buckets and the float below it
    for (std::uint32_t q = 0; q <= 1024; ++q) {
        const float x = static_cast<float>(q) / 1024.0f;
        for (const float c : {x, std::nextafter(x, -1.0f)}) { if (formula(c) != table(c)) ++apart; ++checked; }
    }
    const std::uint32_t packed = v::record_color(sc::Color{0.5f, 0.25f, 1.0f, 0.5f});
    std::printf("    %d byte steps, %d inputs checked, %d apart from the formula\n", steps, checked, apart);
    JAGE_CHECK(steps == 255 && apart == 0);
    JAGE_CHECK(packed == (formula(0.5f) | (formula(0.25f) << 8) | (formula(1.0f) << 16) | (128u << 24)));
}

JAGE_TEST(curves, hermite_keys_two_values_and_gradients_evaluate_by_their_formulas) {
    // a cubic Hermite segment with flat tangents is the smoothstep 3 t^2 - 2 t^3: 0.5 at 0.5, 0.15625 at 0.25
    const v::ParticleCurve ease = v::curve({v::CurveKey{0, 0, 0, 0}, v::CurveKey{1, 1, 0, 0}});
    JAGE_CHECK(near(v::evaluate(ease, 0.5f, 0), 0.5f) && near(v::evaluate(ease, 0.25f, 0), 0.15625f) && near(v::evaluate(ease, 2, 0), 1));
    JAGE_CHECK(near(v::evaluate(v::linear(1, 0), 0.25f, 0), 0.75f));
    JAGE_CHECK(near(v::evaluate(v::between(2, 4), 0, 0.25f), 2.5f) && near(v::curve_max(v::between(-3, 1)), 3));
    v::ParticleCurve step = v::curve({v::CurveKey{0, 1, 0, INFINITY}, v::CurveKey{0.5f, 2, INFINITY, 0}});
    JAGE_CHECK(near(v::evaluate(step, 0.4f, 0), 1) && near(v::evaluate(step, 0.6f, 0), 2));  // infinite tangents step
    const v::ParticleGradient g = v::gradient({v::ColorKey{0, {1, 0, 0, 1}}, v::ColorKey{1, {0, 0, 1, 1}}}, {v::ParticleAlphaKey{0, 1}, v::ParticleAlphaKey{1, 0}});
    const sc::Color mid = v::evaluate(g, 0.5f, 0);
    JAGE_CHECK(near(mid.r, 0.5f) && near(mid.b, 0.5f) && near(mid.a, 0.5f));
    // the random streams the CPU and vfx_particles.slang share
    JAGE_CHECK(v::random01(5, 1) >= 0 && v::random01(5, 1) < 1 && v::random01(5, 1) == v::random01(5, 1) && v::random01(5, 1) != v::random01(6, 1));
}

JAGE_TEST(simulation, emission_rate_bursts_lifetime_max_particles_and_the_stop_action) {
    jage::ecs::World w;
    const Entity e = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.loop = false;
    m.duration = 1;
    m.start_lifetime = v::constant(0.5f);
    m.emission_rate = v::constant(100);
    m.bursts.push_back(v::ParticleBurst{0.2f, 30, 30, 1, 0.01f, 1});
    m.stop_action = v::ParticleStopAction::Disable;
    run(w, 0.1f);
    JAGE_CHECK(count(w, e) >= 9 && count(w, e) <= 11);  // 100 per second
    run(w, 0.15f);
    JAGE_CHECK(count(w, e) >= 54 && count(w, e) <= 56);  // the burst of 30 at 0.2 s
    run(w, 0.5f);
    JAGE_CHECK(count(w, e) >= 49 && count(w, e) <= 51);  // half a second of the rate alive: lifetime 0.5 s
    // the duration ends the emission, the last particles die, the stop action disables the entity
    run(w, 1.1f);
    JAGE_CHECK(count(w, e) == 0 && !w.get_read<v::ParticleState>(e)->playing && w.get_read<v::ParticleState>(e)->finished && !w.enabled(e));
    // max_particles caps what lives
    const Entity capped = emitter(w);
    w.get<v::ParticleEmitter>(capped)->playing = true;
    w.get<v::ParticleEmitter>(capped)->emission_rate = v::constant(1000);
    w.get<v::ParticleEmitter>(capped)->max_particles = 40;
    run(w, 0.5f);
    JAGE_CHECK(count(w, capped) == 40);
    v::release_system(w);
}

JAGE_TEST(determinism, the_same_seed_and_frames_give_the_same_particles_alone_and_on_the_job_system) {
    auto simulate = [](std::uint32_t seed) {
        jage::ecs::World w;
        std::string error;
        JAGE_CHECK(v::build_scene(nullptr, w, error));
        jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<v::ParticleEmitter>()}, {}, {}, {}, true});
        for (jage::ecs::ChunkView& c : q.chunks()) for (std::uint32_t r = 0; r < c.count; ++r) { auto& m = c.get<v::ParticleEmitter>()[r]; m.auto_random_seed = false; m.seed = seed; m.path = v::ParticlePath::Cpu; }
        run(w, 0.5f);
        const std::uint64_t h = v::state_hash(w);
        v::release_system(w);
        return h;
    };
    if (jage::jobs::started()) jage::jobs::stop();
    const std::uint64_t alone = simulate(11);
    jage::jobs::start(4);
    const std::uint64_t jobs = simulate(11), again = simulate(11), other = simulate(12);
    jage::jobs::stop();
    std::printf("    hash %016llx on one thread, %016llx on the job system\n", static_cast<unsigned long long>(alone), static_cast<unsigned long long>(jobs));
    JAGE_CHECK(alone == jobs && jobs == again && other != jobs);
}

// Trail points: one side ages out its oldest point and lays a newest one in the same step; equal counts realign by one point and pass.
JAGE_TEST(determinism, trail_points_realign_when_one_side_drops_its_oldest_and_adds_a_newest) {
    const auto state = [](std::uint32_t first) {
        v::StateValues sv;
        sv.words = {1, 0, 0, 0, 1, 3, first, first + 1, first + 2};  // one emitter: no particles, no state, a trail of three points
        for (std::uint32_t id = first; id < first + 3; ++id)
            sv.values.insert(sv.values.end(), {static_cast<float>(id), 0.5f, 0, static_cast<float>(id) * 0.1f, 1, 255, 128, 64, 255});
        return sv;
    };
    JAGE_CHECK(state_within("trail realigned", state(1), state(2)));
    JAGE_CHECK(state_within("trail realigned the other way", state(2), state(1)));
}

// The CPU state against its reference on every platform: the built-in effects, the test scene on a native device and on the null backend;
// a native device without the GPU simulation holds the drawn reference and, for the GPU path's emitter, the null backend's live count.
JAGE_TEST(determinism, the_built_in_effects_and_the_test_scene_lie_within_their_reference_state) {
    // jage vfx simulate <effect>: 2 s in steps of 0.0166667 s, the seed from the entity; the state at 0.5 s and at 2 s
    const char* const effects[] = {"fire", "smoke", "sparks", "splash", "wake", "fountain", "gpu-storm", "dust", "burst", "confetti"};
    if (!jage::jobs::started()) jage::jobs::start();
    int apart = 0;
    auto judge = [&apart](const char* name, const v::StateValues& state, const char* file = nullptr, const StatePart& part = {}) {
        v::StateValues reference;
        const std::string stem = std::string(JAGE_VFX_REFS) + "/vfx/" + (file != nullptr ? file : name);
        if (part.emitter) {
            // a part of a state is no reference: it reads both files and writes none
            std::vector<std::uint32_t> bits;
            if (!jage::test::read_u32_reference(stem + ".u32", reference.words) || !jage::test::read_u32_reference(stem + ".f32", bits)) { ++apart; return; }
            for (const std::uint32_t b : bits) reference.values.push_back(std::bit_cast<float>(b));
        } else {
            const bool words = jage::test::read_u32_reference(stem + ".u32", state.words, reference.words);
            if (!jage::test::read_f32_reference(stem + ".f32", state.values, reference.values) || !words) return;
        }
        // the largest absolute error beyond relative 1e-4 on macOS, linux-clang, clang-cl and MSVC, rounded up (manual 31)
        const std::string_view n = name;
        const double floor = n == "gpu-storm" ? 3e-4 : n == "scene-null" ? 4e-3 : n == "scene" ? 4e-4 : 1e-5;
        if (!state_within(name, state, reference, floor, part)) ++apart;
    };
    for (const char* name : effects) {
        v::ParticleAsset asset;
        JAGE_CHECK(v::builtin_effect(name, asset));
        jage::ecs::World w;
        std::vector<std::string> issues;
        const jage::ecs::Entity root = v::instantiate_asset(w, asset, jage::ecs::kNullEntity, issues);
        JAGE_CHECK(issues.empty());
        v::System& sys = v::system_for(w);
        jage::scene::TransformSystem transforms;
        const auto dt = static_cast<float>(0.0166667), seconds = 2.0f;
        v::StateValues state, early;
        int step = 0;
        for (float t = 0; t < seconds; t += dt) {
            // the wake emits by distance: its root moves at 2 m/s
            if (std::string_view(name) == "wake") w.get<jage::scene::Transform>(root)->position.x = 2.0f * static_cast<float>(step) * dt;
            (void)transforms.update(w);
            sys.update(dt, 1);
            if (++step == 30) v::state_values(w, early);  // half a second in, while the one-shot effects live
        }
        v::state_values(w, state);
        state.words.insert(state.words.begin(), early.words.begin(), early.words.end());
        state.values.insert(state.values.begin(), early.values.begin(), early.values.end());
        judge(name, state);
        v::release_system(w);
    }
    // jage vfx scene: 180 frames of 1/60 s at 640 x 360 on the desktop profile; with a device the GPU emitters' particles are no CPU state
    bool gpu = false;
    auto scene_state = [&gpu](jage::rhi::Device* dev, v::StateValues& state) {
        v::SceneOptions o;
        o.width = 640; o.height = 360; o.frames = 180; o.dt = 1.0f / 60.0f; o.profile = "desktop";
        v::SceneReport r;
        std::string error;
        const std::string profile = jage::shaders::default_profile();
        const bool ran = v::run_scene(dev, o, r, error);
        if (!ran) std::printf("    scene: %s\n", error.c_str());
        // Bug: the run left its profile behind as the process's default one
        JAGE_CHECK(jage::shaders::default_profile() == profile);
        state = std::move(r.state);
        gpu = r.gpu_simulation;
        return ran;
    };
    jage::rhi::DeviceDesc null_desc;
    null_desc.backend = jage::rhi::Backend::Null;
    null_desc.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> null_dev = jage::rhi::create_device(null_desc);
    JAGE_CHECK(null_dev != nullptr && null_dev->capabilities().backend == jage::rhi::Backend::Null);
    v::StateValues on_null;
    JAGE_CHECK(scene_state(null_dev.get(), on_null));
    judge("scene-null", on_null);
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", false, "the scene's reference state on a native device");
    if (dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null) {
        v::StateValues on_device;
        JAGE_CHECK(scene_state(dev.get(), on_device));
        if (gpu) {
            judge("scene", on_device);
        } else {
            // without the GPU simulation the CPU holds the storm too: an emitter with no particle in the drawn reference and particles
            // here is one its device simulated on the GPU, its live count held to the null backend's, which simulates it on the CPU as well
            std::vector<std::size_t> gpu_path;
            judge("scene", on_device, nullptr, {[&gpu_path](std::size_t e, std::size_t live, std::size_t reference_live) {
                const bool on_gpu_there = reference_live == 0 && live > 1;
                if (on_gpu_there) gpu_path.push_back(e);
                return !on_gpu_there;
            }});
            std::size_t held = 0;
            judge("scene, the GPU path's emitters", on_device, "scene-null", {[&](std::size_t e, std::size_t live, std::size_t) {
                const bool take = std::find(gpu_path.begin(), gpu_path.end(), e) != gpu_path.end();
                if (take) held += live;
                return take;
            }, true});
            std::printf("    no GPU simulation on this device: %zu emitter of the GPU path with %zu particles on the CPU, as many as on the null backend within one; its seed is its entity's, another there\n", gpu_path.size(), held);
            JAGE_CHECK(gpu_path.size() == 1 && held > 50000);
        }
    }
    jage::jobs::stop();
    JAGE_CHECK(apart == 0);
}

// Bug: the state hash left out the emitter's clock, its fired burst cycles and every trail renderer
JAGE_TEST(determinism, the_state_hash_covers_the_emitter_clock_and_the_trail_renderers) {
    jage::ecs::World w;
    std::string error;
    JAGE_CHECK(v::build_scene(nullptr, w, error));
    run(w, 0.25f);
    v::ParticleState* st = nullptr;
    v::TrailRenderer* tr = nullptr;
    jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<v::ParticleEmitter>()}, {}, {}, {}, true});
    for (jage::ecs::ChunkView& c : q.chunks()) if (c.count > 0 && st == nullptr) st = w.get<v::ParticleState>(c.entities()[0]);
    jage::ecs::Query t(w, jage::ecs::QueryDesc{{jage::ecs::type_id<v::TrailRenderer>()}, {}, {}, {}, true});
    for (jage::ecs::ChunkView& c : t.chunks()) if (c.count > 0 && tr == nullptr) tr = w.get<v::TrailRenderer>(c.entities()[0]);
    JAGE_CHECK(st != nullptr && tr != nullptr);
    if (st == nullptr || tr == nullptr) { v::release_system(w); return; }
    tr->points.push_back(v::TrailPoint{});
    const std::uint64_t base = v::state_hash(w);
    st->elapsed = std::nextafter(st->elapsed, 1e30);
    const std::uint64_t clock = v::state_hash(w);
    tr->points[0].width = std::nextafter(tr->points[0].width, 2.0f);
    const std::uint64_t trail = v::state_hash(w);
    st->burst_cycles.resize(st->burst_cycles.size() + 1, 1u);
    const std::uint64_t burst = v::state_hash(w);
    std::printf("    hash %016llx, elapsed one ulp later %016llx, a trail renderer's point one ulp wider %016llx, one more burst cycle %016llx\n", static_cast<unsigned long long>(base),
                static_cast<unsigned long long>(clock), static_cast<unsigned long long>(trail), static_cast<unsigned long long>(burst));
    JAGE_CHECK(clock != base);
    JAGE_CHECK(trail != clock);
    JAGE_CHECK(burst != trail);
    v::release_system(w);
}

JAGE_TEST(modules, shape_gravity_collision_and_the_over_lifetime_modules_act_on_the_particles) {
    jage::ecs::World w;
    // a cone opens along -z: one of angle 0 turned by 90 degrees about x fires straight up
    const Entity e = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.start_speed = v::constant(5);
    m.start_lifetime = v::constant(4);
    m.emission_rate = v::constant(0);
    m.gravity_modifier = v::constant(1);
    m.simulation_space = v::ParticleSpace::World;
    v::ParticleShape& s = *w.get<v::ParticleShape>(e);
    s.kind = v::ParticleShapeKind::Cone;
    s.angle = 0;
    s.radius = 0;
    s.rotation = {90, 0, 0};
    v::System& sys = v::system_for(w);
    run(w, 1.0f / 60.0f);
    JAGE_CHECK(sys.emit(e, 1) == 1 && count(w, e) == 1);
    const v::Particle& p0 = w.get_read<v::ParticleData>(e)->particles[0];
    JAGE_CHECK(near(p0.velocity.x, 0, 1e-3f) && near(p0.velocity.y, 5, 1e-3f) && near(p0.velocity.z, 0, 1e-3f));
    run(w, 0.5f);
    const v::Particle& p1 = w.get_read<v::ParticleData>(e)->particles[0];
    JAGE_CHECK(near(p1.velocity.y, 5 - 9.81f * 0.5f, 0.05f));  // gravity
    // a collision plane at y = 0 with full bounce: the particle comes back up instead of falling through
    const Entity ground = w.create<jage::scene::Transform>();
    (void)w.add(e, jage::ecs::type_id<v::ParticleCollision>());
    v::ParticleCollision& c = *w.get<v::ParticleCollision>(e);
    c.enabled = true;
    c.planes.push_back(sc::EntityRef{ground.id()});
    float lowest = 1e9f;
    for (int k = 0; k < 120; ++k) { run(w, 1.0f / 60.0f); if (count(w, e) > 0) lowest = std::min(lowest, w.get_read<v::ParticleData>(e)->particles[0].position.y); }
    JAGE_CHECK(count(w, e) == 1 && lowest > -0.6f);  // a 1 m particle stops at its radius above the plane
    // size, colour, rotation over lifetime and the texture sheet as drawn at half the lifetime
    v::Particle half;
    half.size = 2; half.lifetime = 2; half.remaining = 1; half.seed = 3;
    v::ParticleSizeOverLifetime sz; sz.enabled = true; sz.x = v::linear(1, 0);
    v::ParticleColorOverLifetime col; col.enabled = true; col.color = v::gradient({v::ColorKey{0, {1, 1, 1, 1}}, v::ColorKey{1, {1, 1, 1, 1}}}, {v::ParticleAlphaKey{0, 1}, v::ParticleAlphaKey{1, 0}});
    v::ParticleTextureSheet sheet; sheet.enabled = true; sheet.tiles_x = 2; sheet.tiles_y = 2;
    v::Modules mods = v::Modules::of(w, e);
    mods.size = &sz; mods.color = &col; mods.sheet = &sheet;
    const v::ParticleLook look = v::look(mods, *w.get_read<v::ParticleState>(e), half, jage::scene::Mat4{}, 1);
    JAGE_CHECK(near(look.size.x, 1) && near(look.color.a, 0.5f) && near(std::floor(look.frame), 2));
    v::release_system(w);
}

JAGE_TEST(subemitters, death_sub_emitters_fire_their_bursts_where_the_particles_die) {
    jage::ecs::World w;
    const Entity parent = emitter(w, {5, 0, 0});
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(parent);
    m.playing = true;
    m.start_lifetime = v::constant(0.25f);
    m.start_speed = v::constant(0);
    m.emission_rate = v::constant(0);
    m.simulation_space = v::ParticleSpace::World;
    const Entity child = emitter(w);
    v::ParticleEmitter& sub = *w.get<v::ParticleEmitter>(child);
    sub.play_on_awake = false;
    sub.emission_rate = v::constant(0);
    sub.start_speed = v::constant(0);
    sub.start_lifetime = v::constant(5);
    sub.simulation_space = v::ParticleSpace::World;
    sub.bursts.push_back(v::ParticleBurst{0, 3, 3, 1, 0.01f, 1});
    w.get<v::ParticleShape>(child)->enabled = false;
    w.get<v::ParticleShape>(parent)->enabled = false;
    (void)w.add(parent, jage::ecs::type_id<v::ParticleSubEmitters>());
    w.get<v::ParticleSubEmitters>(parent)->emitters.push_back(v::ParticleSubEmitter{sc::EntityRef{child.id()}, v::ParticleSubEmitterType::Death, v::inherit::kColor, 1});
    run(w, 1.0f / 60.0f);
    JAGE_CHECK(v::system_for(w).emit(parent, 2) == 2);
    run(w, 0.5f);
    JAGE_CHECK(count(w, parent) == 0 && count(w, child) == 6);  // three per death
    const v::Particle& q = w.get_read<v::ParticleData>(child)->particles[0];
    JAGE_CHECK(near(q.position.x, 5, 1e-3f) && near(q.position.y, 0, 1e-3f));  // where the parent died
    v::release_system(w);
}

// bug: a Destroy stop action freed the sub-emitter child that came later in the frame's loop, which then read freed memory
JAGE_TEST(stopactions, destroy_takes_the_effect_with_its_sub_emitter_after_the_frame) {
    jage::ecs::World w;
    const Entity parent = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(parent);
    m.playing = true;
    m.loop = false;
    m.duration = 0.2f;
    m.start_lifetime = v::constant(0.1f);
    m.emission_rate = v::constant(0);
    m.bursts.push_back(v::ParticleBurst{0, 5, 5, 1, 0.01f, 1});
    m.stop_action = v::ParticleStopAction::Destroy;
    const Entity child = emitter(w);
    JAGE_CHECK(jage::ecs::set_parent(w, child, parent));
    v::ParticleEmitter& sub = *w.get<v::ParticleEmitter>(child);
    sub.play_on_awake = false;
    sub.emission_rate = v::constant(0);
    sub.start_lifetime = v::constant(0.05f);
    sub.bursts.push_back(v::ParticleBurst{0, 2, 2, 1, 0.01f, 1});
    (void)w.add(parent, jage::ecs::type_id<v::ParticleSubEmitters>());
    w.get<v::ParticleSubEmitters>(parent)->emitters.push_back(v::ParticleSubEmitter{sc::EntityRef{child.id()}, v::ParticleSubEmitterType::Death, 0, 1});
    JAGE_CHECK(child.id() > parent.id());
    run(w, 0.15f);
    JAGE_CHECK(w.alive(parent) && w.alive(child) && count(w, child) > 0);
    run(w, 1);
    JAGE_CHECK(!w.alive(parent) && !w.alive(child));
    v::release_system(w);
}

JAGE_TEST(gpupath, emit_reserves_slots_before_the_rate_and_reuses_an_expired_middle_slot) {
    for (const auto path : {v::ParticlePath::Cpu, v::ParticlePath::Gpu}) {
        jage::ecs::World w;
        const Entity e = emitter(w);
        auto& m = *w.get<v::ParticleEmitter>(e);
        m.path = path;
        m.max_particles = 5;
        m.playing = true;
        m.emission_rate = v::constant(1000);
        m.start_lifetime = v::constant(2);
        auto& sys = v::system_for(w);
        sys.set_gpu(true);
        v::EmitValues p;
        p.has_lifetime = true;
        p.lifetime = 3;
        JAGE_CHECK(sys.emit(e, 1, &p) == 1);
        p.lifetime = 0.02f;
        JAGE_CHECK(sys.emit(e, 1, &p) == 1);
        p.lifetime = 3;
        JAGE_CHECK(sys.emit(e, 2, &p) == 2);
        sys.update(0.01f, 1);
        JAGE_CHECK(sys.gpu_path(e) == (path == v::ParticlePath::Gpu));
        JAGE_CHECK(w.get_read<v::ParticleState>(e)->serial == 5);
        JAGE_CHECK(sys.emit(e, 3, &p) == 0);
        m.emission_enabled = false;
        sys.update(0.015f, 1);
        JAGE_CHECK(sys.emit(e, 3, &p) == 1 && sys.emit(e, 1, &p) == 0);
        m.path = v::ParticlePath::Cpu;
        sys.update(0.01f, 1);
        JAGE_CHECK(count(w, e) == 5 && !sys.gpu_path(e));
        v::release_system(w);
    }
}

JAGE_TEST(gpupath, unrendered_code_births_keep_their_ages_when_ticks_merge) {
    jage::ecs::World w;
    const Entity e = emitter(w);
    auto& m = *w.get<v::ParticleEmitter>(e);
    m.path = v::ParticlePath::Gpu;
    m.emission_enabled = false;
    auto& sys = v::system_for(w);
    sys.set_gpu(true);
    auto budget = sys.budget();
    budget.max_particles = 1;
    sys.set_budget(budget);
    v::EmitValues p;
    p.has_lifetime = p.has_position = p.has_velocity = true;
    p.lifetime = 4;
    p.velocity = {1, 0, 0};
    constexpr float dt = 1.0f / 64;
    for (int i = 0; i < 70; ++i) {
        JAGE_CHECK(sys.emit(e, 2, &p) == 2);
        sys.update(dt, 1);
    }
    const auto& updates = sys.gpu_updates();
    JAGE_CHECK(updates.size() == 1 && updates[0].steps && updates[0].steps->size() == 64);
    m.path = v::ParticlePath::Cpu;
    sys.update(dt, 1);
    const auto& ps = w.get_read<v::ParticleData>(e)->particles;
    JAGE_CHECK(ps.size() == 140);
    for (std::size_t i = 0; i < ps.size(); ++i) {
        const float age = static_cast<float>(71 - i / 2) * dt;
        JAGE_CHECK(near(ps[i].position.x, age) && near(ps[i].remaining, 4 - age));
    }
    v::release_system(w);
}

// a GPU emitter's update names the newest serials that may be alive: the spawns within their own lifetime's maximum and this frame's expiries
JAGE_TEST(gpupath, the_gpu_update_names_the_serials_that_may_be_alive) {
    jage::ecs::World w;
    const Entity e = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.path = v::ParticlePath::Gpu;
    m.max_particles = 1000;
    m.start_lifetime = v::constant(1);
    m.emission_rate = v::constant(60);
    v::System& sys = v::system_for(w);
    sys.set_gpu(true);
    auto window = [&](std::uint32_t& first, std::uint32_t& live) {
        for (const v::GpuUpdate& u : sys.gpu_updates()) if (u.entity == e) { first = u.live_first; live = u.live; return true; }
        return false;
    };
    std::uint32_t first = 0, live = 0;
    run(w, 0.5f);
    const std::uint32_t young = w.get_read<v::ParticleState>(e)->serial;
    JAGE_CHECK(window(first, live) && first == 0 && live == young && young == 30);  // nothing has lived a second yet
    run(w, 1.0f);
    const std::uint32_t later = w.get_read<v::ParticleState>(e)->serial;
    JAGE_CHECK(window(first, live) && later == 90 && first + live == later);
    std::printf("    serials %u after 0.5 s, %u after 1.5 s; window %u from %u\n", young, later, live, first);
    JAGE_CHECK(live == 61);  // the last second's 60 serials and the one that expired in this frame
    m.emission_rate = v::constant(100000);
    run(w, 0.1f);
    JAGE_CHECK(window(first, live) && live == 1000 && first + live == w.get_read<v::ParticleState>(e)->serial);  // a full ring is every slot
}

// a lifetime lowered at run time keeps the window over the particles the longer one made, until their own maximum has passed
JAGE_TEST(gpupath, a_lowered_lifetime_keeps_drawing_the_particles_the_longer_one_made) {
    jage::ecs::World w;
    const Entity e = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.path = v::ParticlePath::Gpu;
    m.max_particles = 1000;
    m.start_lifetime = v::constant(3);
    m.emission_rate = v::constant(60);
    v::System& sys = v::system_for(w);
    sys.set_gpu(true);
    auto first = [&] {
        for (const v::GpuUpdate& u : sys.gpu_updates()) if (u.entity == e) return u.live_first;
        return 0xFFFFFFFFu;
    };
    run(w, 1.0f);
    m.start_lifetime = v::constant(0.5f);
    run(w, 1.5f);
    const std::uint32_t at_2_5 = first();
    run(w, 0.75f);
    const std::uint32_t at_3_25 = first();
    std::printf("    window from serial %u at 2.5 s, %u at 3.25 s\n", at_2_5, at_3_25);
    JAGE_CHECK(at_2_5 == 0);                    // the first second's particles live 3 s
    JAGE_CHECK(at_3_25 > 0 && at_3_25 < 0xFFFFFFFFu);  // and leave after it
}

// Bug: coalesced unconsumed GPU updates overwrote system_t and spread spawns across the full dt; keep per-tick steps, prune expired spawns and cap at 64.
JAGE_TEST(gpupath, unconsumed_gpu_updates_keep_per_tick_steps_and_prune_expired_spawns) {
    jage::ecs::World w;
    const Entity e = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = false;
    m.play_on_awake = false;
    m.loop = false;
    m.path = v::ParticlePath::Gpu;
    m.duration = 1.0f;
    m.max_particles = 400;
    v::ParticleCurve life;
    life.mode = v::ParticleCurveMode::Curve;
    life.multiplier = 1.0f;
    life.count = 3;
    life.keys[0] = v::CurveKey{0.0f, 0.3f, 0.0f, 0.0f};
    life.keys[1] = v::CurveKey{0.9f, 0.3f, 0.0f, 0.0f};
    life.keys[2] = v::CurveKey{1.0f, 5.0f, 0.0f, 0.0f};
    m.start_lifetime = life;
    v::ParticleCurve rate;
    rate.mode = v::ParticleCurveMode::Curve;
    rate.multiplier = 1.0f;
    rate.count = 4;
    rate.keys[0] = v::CurveKey{0.0f, 300.0f, 0.0f, 0.0f};
    rate.keys[1] = v::CurveKey{0.8f, 300.0f, 0.0f, 0.0f};
    rate.keys[2] = v::CurveKey{0.81f, 0.0f, 0.0f, 0.0f};
    rate.keys[3] = v::CurveKey{1.0f, 0.0f, 0.0f, 0.0f};
    m.emission_rate = rate;
    v::System& sys = v::system_for(w);
    auto find_upd = [&]() -> const v::GpuUpdate* {
        for (const v::GpuUpdate& u : sys.gpu_updates()) if (u.entity == e) return &u;
        return nullptr;
    };
    sys.set_gpu(false);
    v::play(m, *w.get<v::ParticleState>(e), e.id());
    run(w, 0.5f);
    JAGE_CHECK(!w.get_read<v::ParticleState>(e)->on_gpu);
    sys.set_gpu(true);
    sys.update(1.0f / 60.0f, 1);
    const v::GpuUpdate* u0 = find_upd();
    JAGE_CHECK(u0 != nullptr && !u0->steps && u0->spawn > 0);
    for (int i = 0; i < 23; ++i) sys.update(1.0f / 60.0f, 1);
    const v::GpuUpdate* u_mid = find_upd();
    JAGE_CHECK(u_mid != nullptr && u_mid->steps && u_mid->steps->size() > 1);
    bool saw_spawn_step = false;
    for (const v::GpuStep& s : *u_mid->steps) {
        if (s.spawn > 0) {
            saw_spawn_step = true;
            JAGE_CHECK(s.system_t <= 0.85f);
        }
    }
    JAGE_CHECK(saw_spawn_step);
    for (int i = 0; i < 66; ++i) sys.update(1.0f / 60.0f, 1);
    const v::GpuUpdate* u_end = find_upd();
    JAGE_CHECK(u_end != nullptr && u_end->steps && u_end->steps->size() == 1 && (*u_end->steps)[0].spawn == 0);
    w.get<v::ParticleState>(e)->gpu_consumed = static_cast<std::uint32_t>(u_end->update);
    sys.update(1.0f / 60.0f, 1);
    const v::GpuUpdate* u_next = find_upd();
    JAGE_CHECK(u_next != nullptr && !u_next->steps);
    // Long-lived unconsumed spawning emitter stays bounded at 64 steps.
    m.loop = true;
    m.max_particles = 1000;
    m.start_lifetime = v::constant(5.0f);
    m.emission_rate = v::constant(120.0f);
    v::play(m, *w.get<v::ParticleState>(e), e.id());
    for (int i = 0; i < 120; ++i) sys.update(1.0f / 60.0f, 1);
    const v::GpuUpdate* u_cap = find_upd();
    JAGE_CHECK(u_cap != nullptr && u_cap->steps && u_cap->steps->size() == 64);

    // Falling lifetime curve past 64 unconsumed ticks: step merges never span across pruned expired serials.
    w.get<v::ParticleState>(e)->gpu_consumed = static_cast<std::uint32_t>(u_cap->update);
    m.loop = true;
    m.duration = 1.0f;
    m.max_particles = 2000;
    m.emission_rate = v::constant(120.0f);
    v::ParticleCurve falling;
    falling.mode = v::ParticleCurveMode::Curve;
    falling.multiplier = 1.0f;
    falling.count = 4;
    falling.keys[0] = v::CurveKey{0.0f, 5.0f, 0.0f, 0.0f};
    falling.keys[1] = v::CurveKey{0.45f, 5.0f, 0.0f, 0.0f};
    falling.keys[2] = v::CurveKey{0.50f, 0.1f, 0.0f, 0.0f};
    falling.keys[3] = v::CurveKey{1.0f, 0.1f, 0.0f, 0.0f};
    m.start_lifetime = falling;
    v::play(m, *w.get<v::ParticleState>(e), e.id());
    struct TickRange { std::uint64_t first; std::uint32_t count; double expire; };
    std::vector<TickRange> ticks;
    for (int i = 0; i < 210; ++i) {
        const std::uint64_t before_serial = w.get_read<v::ParticleState>(e)->serial;
        sys.update(1.0f / 60.0f, 1);
        const v::ParticleState& st_now = *w.get_read<v::ParticleState>(e);
        const std::uint32_t spawned = static_cast<std::uint32_t>(st_now.serial - before_serial);
        if (spawned > 0) {
            const float sys_t = m.duration > 0 ? std::fmod(st_now.time, m.duration) / m.duration : 0.0f;
            const double step_max = static_cast<double>(std::max(0.0f, std::max(v::evaluate(m.start_lifetime, sys_t, 0.0f), v::evaluate(m.start_lifetime, sys_t, 1.0f))));
            ticks.push_back(TickRange{before_serial, spawned, st_now.elapsed + step_max});
        }
    }
    const double final_elapsed = w.get_read<v::ParticleState>(e)->elapsed;
    std::set<std::uint64_t> expected_live, expected_pruned;
    for (const TickRange& tr : ticks) {
        std::set<std::uint64_t>& dst = final_elapsed >= tr.expire ? expected_pruned : expected_live;
        for (std::uint32_t k = 0; k < tr.count; ++k) dst.insert(tr.first + k);
    }
    const v::GpuUpdate* u_fall = find_upd();
    JAGE_CHECK(u_fall != nullptr && u_fall->steps && u_fall->steps->size() <= 64 && u_fall->steps->size() > 1);
    JAGE_CHECK(!expected_live.empty() && !expected_pruned.empty());
    if (u_fall != nullptr && u_fall->steps) {
        std::set<std::uint64_t> actual_live;
        std::uint64_t prev_end = 0;
        bool has_prev = false;
        bool overlap_pruned = false, gap_not_pruned = false, duplicate_serial = false;
        for (const v::GpuStep& step : *u_fall->steps) {
            if (step.spawn == 0) continue;
            if (has_prev) {
                JAGE_CHECK(step.first_serial >= prev_end);
                for (std::uint64_t s_id = prev_end; s_id < step.first_serial; ++s_id) {
                    if (!expected_pruned.contains(s_id)) gap_not_pruned = true;
                }
            }
            for (std::uint32_t k = 0; k < step.spawn; ++k) {
                const std::uint64_t s_id = step.first_serial + k;
                if (expected_pruned.contains(s_id)) overlap_pruned = true;
                if (!actual_live.insert(s_id).second) duplicate_serial = true;
            }
            prev_end = step.first_serial + step.spawn;
            has_prev = true;
        }
        std::printf("    falling curve (>64 ticks): steps=%zu expected_live=%zu expected_pruned=%zu actual_live=%zu overlap_pruned=%d gap_not_pruned=%d dup=%d\n",
                    u_fall->steps->size(), expected_live.size(), expected_pruned.size(), actual_live.size(),
                    overlap_pruned ? 1 : 0, gap_not_pruned ? 1 : 0, duplicate_serial ? 1 : 0);
        JAGE_CHECK(!overlap_pruned && !gap_not_pruned && !duplicate_serial && actual_live == expected_live);
    }
}

// bugs: the GPU path never moved its last position (rate over distance grew without end) and its ring took spawns over living particles
JAGE_TEST(gpupath, gpu_emission_follows_distance_and_stops_at_the_living_slots) {
    jage::ecs::World w;
    const Entity e = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.path = v::ParticlePath::Gpu;
    m.max_particles = 100;
    m.start_lifetime = v::constant(1);
    m.emission_rate = v::constant(1000);
    v::System& sys = v::system_for(w);
    sys.set_gpu(true);
    run(w, 0.5f);
    JAGE_CHECK(w.get_read<v::ParticleState>(e)->on_gpu && w.get_read<v::ParticleState>(e)->serial == 100);  // the ring is full: emission stops
    run(w, 0.6f);
    const std::uint32_t refill = w.get_read<v::ParticleState>(e)->serial;
    JAGE_CHECK(refill > 100 && refill <= 200);  // slots come back as the first particles die after 1 s
    // rate over distance: 10 per metre over 5 metres
    const Entity d = emitter(w);
    v::ParticleEmitter& md = *w.get<v::ParticleEmitter>(d);
    md.playing = true;
    md.path = v::ParticlePath::Gpu;
    md.max_particles = 10000;
    md.start_lifetime = v::constant(10);
    md.emission_rate = v::constant(0);
    md.emission_rate_distance = v::constant(10);
    run(w, 1.0f / 60.0f);
    for (int k = 1; k <= 50; ++k) { w.get<jage::scene::Transform>(d)->position = {0.1f * static_cast<float>(k), 0, 0}; run(w, 1.0f / 60.0f); }
    const std::uint32_t moved = w.get_read<v::ParticleState>(d)->serial;
    JAGE_CHECK(moved >= 48 && moved <= 52);
    // the profile's GPU budget: a third storm that does not fit runs on the CPU path
    v::Budget b = sys.budget();
    b.max_gpu_particles = 10100;
    sys.set_budget(b);
    const Entity third = emitter(w);
    w.get<v::ParticleEmitter>(third)->playing = true;
    w.get<v::ParticleEmitter>(third)->path = v::ParticlePath::Gpu;
    w.get<v::ParticleEmitter>(third)->max_particles = 100;
    run(w, 1.0f / 60.0f);
    JAGE_CHECK(w.get_read<v::ParticleState>(e)->on_gpu && w.get_read<v::ParticleState>(d)->on_gpu && !w.get_read<v::ParticleState>(third)->on_gpu);
    v::release_system(w);
}

namespace {
// a world-space emitter moving 6 m/s east with emission by distance and a trail renderer beside it, the origin moved 1 km east at frame
// 30 when `move`: its particles and trail points after 60 frames, mapped back into the first frame when it moved
struct OriginRun {
    std::vector<sc::Vec3> particles, points;
    std::uint32_t serial = 0;
    bool gpu_shift = false;
};
OriginRun origin_run(bool move) {
    OriginRun out;
    jage::ecs::World w;
    jage::scene::link_builtin_components();
    const Entity origin = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    jage::scene::OriginWatch watch(w);
    (void)watch.moved();
    const Entity e = emitter(w, {990, 0, 0});
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.simulation_space = v::ParticleSpace::World;
    m.start_lifetime = v::constant(5);
    m.start_speed = v::constant(0);
    m.emission_rate = v::constant(0);
    m.emission_rate_distance = v::constant(2);
    m.max_particles = 5000;
    const Entity trail = w.create<jage::scene::Transform, v::TrailRenderer>();
    const Entity gpu = emitter(w, {990, 0, 0});
    v::ParticleEmitter& g = *w.get<v::ParticleEmitter>(gpu);
    g.playing = true;
    g.path = v::ParticlePath::Gpu;
    g.simulation_space = v::ParticleSpace::World;
    v::System& sys = v::system_for(w);
    sys.set_gpu(true);
    for (int f = 0; f < 60; ++f) {
        sc::Vec3 at{990 + 0.1f * static_cast<float>(f), 0, 0};
        if (move && f >= 30) {
            if (f == 30) {
                w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
                (void)watch.moved();
            }
            at = watch.map(at);
        }
        w.get<jage::scene::Transform>(e)->position = at;
        w.get<jage::scene::Transform>(trail)->position = at;
        w.get<jage::scene::Transform>(gpu)->position = at;
        run(w, 1.0f / 60.0f);
        for (const v::GpuUpdate& u : sys.gpu_updates()) out.gpu_shift = out.gpu_shift || u.shifted;
    }
    // back into the first frame: the inverse of the move, through a second watch from the new origin to the old one
    jage::ecs::World back;
    const Entity bo = back.create<jage::scene::SceneOrigin>();
    back.get<jage::scene::SceneOrigin>(bo)->ecef = {6378137.0, move ? 1000.0 : 0.0, 0};
    jage::scene::OriginWatch undo(back);
    (void)undo.moved();
    back.get<jage::scene::SceneOrigin>(bo)->ecef = {6378137.0, 0, 0};
    const bool undoing = undo.moved();
    const auto home = [&](sc::Vec3 p) { return undoing ? undo.map(p) : p; };
    for (const v::Particle& p : w.get_read<v::ParticleData>(e)->particles) out.particles.push_back(home(p.position));
    for (const v::TrailPoint& p : w.get_read<v::TrailRenderer>(trail)->points) out.points.push_back(home(p.position));
    out.serial = w.get_read<v::ParticleState>(e)->serial;
    v::release_system(w);
    return out;
}
float farthest(const std::vector<sc::Vec3>& a, const std::vector<sc::Vec3>& b) {
    float worst = a.size() == b.size() ? 0.0f : 1e9f;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) worst = std::max(worst, std::fabs(a[i].x - b[i].x) + std::fabs(a[i].y - b[i].y) + std::fabs(a[i].z - b[i].z));
    return worst;
}
}  // namespace

// Acceptance: a floating origin's move emits nothing by distance, leaves no particle or trail point behind, and moves GPU particles once.
JAGE_TEST(origin, a_floating_origin_move_is_no_emitter_motion) {
    const OriginRun still = origin_run(false), moved = origin_run(true);
    const float particles = farthest(still.particles, moved.particles), points = farthest(still.points, moved.points);
    std::printf("origin move: %u and %u particles emitted, particles at most %.4f m and trail points %.4f m from the run without it, GPU shift %d\n", still.serial, moved.serial,
                static_cast<double>(particles), static_cast<double>(points), moved.gpu_shift ? 1 : 0);
    JAGE_CHECK(moved.serial == still.serial && particles < 1e-3f && points < 1e-3f && !still.points.empty());
    JAGE_CHECK(moved.gpu_shift && !still.gpu_shift);
}

// bug: a snapshot restore across a move brought the particles back in their frame, and the system's watch mapped them a second time
JAGE_TEST(origin, a_snapshot_restore_across_a_move_keeps_the_restored_particles) {
    jage::ecs::World w;
    jage::scene::link_builtin_components();
    const Entity origin = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    const Entity e = emitter(w, {990, 0, 0});
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.simulation_space = v::ParticleSpace::World;
    m.start_lifetime = v::constant(5);
    m.start_speed = v::constant(0);
    m.emission_rate = v::constant(60);
    run(w, 0.5f);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(jage::ecs::capture(w, bytes, error));
    std::vector<v::Particle> kept;
    for (const v::Particle& q : w.get_read<v::ParticleData>(e)->particles) kept.push_back(q);
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    run(w, 1.0f / 60.0f);
    const auto snap = jage::ecs::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr && jage::ecs::restore(w, *snap, error));
    run(w, 1.0f / 60.0f);
    std::vector<v::Particle> now;
    for (const v::Particle& q : w.get_read<v::ParticleData>(e)->particles) now.push_back(q);
    float worst = 0;
    for (std::size_t i = 0; i < kept.size() && i < now.size(); ++i)
        worst = std::max(worst, std::fabs(now[i].position.x - kept[i].position.x) + std::fabs(now[i].position.y - kept[i].position.y) + std::fabs(now[i].position.z - kept[i].position.z));
    std::printf("restore across a move: %zu particles kept, the restored ones at most %.4f m from the snapshot's\n", kept.size(), static_cast<double>(worst));
    JAGE_CHECK(!kept.empty() && now.size() >= kept.size() && worst < 1e-3f);
    v::release_system(w);
}

// bug: a sub-emitter's burst took the whole budget again, so many deaths in one frame went past the profile's particle budget
JAGE_TEST(subbudget, death_bursts_stay_inside_the_particle_budget) {
    jage::ecs::World w;
    const Entity parent = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(parent);
    m.playing = true;
    m.start_lifetime = v::constant(0.1f);
    m.emission_rate = v::constant(0);
    const Entity child = emitter(w);
    v::ParticleEmitter& sub = *w.get<v::ParticleEmitter>(child);
    sub.play_on_awake = false;
    sub.emission_rate = v::constant(0);
    sub.start_lifetime = v::constant(5);
    sub.bursts.push_back(v::ParticleBurst{0, 10, 10, 1, 0.01f, 1});
    (void)w.add(parent, jage::ecs::type_id<v::ParticleSubEmitters>());
    w.get<v::ParticleSubEmitters>(parent)->emitters.push_back(v::ParticleSubEmitter{sc::EntityRef{child.id()}, v::ParticleSubEmitterType::Death, 0, 1});
    v::System& sys = v::system_for(w);
    v::Budget b = sys.budget();
    b.max_particles = 200;
    sys.set_budget(b);
    run(w, 1.0f / 60.0f);
    JAGE_CHECK(sys.emit(parent, 100) == 100);
    run(w, 0.2f);
    JAGE_CHECK(count(w, parent) == 0 && count(w, child) <= 200 && count(w, child) >= 190);
    JAGE_CHECK(sys.emit(child, 50) == 0);  // a script's Emit inside a full budget adds nothing
    v::release_system(w);
}

// bug: the VFX system wrote simulation state from a Presentation system: particles must leave the world hash alone
JAGE_TEST(presentation, particle_state_stays_outside_the_world_hash) {
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const Entity e = emitter(w);
    w.get<v::ParticleEmitter>(e)->playing = true;
    w.get<v::ParticleEmitter>(e)->emission_rate = v::constant(100);
    (void)sim.step_once();  // the first strict step: what vfx-late adds and starts
    const std::uint64_t before = jage::ecs::world_hash(w);
    for (int k = 0; k < 30; ++k) sim.present(1'000'000'000 / 60);  // 30 frames, no step between
    JAGE_CHECK(count(w, e) > 0 && jage::ecs::world_hash(w) == before);
}

// model_frame: a model's mesh in its file's frame turns half about y; ScalingMode Shape scales the emission by the transform
JAGE_TEST(shapes, model_meshes_turn_half_and_shape_scaling_scales_the_shape) {
    v::ShapeMesh mesh;
    mesh.positions = {{1, 0, 2}, {1, 0, 2}, {1, 0, 2}};
    mesh.normals = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
    mesh.indices = {0, 1, 2};
    v::bind_shape_mesh(0x51F7u, mesh);
    jage::ecs::World w;
    auto first = [&](bool model_frame, v::ParticleScaling scaling, sc::Vec3 scale) {
        const Entity e = emitter(w);
        w.get<jage::scene::Transform>(e)->scale = scale;
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.playing = true;
        m.emission_rate = v::constant(0);
        m.start_speed = v::constant(0);
        m.scaling_mode = scaling;
        v::ParticleShape& s = *w.get<v::ParticleShape>(e);
        s.kind = v::ParticleShapeKind::Mesh;
        s.mesh.id = 0x51F7u;
        s.placement = v::ParticleMeshPlacement::Vertex;
        s.model_frame = model_frame;
        run(w, 1.0f / 60.0f);
        (void)v::system_for(w).emit(e, 1);
        return w.get_read<v::ParticleData>(e)->particles[0].position;
    };
    const sc::Vec3 file = first(false, v::ParticleScaling::Local, {1, 1, 1}), model = first(true, v::ParticleScaling::Local, {1, 1, 1});
    JAGE_CHECK(near(file.x, 1) && near(file.z, 2) && near(model.x, -1) && near(model.z, -2));
    const sc::Vec3 shaped = first(false, v::ParticleScaling::Shape, {2, 1, 3});
    JAGE_CHECK(near(shaped.x, 2) && near(shaped.z, 6));
    v::release_system(w);
}

JAGE_TEST(trails, particle_trails_and_the_trail_renderer_lay_points_and_age_them) {
    jage::ecs::World w;
    const Entity e = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.start_lifetime = v::constant(2);
    m.start_speed = v::constant(4);
    m.emission_rate = v::constant(5);
    (void)w.add(e, jage::ecs::type_id<v::ParticleTrails>());
    v::ParticleTrails& t = *w.get<v::ParticleTrails>(e);
    t.enabled = true;
    t.lifetime = v::constant(0.25f);  // a quarter of the particle's 2 s
    t.min_vertex_distance = 0.1f;
    run(w, 1.0f);
    const auto* td = w.get_read<v::ParticleTrailData>(e);
    JAGE_CHECK(td != nullptr && td->points.size() > count(w, e));
    // no point is older than its trail's lifetime, and points are in particle order
    const auto now = static_cast<double>(w.get_read<v::ParticleState>(e)->elapsed);
    bool young = true, ordered = true;
    for (std::size_t i = 0; i < td->points.size(); ++i) { young = young && now - static_cast<double>(td->points[i].time) <= 0.5 + 1e-4; if (i > 0) ordered = ordered && td->points[i - 1].particle <= td->points[i].particle; }
    JAGE_CHECK(young && ordered);
    // twelve days into its play (2^20 s) the emitter's clock still moves at 30 Hz, so its points age and go
    w.get<v::ParticleState>(e)->elapsed = 1048576.0;
    run(w, 1.0f, 1.0f / 30.0f);
    const auto later = static_cast<double>(w.get_read<v::ParticleState>(e)->elapsed);
    double oldest = 0;
    for (const v::TrailPoint& q : w.get_read<v::ParticleTrailData>(e)->points) oldest = std::max(oldest, later - static_cast<double>(q.time));
    JAGE_CHECK(later - 1048576.0 > 0.9 && oldest > 0.1 && oldest <= 0.5 + 1e-4);
    // a trail renderer: points where it moved past the minimum distance, gone after `time`
    v::TrailRenderer tr;
    tr.time = 0.5f;
    tr.min_vertex_distance = 0.5f;
    for (int k = 0; k < 30; ++k) v::update_trail_renderer(tr, {static_cast<float>(k) * 0.1f, 0, 0}, 1.0f / 30.0f);
    JAGE_CHECK(tr.points.size() >= 3 && tr.points.size() <= 5);
    tr.emitting = false;
    for (int k = 0; k < 30; ++k) v::update_trail_renderer(tr, {3, 0, 0}, 1.0f / 30.0f);
    JAGE_CHECK(tr.points.empty());
    // the same trail twelve days into its life (2^20 s, 30 Hz): a float clock stood still there, so no point ever aged out
    v::TrailRenderer old;
    old.time = 0.5f;
    old.min_vertex_distance = 0.5f;
    old.clock = 1048576.0;
    for (int k = 0; k < 30; ++k) v::update_trail_renderer(old, {static_cast<float>(k) * 0.1f, 0, 0}, 1.0f / 30.0f);
    JAGE_CHECK(old.points.size() >= 3 && old.points.size() <= 5);
    old.emitting = false;
    for (int k = 0; k < 30; ++k) v::update_trail_renderer(old, {3, 0, 0}, 1.0f / 30.0f);
    JAGE_CHECK(old.points.empty());
    v::release_system(w);
}

JAGE_TEST(budget, the_profile_budget_and_the_lod_scale_the_emission) {
    jage::ecs::World w;
    v::System& sys = v::system_for(w);
    v::Budget b = v::budget_for("desktop");
    b.max_particles = 100;
    sys.set_budget(b);
    std::vector<Entity> list;
    for (int i = 0; i < 4; ++i) {
        const Entity e = emitter(w, {static_cast<float>(i), 0, 0});
        w.get<v::ParticleEmitter>(e)->playing = true;
        w.get<v::ParticleEmitter>(e)->emission_rate = v::constant(500);
        list.push_back(e);
    }
    run(w, 1.0f);
    std::size_t total = 0;
    for (const Entity e : list) total += count(w, e);
    JAGE_CHECK(total <= 100 + list.size() && total >= 90);  // the fair share of the profile's particles
    // past the LOD's second distance an emitter emits at rate_2 of its rate
    jage::ecs::World w2;
    const Entity near_e = emitter(w2, {0, 0, -10}), far_e = emitter(w2, {0, 0, -300});
    for (const Entity e : {near_e, far_e}) {
        w2.get<v::ParticleEmitter>(e)->playing = true;
        w2.get<v::ParticleEmitter>(e)->emission_rate = v::constant(100);
        w2.get<v::ParticleEmitter>(e)->start_lifetime = v::constant(10);
        (void)w2.add(e, jage::ecs::type_id<v::ParticleLod>());
    }
    v::system_for(w2).set_view({0, 0, 0}, true);
    run(w2, 1.0f);
    JAGE_CHECK(count(w2, near_e) >= 99 && count(w2, far_e) >= 19 && count(w2, far_e) <= 21);
    // the low profile has a smaller budget than the desktop and a GPU path; mobile has none
    JAGE_CHECK(v::budget_for("low").max_particles < v::budget_for("desktop").max_particles && v::budget_for("low").gpu_path && !v::budget_for("mobile").gpu_path);
    // the quality tier and the family pick the row, never the profile's name
    JAGE_CHECK(v::budget_for_tier("low", {}) == v::budget_for("low") && v::budget_for_tier("high", "mobile") == v::budget_for("mobile") && v::budget_for_tier("medium", "desktop") == v::budget_for("desktop"));
    std::vector<std::string> issues;
    jage::core::json::Value j{jage::core::json::Object{}};
    j.set("max_particles", jage::core::json::Value(5)); j.set("colour", jage::core::json::Value(1));
    JAGE_CHECK(v::budget_from_json(j, v::budget_for("desktop"), issues).max_particles == 5 && issues.size() == 1);
    v::release_system(w);
    v::release_system(w2);
}

JAGE_TEST(asset, particle_assets_round_trip_and_instantiate_with_their_sub_emitter_reference) {
    // sparks whose deaths fire a smoke node: the reference between the nodes is the format's "node:1"
    v::ParticleAsset splash, mist;
    JAGE_CHECK(v::builtin_effect("sparks", splash) && v::builtin_effect("smoke", mist) && splash.nodes.size() == 1);
    mist.nodes[0].parent = 0;
    splash.nodes.push_back(mist.nodes[0]);
    jage::core::json::Value on_death;
    jage::core::json::ParseError parse_error;
    JAGE_CHECK(jage::core::json::parse(R"({"emitters": [{"emitter": "node:1", "type": "Death", "inherit": 1, "probability": 0.5}]})", on_death, parse_error));
    splash.nodes[0].components.set("ParticleSubEmitters", on_death);
    const jage::core::json::Value j = v::asset_to_json(splash);
    v::ParticleAsset back;
    std::vector<std::string> issues;
    JAGE_CHECK(v::asset_from_json(j, back, issues) && issues.empty() && back.nodes.size() == 2 && back.nodes[1].parent == 0);
    jage::ecs::World w;
    const Entity root = v::instantiate_asset(w, back, jage::ecs::kNullEntity, issues);
    JAGE_CHECK(issues.empty() && w.has<v::ParticleEmitter>(root));
    const auto kids = jage::ecs::children_of(w, root);
    JAGE_CHECK(kids.size() == 1);
    const auto* subs = w.get_read<v::ParticleSubEmitters>(root);
    JAGE_CHECK(subs != nullptr && subs->emitters.size() == 1 && subs->emitters[0].emitter.id == kids[0].id);  // node:1 is the mist entity
    // a capture instantiates to the same capture
    const jage::core::json::Value once = v::asset_to_json(v::capture_asset(w, root, "splash"));
    v::ParticleAsset reread;
    JAGE_CHECK(v::asset_from_json(once, reread, issues));
    const Entity again = v::instantiate_asset(w, reread, jage::ecs::kNullEntity, issues);
    JAGE_CHECK(jage::core::json::write(v::asset_to_json(v::capture_asset(w, again, "splash"))) == jage::core::json::write(once));
}

// Acceptance: the default look is soft. A renderer without a material draws the built-in disc, whose alpha is zero on
// every border texel, through a material that fades into the scene behind and blends as the renderer says.
JAGE_TEST(sprites, a_renderer_without_a_material_draws_a_soft_sprite_that_fades_into_the_scene) {
    namespace rn = jage::renderer;
    auto alpha = [](const jage::assets::Image& img, std::uint32_t x, std::uint32_t y) { return static_cast<int>(img.pixels[(static_cast<std::size_t>(y) * img.width + x) * 4 + 3]); };
    for (const v::ParticleSprite sprite : {v::ParticleSprite::Disc, v::ParticleSprite::Streak, v::ParticleSprite::Puff, v::ParticleSprite::Droplet, v::ParticleSprite::Ring}) {
        const jage::assets::Image img = v::sprite_image(sprite);
        JAGE_CHECK(img.width == v::kSpriteSize && img.height == v::kSpriteSize && img.pixels.size() == static_cast<std::size_t>(v::kSpriteSize) * v::kSpriteSize * 4);
        int border = 0, peak = 0;
        for (std::uint32_t y = 0; y < img.height; ++y)
            for (std::uint32_t x = 0; x < img.width; ++x) {
                if (x == 0 || y == 0 || x + 1 == img.width || y + 1 == img.height) border = std::max(border, alpha(img, x, y));
                peak = std::max(peak, alpha(img, x, y));
            }
        JAGE_CHECK(border == 0);  // the quad's edge is transparent
        JAGE_CHECK(peak >= 200);
    }
    // the disc falls from its centre to the rim without a step
    const jage::assets::Image disc = v::sprite_image(v::ParticleSprite::Disc);
    const std::uint32_t mid = v::kSpriteSize / 2;
    int last = 255, step = 0;
    for (std::uint32_t x = mid; x < v::kSpriteSize; ++x) {
        const int a = alpha(disc, x, mid);
        JAGE_CHECK(a <= last);
        step = std::max(step, last - a);
        last = a;
    }
    JAGE_CHECK(alpha(disc, mid, mid) >= 250 && last == 0 && step <= 16);
    // the default renderer: no material, the disc, alpha blend, the depth fade on
    const v::ParticleRenderer rd;
    JAGE_CHECK(rd.material.id == 0 && rd.sprite == v::ParticleSprite::Disc && rd.blend == v::ParticleBlend::Alpha && rd.soft_distance > 0 && near(rd.brightness, 1));
    const rn::MaterialAsset soft = v::sprite_material(v::sprite_material_key(rd));
    JAGE_CHECK(soft.shader == "ParticlesUnlit" && soft.transparent() && soft.particle.blend == rn::BlendMode::Alpha && soft.particle.cull == rn::RenderFace::Both);
    JAGE_CHECK(soft.particle.soft_particles && near(soft.particle.soft_particles_far, rd.soft_distance, 1e-3f));
    const rn::GpuMaterial record = soft.record();
    JAGE_CHECK((record.flags & rn::kSoftParticles) != 0 && record.soft_particle_fade[1] > 0);
    // a spark: additive, brighter than white, the streak; a soft distance of zero turns the fade off
    v::ParticleRenderer spark;
    spark.sprite = v::ParticleSprite::Streak; spark.blend = v::ParticleBlend::Additive; spark.brightness = 4; spark.soft_distance = 0;
    const rn::MaterialAsset glow = v::sprite_material(v::sprite_material_key(spark));
    JAGE_CHECK(glow.particle.blend == rn::BlendMode::Additive && near(glow.particle.base_color.r, 4) && !glow.particle.soft_particles);
    JAGE_CHECK(glow.textures.at("_BaseMap") == "jage:particle/streak" && v::sprite_material_key(spark) != v::sprite_material_key(rd));
    jage::assets::Image loaded;
    JAGE_CHECK(v::load_sprite("jage:particle/streak", loaded) && loaded.pixels == v::sprite_image(v::ParticleSprite::Streak).pixels && !v::load_sprite("textures/x.png", loaded));
}

// Acceptance: every preset draws built-in sprites and starts by play on awake alone, and the splash is one effect of
// three emitters (crown, ring, mist) that start together, arc and fall back, and fire again scaled by the impact.
JAGE_TEST(presets, the_presets_draw_soft_sprites_and_the_splash_builds_and_fires_all_its_emitters) {
    auto tree = [](const jage::ecs::World& w, Entity root) {
        std::vector<Entity> all{root};
        for (std::size_t i = 0; i < all.size(); ++i) for (const sc::EntityRef c : jage::ecs::children_of(w, all[i])) all.push_back(Entity::from_id(c.id));
        return all;
    };
    std::vector<std::string> issues;
    for (const char* name : {"sparks", "dust", "fountain", "smoke", "burst", "confetti", "splash", "fire", "wake", "gpu-storm"}) {
        v::ParticleAsset a;
        JAGE_CHECK(v::builtin_effect(name, a));
        jage::ecs::World w;
        for (const Entity e : tree(w, v::instantiate_asset(w, a, jage::ecs::kNullEntity, issues))) {
            const auto* rd = w.get_read<v::ParticleRenderer>(e);
            const auto* main = w.get_read<v::ParticleEmitter>(e);
            JAGE_CHECK(rd != nullptr && rd->material.id == 0 && main != nullptr && !main->playing);
        }
    }
    JAGE_CHECK(issues.empty() && v::builtin_effects().size() == 10);
    v::ParticleAsset splash;
    JAGE_CHECK(v::builtin_effect("splash", splash) && splash.nodes.size() == 3);
    jage::ecs::World w;
    const Entity root = v::instantiate_asset(w, splash, jage::ecs::kNullEntity, issues);
    const std::vector<Entity> all = tree(w, root);
    JAGE_CHECK(issues.empty() && all.size() == 3);
    if (all.size() != 3) return;
    const Entity ring = all[1], mist = all[2];
    JAGE_CHECK(w.get_read<v::ParticleRenderer>(root)->render_mode == v::ParticleRenderMode::Stretch && w.get_read<v::ParticleRenderer>(root)->sprite == v::ParticleSprite::Droplet);
    JAGE_CHECK(w.get_read<v::ParticleRenderer>(ring)->render_mode == v::ParticleRenderMode::HorizontalBillboard && w.get_read<v::ParticleRenderer>(ring)->sprite == v::ParticleSprite::Ring);
    JAGE_CHECK(w.get_read<v::ParticleRenderer>(mist)->sprite == v::ParticleSprite::Puff && !w.get_read<v::ParticleEmitter>(mist)->play_on_awake);
    auto mean_vy = [&w](Entity e) { float sum = 0; const auto& ps = w.get_read<v::ParticleData>(e)->particles; for (const v::Particle& p : ps) sum += p.velocity.y; return ps.empty() ? 0.0f : sum / static_cast<float>(ps.size()); };
    // the root starts by play on awake and takes its children with it
    run(w, 0.1f);
    JAGE_CHECK(count(w, root) >= 40 && count(w, ring) >= 1 && count(w, mist) >= 8);
    JAGE_CHECK(mean_vy(root) > 2);
    run(w, 0.6f);
    JAGE_CHECK(count(w, root) >= 20 && mean_vy(root) < -1);  // the droplets fall back
    run(w, 3);
    JAGE_CHECK(count(w, root) == 0 && count(w, ring) == 0 && count(w, mist) == 0);
    // a second impact at twice the speed by a body half the size: faster and smaller droplets from all three emitters
    const std::uint32_t fired = v::system_for(w).burst(root, 2, 0.5f);
    JAGE_CHECK(fired >= 50 && count(w, root) >= 40 && count(w, ring) >= 1 && count(w, mist) >= 8 && fired == count(w, root) + count(w, ring) + count(w, mist));
    float fastest = 0, largest = 0;
    for (const v::Particle& p : w.get_read<v::ParticleData>(root)->particles) { fastest = std::max(fastest, jage::scene::length(p.velocity)); largest = std::max(largest, p.size); }
    JAGE_CHECK(fastest > 7 && fastest <= 12 && largest <= 0.09f);
}

// Bug: nothing bound a project's particle assets, so a ParticleEffect named nothing in jage play or the editor.
JAGE_TEST(project, the_assets_a_document_names_bind_with_their_materials_and_a_rebind_replaces_them) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", false, "binding a project's particle assets");
    if (dev == nullptr) return;
    if (!jage::jobs::started()) jage::jobs::start();
    v::link_vfx_components();
    namespace pf = jage::platform;
    namespace json = jage::core::json;
    const jage::test::TempDir temp("vfx-project");
    const std::string& root = temp.path();
    JAGE_CHECK(pf::create_directories(pf::join(root, "assets/vfx")) && pf::create_directories(pf::join(root, "assets/materials")));
    constexpr std::uint64_t kEffect = 0xd71b0e5ca1e5f001ull, kMaterial = 0xd71b0e5ca1e5f002ull;
    JAGE_CHECK(pf::write_text(pf::join(root, "project.json"), R"({"format": "jage-project", "version": 1, "name": "Vfx", "documents": [], "settings": {}})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [
        {"id": "d71b0e5ca1e5f001", "path": "vfx/drip.particles.json", "licence": "proprietary", "settings": {}},
        {"id": "d71b0e5ca1e5f002", "path": "materials/drip.material.json", "licence": "proprietary", "settings": {}}]})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets/materials/drip.material.json"), R"({"format": "jage-material", "version": 2, "name": "drip", "shader": "ParticlesUnlit", "properties": {"_BaseColor": [0.6, 0.7, 1.0, 0.8]}})"));
    v::ParticleAsset splash;
    JAGE_CHECK(v::builtin_effect("splash", splash) && splash.nodes.size() == 3);
    json::Value& comps = splash.nodes[0].components;
    JAGE_CHECK(comps.find("ParticleRenderer") != nullptr);
    if (comps.find("ParticleRenderer") == nullptr) return;
    *comps.find("ParticleRenderer")->find("material") = json::Value("d71b0e5ca1e5f002");
    JAGE_CHECK(pf::write_text(pf::join(root, "assets/vfx/drip.particles.json"), json::write(v::asset_to_json(splash))));
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(root, error));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    jage::scene::Document doc;
    doc.create("rain", jage::scene::LocalId{}).components["ParticleEffect"] = json::Value(json::Object{{"asset", json::Value("d71b0e5ca1e5f001")}});
    jage::renderer::Renderer rn(*dev);
    JAGE_CHECK(rn.init(error));
    const std::uint64_t binds = jage::renderer::project_asset_bind_count();
    JAGE_CHECK(jage::renderer::bind_project_assets(rn, project, db, doc, error) && error.empty());
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(jage::renderer::project_asset_bind_count() == binds + 1);  // the asset's emitters bind inside the scene's bind
    const std::shared_ptr<const v::ParticleAsset> bound = v::bound_asset(kEffect);
    JAGE_CHECK(bound != nullptr && bound->nodes.size() == 3 && rn.bound_material(kMaterial) != 0xFFFFFFFFu);
    // the effect a scene places spawns the bound emitters, as play does
    jage::ecs::World w;
    const Entity fx = w.create<jage::scene::Transform, v::ParticleEffect>();
    w.get<v::ParticleEffect>(fx)->asset.id = kEffect;
    run(w, 0.1f);
    JAGE_CHECK(w.get_read<v::ParticleEffect>(fx)->spawned && jage::ecs::children_of(w, fx).size() == 1);
    // changed on disk to its first emitter alone and bound again: the binding takes it, the pointer held keeps the old asset
    splash.nodes.resize(1);
    JAGE_CHECK(pf::write_text(pf::join(root, "assets/vfx/drip.particles.json"), json::write(v::asset_to_json(splash))));
    JAGE_CHECK(jage::renderer::bind_project_assets(rn, project, db, doc, error) && error.empty());
    const std::shared_ptr<const v::ParticleAsset> changed = v::bound_asset(kEffect);
    JAGE_CHECK(changed != nullptr && changed->nodes.size() == 1 && bound != nullptr && bound->nodes.size() == 3);
    // an already spawned effect respawns with the rebound asset on the very next step
    run(w, 1.0f / 60.0f);
    std::uint32_t alive_emitters = 0;
    jage::ecs::Query eq(w, jage::ecs::QueryDesc{{jage::ecs::type_id<v::ParticleEmitter>()}, {}, {}, {}, false});
    for (const jage::ecs::ChunkView& cv : eq.chunks())
        alive_emitters += cv.count;
    std::printf("    rebind spawned effect: emitters=%u (expected 1)\n", alive_emitters);
    JAGE_CHECK(alive_emitters == 1);
    // the same content bound again keeps the asset its readers hold
    JAGE_CHECK(jage::renderer::bind_project_assets(rn, project, db, doc, error) && v::bound_asset(kEffect) == changed);
}

// A missing particle asset names the scene, entity and field that reference it; a missing emitter material names the asset's path.
JAGE_TEST(project, a_missing_particle_asset_and_a_missing_emitter_material_name_who_asked_for_them) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", false, "missing particle asset reports");
    if (dev == nullptr) return;
    if (!jage::jobs::started()) jage::jobs::start();
    v::link_vfx_components();
    namespace pf = jage::platform;
    namespace json = jage::core::json;
    const jage::test::TempDir temp("vfx-missing");
    const std::string& root = temp.path();
    JAGE_CHECK(pf::create_directories(pf::join(root, "assets/vfx")));
    JAGE_CHECK(pf::write_text(pf::join(root, "project.json"), R"({"format": "jage-project", "version": 1, "name": "Vfx", "documents": [], "settings": {}})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [
        {"id": "d71b0e5ca1e5f011", "path": "vfx/lost.particles.json", "licence": "proprietary", "settings": {}}]})"));
    v::ParticleAsset splash;
    JAGE_CHECK(v::builtin_effect("splash", splash) && splash.nodes[0].components.find("ParticleRenderer") != nullptr);
    if (splash.nodes[0].components.find("ParticleRenderer") == nullptr) return;
    *splash.nodes[0].components.find("ParticleRenderer")->find("material") = json::Value("d71b0e5ca1e5f0ee");
    JAGE_CHECK(pf::write_text(pf::join(root, "assets/vfx/lost.particles.json"), json::write(v::asset_to_json(splash))));
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(root, error));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    jage::scene::Document doc;
    doc.set_name("Harbour");
    doc.create("Rain", jage::scene::LocalId{}).components["ParticleEffect"] = json::Value(json::Object{{"asset", json::Value("d71b0e5ca1e5f0aa")}});
    doc.create("Drip", jage::scene::LocalId{}).components["ParticleEffect"] = json::Value(json::Object{{"asset", json::Value("d71b0e5ca1e5f011")}});
    jage::renderer::Renderer rn(*dev);
    JAGE_CHECK(rn.init(error));
    struct Capture { std::vector<std::string> warnings; jage::core::DiagnosticSink prev = nullptr; void* prev_user = nullptr; } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<Capture*>(u);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "assets") c->warnings.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    const bool bound = jage::renderer::bind_project_assets(rn, project, db, doc, error);
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    const auto said = [&](std::string_view id, std::string_view who) {
        return std::any_of(cap.warnings.begin(), cap.warnings.end(), [&](const std::string& w) { return w.find(id) != std::string::npos && w.find(who) != std::string::npos; });
    };
    JAGE_CHECK(!bound && error.find("d71b0e5ca1e5f0aa") != std::string::npos);
    JAGE_CHECK(said("d71b0e5ca1e5f0aa", "requested by Harbour entity Rain ParticleEffect.asset"));
    JAGE_CHECK(said("d71b0e5ca1e5f0ee", "requested by vfx/lost.particles.json entity ") && said("d71b0e5ca1e5f0ee", "ParticleRenderer.material"));
    if (!said("d71b0e5ca1e5f0aa", "requested by Harbour") || !said("d71b0e5ca1e5f0ee", "requested by vfx/lost")) for (const std::string& w : cap.warnings) std::printf("    %s\n", w.c_str());
}

// Bug: a ParticleEffect spawned its emitters while its entity was disabled, and the preview drew the particles of a disabled emitter.
JAGE_TEST(asset, a_disabled_effect_spawns_no_emitters_and_a_disabled_emitter_is_not_previewed) {
    v::link_vfx_components();
    v::ParticleAsset splash;
    JAGE_CHECK(v::builtin_effect("splash", splash));
    v::bind_asset(0x5eed, splash);
    jage::ecs::World w;
    const Entity fx = w.create<jage::scene::Transform, v::ParticleEffect>();
    w.get<v::ParticleEffect>(fx)->asset.id = 0x5eed;
    w.set_enabled(fx, false);
    run(w, 0.1f);
    JAGE_CHECK(!w.get_read<v::ParticleEffect>(fx)->spawned && jage::ecs::children_of(w, fx).empty());
    w.set_enabled(fx, true);
    run(w, 0.1f);
    JAGE_CHECK(w.get_read<v::ParticleEffect>(fx)->spawned && jage::ecs::children_of(w, fx).size() == 1);
    jage::ecs::World previewed, empty;
    const Entity e = emitter(previewed);
    run(previewed, 0.5f);
    JAGE_CHECK(count(previewed, e) > 0);
    std::vector<std::uint8_t> with_emitter, none, hidden;
    (void)v::preview_image(previewed, 64, 64, with_emitter);
    (void)v::preview_image(empty, 64, 64, none);
    previewed.set_enabled(e, false);
    (void)v::preview_image(previewed, 64, 64, hidden);
    JAGE_CHECK(with_emitter != none && hidden == none);
}

// Bug: the system `system_for` made stayed in the registry after its world, and its destructor read the dead world.
JAGE_TEST(lifetime, a_destroyed_world_takes_the_system_system_for_made_for_it) {
    v::link_vfx_components();
    const std::size_t before = v::system_count();
    auto* w = new jage::ecs::World;
    const Entity e = emitter(*w);
    run(*w, 0.2f);
    JAGE_CHECK(count(*w, e) > 0 && v::system_count() == before + 1);
    delete w;
    JAGE_CHECK(v::system_count() == before);
    // a system released by hand leaves nothing for the world's destruction to take
    auto* released = new jage::ecs::World;
    (void)v::system_for(*released);
    v::release_system(*released);
    JAGE_CHECK(v::system_count() == before);
    delete released;
    JAGE_CHECK(v::system_count() == before);
}

// Bug: a Simulation made a second system beside the one system_for had made, and the next system_for after it hung replacing the first.
JAGE_TEST(lifetime, a_simulation_takes_over_the_system_system_for_made_and_system_for_makes_a_new_one_after_it) {
    v::link_vfx_components();
    const std::size_t before = v::system_count();
    jage::ecs::World w;
    v::System* first = &v::system_for(w);
    {
        jage::sim::Simulation sim(w);
        JAGE_CHECK(v::system_of(w) == first && v::system_count() == before + 1);
    }
    JAGE_CHECK(v::system_of(w) == nullptr && v::system_count() == before);
    v::System& again = v::system_for(w);
    JAGE_CHECK(v::system_of(w) == &again && v::system_count() == before + 1);
    // release_system reaches the system_for system only: a Simulation's stays
    jage::sim::Simulation second(w);
    v::release_system(w);
    JAGE_CHECK(v::system_of(w) == &again && v::system_count() == before + 1);
}

JAGE_TEST(gpu, the_cpu_and_the_gpu_path_draw_particles_through_the_render_graph) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const bool form = gpu_form(rn);
    const jage::rhi::Capabilities& caps = dev->capabilities();
    JAGE_CHECK(form == (caps.compute && caps.compute_buffers));
    auto render = [&](v::ParticlePath path, std::vector<std::uint8_t>& img, bool& on_gpu) {
        const int frames = path == v::ParticlePath::Auto ? 1 : 20;
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        if (path != v::ParticlePath::Auto) {
            const Entity e = emitter(w, {0, 1.2f, 0.5f});
            v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
            m.playing = true;
            m.path = path;
            m.start_lifetime = v::constant(3);
            m.start_speed = v::constant(0.3f);
            m.start_size = v::constant(0.3f);
            m.start_color = v::solid({1, 0.2f, 0.1f, 1});
            m.emission_rate = v::constant(300);
            m.max_particles = 2000;
            m.simulation_space = v::ParticleSpace::World;
            w.get<v::ParticleShape>(e)->kind = v::ParticleShapeKind::Sphere;
            w.get<v::ParticleShape>(e)->radius = 0.5f;
        }
        v::System& sys = v::system_for(w);
        sys.set_gpu(form);
        jage::scene::TransformSystem t;
        // the GPU path simulates in the frames it draws: every frame is drawn
        for (int f = 0; f < frames; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error)); }
        on_gpu = false;
        jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<v::ParticleState>()}, {}, {}, {}, true});
        for (jage::ecs::ChunkView& c : q.chunks()) for (std::uint32_t r = 0; r < c.count; ++r) on_gpu = on_gpu || c.get_read<v::ParticleState>()[r].on_gpu;
        v::release_system(w);
    };
    std::vector<std::uint8_t> none, cpu, gpu;
    bool g0 = false, g1 = false, g2 = false;
    render(v::ParticlePath::Auto, none, g0);
    render(v::ParticlePath::Cpu, cpu, g1);
    render(v::ParticlePath::Gpu, gpu, g2);
    auto changed = [&](const std::vector<std::uint8_t>& img) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < img.size() && i + 3 < none.size(); i += 4) if (std::abs(static_cast<int>(img[i]) - static_cast<int>(none[i])) > 24) ++n; return n; };
    std::printf("    pixels the particles changed: cpu %zu, gpu %zu\n", changed(cpu), changed(gpu));
    JAGE_CHECK(!g1 && g2 == form);
    JAGE_CHECK(changed(cpu) > 200 && changed(gpu) > 200);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Bug: an emitter behind the camera hands no draw over, so its programs were asked for with the turn that showed it.
JAGE_TEST(gpu, an_emitter_behind_the_camera_shows_in_the_first_frame_after_a_turn) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "an emitter out of view");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    constexpr std::uint64_t kSmoke = 0x9e71;
    for (const bool ahead : {false, true}) {
        jage::renderer::Renderer rn(*dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        v::attach_renderer(rn);
        jage::renderer::MaterialAsset smoke;
        smoke.name = "behind/smoke";
        smoke.shader = "ParticlesUnlit";
        smoke.surface.surface = jage::renderer::SurfaceType::Transparent;
        std::vector<std::string> issues;
        rn.bind_material(kSmoke, jage::renderer::add_material_asset(rn.materials(), rn.textures(), smoke.name, smoke, {}, issues));
        jage::ecs::World w;
        jage::renderer::link_renderer_components();
        const Entity cam = w.create<jage::scene::Transform, jage::renderer::Camera>();
        w.get<jage::renderer::Camera>(cam)->main = true;
        const Entity e = emitter(w, {0, 0, 6});
        (void)w.add(e, jage::ecs::type_id<v::ParticleRenderer>());
        w.get<v::ParticleRenderer>(e)->material.id = kSmoke;
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.playing = true;
        m.path = v::ParticlePath::Cpu;
        m.start_lifetime = v::constant(3);
        m.start_speed = v::constant(0);  // the smoke stays behind the camera, however many frames the making takes
        m.emission_rate = v::constant(100);
        v::System& sys = v::system_for(w);
        jage::scene::TransformSystem t;
        jage::renderer::RenderSettings s = jage::renderer::test_scene_settings();
        s.width = 96; s.height = 64; s.msaa = 1; s.post = false;
        std::vector<std::uint8_t> img;
        const auto draw = [&] {
            (void)t.update(w);
            sys.update(1.0f / 60.0f, 1);
            w.advance_tick();
            JAGE_CHECK(rn.render_to_image(w, s, img, error));
        };
        rn.set_world_programs_ahead(ahead);
        rn.set_threaded_pipelines(true, 0, jage::renderer::Renderer::kWorkerSteps);  // nothing the turn asks for is made within its frame
        rn.start_is_over();
        int still = 0;
        for (const jage::test::HangDeadline limit(120.0); limit.open() && still < 30;) {
            draw();
            (void)rn.step_threaded_pipelines();
            still = rn.off_frame_work().unfinished == 0 && rn.world_programs().unfinished == 0 ? still + 1 : 0;
        }
        const std::uint64_t named = rn.world_programs().asked;
        JAGE_CHECK(still == 30 && rn.material_programs(kSmoke) == jage::renderer::MaterialPrograms::NotDrawn);
        w.get<jage::scene::Transform>(cam)->rotation = {0, 1, 0, 0};
        draw();
        std::printf("    %s: %llu draws named, programs after the turn %u\n", ahead ? "with what the world holds" : "with what is in view alone", static_cast<unsigned long long>(named), static_cast<unsigned>(rn.material_programs(kSmoke)));
        JAGE_CHECK((named != 0) == ahead);
        JAGE_CHECK(rn.material_programs(kSmoke) == (ahead ? jage::renderer::MaterialPrograms::Made : jage::renderer::MaterialPrograms::Making));
        rn.set_threaded_pipelines(false);
        v::release_system(w);
        v::detach_renderer(rn);
    }
    jage::jobs::stop();
}

// Two particle systems draw through meshes of their own names, so at a depth tie the opaque order does not follow which one came first.
JAGE_TEST(gpu, two_particle_systems_draw_through_meshes_of_their_own_names) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "particle mesh names");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
    const auto live_keys = [&rn] {
        std::vector<std::uint64_t> keys;
        rn.meshes().for_each_live([&keys](const jage::renderer::GpuMesh& mesh) { if (!mesh.lods.empty()) keys.push_back(mesh.key_hash); });
        std::sort(keys.begin(), keys.end());
        return keys;
    };
    std::vector<std::uint8_t> img;
    JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
    const std::size_t scene_meshes = live_keys().size();
    for (const float x : {-0.5f, 0.5f}) {
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(emitter(w, {x, 1.2f, 0.5f}));
        m.playing = true;
        m.path = v::ParticlePath::Cpu;
        m.start_lifetime = v::constant(3);
        m.emission_rate = v::constant(100);
        m.start_size = v::constant(0.2f);
    }
    v::System& sys = v::system_for(w);
    jage::scene::TransformSystem t;
    for (int f = 0; f < 10; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error)); }
    const std::vector<std::uint64_t> keys = live_keys();
    const bool distinct = std::adjacent_find(keys.begin(), keys.end()) == keys.end();
    std::printf("    %zu live meshes, %zu of the scene, their order keys %s\n", keys.size(), scene_meshes, distinct ? "distinct" : "shared");
    JAGE_CHECK(keys.size() >= scene_meshes + 2 && distinct);
    v::release_system(w);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// The GPU path's draw takes as many quads as serials may be alive, not every slot of the ring; the CPU form draws the live particles.
JAGE_TEST(gpu, the_gpu_path_draws_as_many_quads_as_serials_may_be_alive) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const bool form = gpu_form(rn);
    std::size_t live = 0;
    auto triangles = [&](bool with, std::uint32_t& serial) {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        Entity e{};
        if (with) {
            e = emitter(w, {0, 1.2f, 0.5f});
            v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
            m.playing = true;
            m.path = v::ParticlePath::Gpu;
            m.max_particles = 2000;
            m.start_lifetime = v::constant(1);
            m.emission_rate = v::constant(60);
            m.start_size = v::constant(0.1f);
        }
        v::System& sys = v::system_for(w);
        sys.set_gpu(form);
        jage::scene::TransformSystem t;
        std::vector<std::uint8_t> img;
        for (int f = 0; f < 30; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error)); }
        serial = with ? w.get_read<v::ParticleState>(e)->serial : 0;
        if (with) live = count(w, e);
        const std::uint64_t n = rn.stats().triangles;
        v::release_system(w);
        return n;
    };
    std::uint32_t serial = 0, none = 0;
    const std::uint64_t base = triangles(false, none), drawn = triangles(true, serial);
    std::printf("    triangles: %llu without the emitter, %llu with it, %u serials, %zu particles on the CPU\n", static_cast<unsigned long long>(base), static_cast<unsigned long long>(drawn), serial, live);
    if (form) JAGE_CHECK(serial == 30 && live == 0 && drawn - base == 2ull * serial);
    else JAGE_CHECK(live > 20 && drawn - base == 2ull * live);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// A ring of 64 slots that has wrapped draws the picture of one of 4096 that has not: the same serials, oldest first; so does a ring of 31
// whose window spans every slot, its overlapping translucent quads in the order of their serials.
JAGE_TEST(gpu, a_wrapped_ring_draws_the_picture_of_an_unwrapped_one) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    bool form = false;
    auto frames = [&](std::uint32_t slots, std::vector<std::vector<std::uint8_t>>& out, std::vector<std::uint32_t>* windows = nullptr) {
        (void)jage::test::render_without_recovery_loss(*dev, [&](int) {
            out.clear();
            if (windows != nullptr) windows->clear();
            jage::renderer::Renderer rn(*dev);
            std::string error;
            JAGE_CHECK(rn.init(error));
            v::attach_renderer(rn);
            form = gpu_form(rn, windows != nullptr);
            jage::ecs::World w;
            jage::renderer::TestScene ts;
            JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
            const Entity e = emitter(w, {0, 1.2f, 0.5f});
            v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
            m.playing = true;
            m.path = v::ParticlePath::Gpu;
            m.max_particles = slots;
            m.start_lifetime = v::constant(0.5f);
            m.emission_rate = v::constant(60);
            m.start_speed = v::constant(0.4f);
            m.start_size = v::constant(0.5f);
            m.start_color.mode = v::ParticleGradientMode::TwoColors;
            m.start_color.color_min = {1, 0.1f, 0.1f, 0.6f};
            m.start_color.color = {0.1f, 0.3f, 1, 0.6f};
            w.get<v::ParticleShape>(e)->kind = v::ParticleShapeKind::Sphere;
            w.get<v::ParticleShape>(e)->radius = 0.05f;
            v::System& sys = v::system_for(w);
            sys.set_gpu(form);
            jage::scene::TransformSystem t;
            std::vector<std::uint8_t> img;
            for (int f = 0; f < 150; ++f) {
                (void)t.update(w);
                sys.update(1.0f / 60.0f, 1);
                JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
                if (f >= 86) out.push_back(img);
                if (f >= 86 && windows != nullptr) for (const v::GpuUpdate& u : sys.gpu_updates()) if (u.entity == e) windows->push_back(u.live);
            }
            v::release_system(w);
            v::detach_renderer(rn);
        });
    };
    std::vector<std::vector<std::uint8_t>> wrapped, unwrapped;
    frames(64, wrapped);
    frames(4096, unwrapped);
    int apart = 0;
    for (std::size_t f = 0; f < wrapped.size() && f < unwrapped.size(); ++f) apart += wrapped[f] == unwrapped[f] ? 0 : 1;
    std::printf("    %zu frames after the 64-slot ring wrapped, %d apart from the 4096-slot ring\n", wrapped.size(), apart);
    JAGE_CHECK(wrapped.size() == 64 && unwrapped.size() == 64 && apart == 0);
    std::vector<std::vector<std::uint8_t>> full;
    std::vector<std::uint32_t> windows;
    frames(31, full, &windows);
    int full_apart = 0;
    for (std::size_t f = 0; f < full.size() && f < unwrapped.size(); ++f) full_apart += full[f] == unwrapped[f] ? 0 : 1;
    const auto spans = static_cast<std::size_t>(std::count(windows.begin(), windows.end(), 31u));
    std::printf("    a 31-slot ring: its window spans every slot in %zu of %zu frames, %d apart from the 4096-slot ring\n", spans, windows.size(), full_apart);
    // the CPU form has no ring: its 30 live particles are the same in 31, 64 and 4096 slots, and no update names a window
    JAGE_CHECK(full.size() == 64 && full_apart == 0 && (form ? windows.size() == 64 && spans == 64 : windows.empty()));
    jage::jobs::stop();
}

// The compaction keeps every live quad in place: the same particles drawn from a 9999-slot ring that wrapped, behind a window of 0.5 s, and from
// a 32768-slot one behind a window of 3 s (22 500 serials, 352 blocks, most dead), render byte equal: other blocks, ranks, lanes and scan rounds; so does the draw without compaction.
namespace {
v::ParticleCurve lifetime_steps(float early, float late) {
    const float inf = std::numeric_limits<float>::infinity();
    v::ParticleCurve c;
    c.mode = v::ParticleCurveMode::TwoCurves;
    c.count = late != early ? 3 : 2;
    c.count_min = 2;
    c.keys[0] = {0.0f, early, inf, inf};
    c.keys[1] = late != early ? jage::renderer::CurveKey{0.9f, late, inf, inf} : jage::renderer::CurveKey{1.0f, early, inf, inf};
    c.keys[2] = {1.0f, late, inf, inf};
    c.keys_min[0] = {0.0f, 0.2f, inf, inf};
    c.keys_min[1] = {1.0f, 0.2f, inf, inf};
    return c;
}

struct CompactedRun {
    std::uint32_t slots = 0;
    v::ParticleCurve lifetime;
    float rate = 15000;
    v::GpuCompaction mode = v::GpuCompaction::On;
    int on_at = -1;
    int from = 60;
    int dropped = -1;  // a frame whose first submit the Metal backend drops as a GPU recovery's victim, on the first render only
};

struct CompactedFrames {
    std::vector<std::vector<std::uint8_t>> images;
    std::uint32_t window = 0;
    bool compacts_by_default = false;
    bool gpu = false;  // the renderer simulates on the GPU; without it nothing compacts and no update names a window
};

// 90 frames of a GPU emitter in the test scene; a render a foreign GPU recovery cut short is rendered again, never returned.
CompactedFrames compacted_frames(jage::rhi::Device& dev, const CompactedRun& run) {
    CompactedFrames out;
    (void)jage::test::render_without_recovery_loss(dev, [&](int attempt) {
        out = {};
        jage::renderer::Renderer rn(dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        v::attach_renderer(rn);
        out.compacts_by_default = v::gpu_compacts(rn);
        out.gpu = gpu_form(rn, false);
        JAGE_CHECK(v::set_gpu_compaction(rn, run.mode) && v::gpu_compacts(rn) == (out.gpu && run.mode == v::GpuCompaction::On));
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        const Entity e = emitter(w, {0, 1.2f, 0.5f});
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.playing = true;
        m.path = v::ParticlePath::Gpu;
        m.duration = 10;
        m.max_particles = run.slots;
        m.start_lifetime = run.lifetime;
        m.emission_rate = v::constant(run.rate);
        m.start_speed = v::constant(0.5f);
        m.start_size = v::constant(0.05f);
        m.start_color.mode = v::ParticleGradientMode::TwoColors;
        m.start_color.color_min = {1, 0.1f, 0.1f, 0.6f};
        m.start_color.color = {0.1f, 0.3f, 1, 0.6f};
        w.get<v::ParticleShape>(e)->kind = v::ParticleShapeKind::Sphere;
        w.get<v::ParticleShape>(e)->radius = 0.3f;
        v::System& sys = v::system_for(w);
        sys.set_gpu(out.gpu);
        jage::scene::TransformSystem t;
        std::vector<std::uint8_t> img;
        (void)attempt;
        for (int f = 0; f < 90; ++f) {
            if (f == run.on_at) JAGE_CHECK(v::set_gpu_compaction(rn, v::GpuCompaction::On) && v::gpu_compacts(rn) == out.gpu);
#if defined(__APPLE__)
            if (f == run.dropped && attempt == 0 && dev.capabilities().backend == jage::rhi::Backend::Metal) jage::rhi::metal_faults::drop_submits_unsignalled(1, true);
#endif
            (void)t.update(w);
            sys.update(1.0f / 60.0f, 1);
            JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
            if (f >= run.from || run.rate < 100) out.images.push_back(img);
        }
        for (const v::GpuUpdate& u : sys.gpu_updates()) if (u.entity == e) out.window = u.live;
        v::release_system(w);
        v::detach_renderer(rn);
    });
    return out;
}
}  // namespace

JAGE_TEST(gpu, the_compacted_draw_is_the_same_behind_thousands_of_dead_serials) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const auto steps = lifetime_steps;
    bool auto_compacts = false, form = false;
    auto frames = [&](std::uint32_t slots, const v::ParticleCurve& lifetime, std::vector<std::vector<std::uint8_t>>& out, std::uint32_t& window, float rate = 15000, v::GpuCompaction mode = v::GpuCompaction::On, int on_at = -1, int from = 60) {
        CompactedFrames run = compacted_frames(*dev, {slots, lifetime, rate, mode, on_at, from});
        out = std::move(run.images);
        window = run.window;
        auto_compacts = run.compacts_by_default;
        form = run.gpu;
    };
    std::vector<std::vector<std::uint8_t>> near, far;
    std::uint32_t near_window = 0, far_window = 0;
    frames(9999, steps(0.5f, 0.5f), near, near_window);
    frames(32768, steps(0.5f, 3.0f), far, far_window, 15000, v::GpuCompaction::On, -1, 30);
    JAGE_CHECK(far.size() == 60);
    const std::vector<std::vector<std::uint8_t>> far_tail(far.begin() + 30, far.end());
    int apart = 0;
    for (std::size_t f = 0; f < near.size() && f < far_tail.size(); ++f) apart += near[f] == far_tail[f] ? 0 : 1;
    std::printf("    windows of %u and %u quads, %zu frames compared, %d apart\n", near_window, far_window, near.size(), apart);
    if (!form) std::printf("    %s simulates no particle on the GPU: the same particles from the CPU path, no window and no compaction in any mode\n", dev->capabilities().device_name.c_str());
    JAGE_CHECK(form ? near_window < 9999 && far_window > 256u * 64u : near_window == 0 && far_window == 0);
    JAGE_CHECK(near.size() == 30 && apart == 0);
    // the windowed draw without compaction, which a software device takes, draws the same pictures
    std::vector<std::vector<std::uint8_t>> plain;
    std::uint32_t plain_window = 0;
    const jage::rhi::ValidationCount plain_before = jage::rhi::validation_count_in_process();
    frames(32768, steps(0.5f, 3.0f), plain, plain_window, 15000, v::GpuCompaction::Off);
    const jage::rhi::ValidationCount plain_after = jage::rhi::validation_count_in_process();
    int plain_apart = 0;
    for (std::size_t f = 0; f < plain.size() && f < far_tail.size(); ++f) plain_apart += plain[f] == far_tail[f] ? 0 : 1;
    std::printf("    without compaction: %zu frames, %d apart, %llu layer messages, validating devices %u; this %s device compacts by default: %s\n", plain.size(), plain_apart,
                static_cast<unsigned long long>(plain_after.messages - plain_before.messages), plain_after.devices, dev->capabilities().software ? "software" : "hardware", auto_compacts ? "yes" : "no");
    JAGE_CHECK(plain.size() == 30 && plain_apart == 0 && auto_compacts == (form && !dev->capabilities().software));
    JAGE_CHECK(plain_after.messages == plain_before.messages);
    // compaction turned on mid-run: the records grow by the live words before the live simulation writes them
    std::vector<std::vector<std::uint8_t>> turned;
    std::uint32_t turned_window = 0;
    const jage::rhi::ValidationCount turned_before = jage::rhi::validation_count_in_process();
    frames(32768, steps(0.5f, 3.0f), turned, turned_window, 15000, v::GpuCompaction::Off, 30, 30);
    const jage::rhi::ValidationCount turned_after = jage::rhi::validation_count_in_process();
    int turned_apart = 0;
    for (std::size_t f = 0; f < turned.size() && f < far.size(); ++f) turned_apart += turned[f] == far[f] ? 0 : 1;
    std::printf("    compaction on from frame 30, frames 30 to 89: %zu frames, %d apart, %llu layer messages\n", turned.size(), turned_apart,
                static_cast<unsigned long long>(turned_after.messages - turned_before.messages));
    JAGE_CHECK(turned.size() == 60 && turned_apart == 0 && turned_after.messages == turned_before.messages);
    // and absolutely: one particle alive at a time (2 a second, 0.2 to 0.5 s) behind its dead elders is drawn while it lives
    std::vector<std::vector<std::uint8_t>> single;
    std::uint32_t single_window = 0;
    frames(64, steps(0.5f, 3.0f), single, single_window, 2);
    int shown = 0;
    for (const std::vector<std::uint8_t>& img : single) shown += img == single.front() ? 0 : 1;
    std::printf("    one at a time: %d of %zu frames show a particle, window %u\n", shown, single.size(), single_window);
    JAGE_CHECK(shown >= 10);
    jage::jobs::stop();
}

JAGE_TEST(gpu, code_births_draw_this_frame_and_cross_both_paths_while_the_copy_travels) {
    auto dev = jage::test::create_native_device("vfx-tests", true, "particle emission and readback");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    (void)jage::test::render_without_recovery_loss(*dev, [&](int) {
        jage::renderer::Renderer rn(*dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        v::attach_renderer(rn);
        if (!gpu_form(rn)) { v::detach_renderer(rn); return; }
        JAGE_CHECK(v::set_gpu_compaction(rn, v::GpuCompaction::Off));
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        const Entity e = emitter(w, {0, 1.2f, 0.5f});
        auto& m = *w.get<v::ParticleEmitter>(e);
        m.max_particles = 9000;
        m.play_on_awake = m.playing = m.emission_enabled = false;
        m.culling = v::ParticleCulling::AlwaysSimulate;
        auto& sys = v::system_for(w);
        sys.set_gpu(true);
        jage::scene::TransformSystem t;
        (void)t.update(w);
        const auto settings = jage::renderer::test_scene_settings();
        std::vector<std::uint8_t> empty, image;
        JAGE_CHECK(rn.render_to_image(w, settings, empty, error));
        const auto base = rn.stats().triangles;
        constexpr float dt = 1.0f / 64;
        std::uint32_t frames = 0, accepted = 0;
        std::vector<std::uint32_t> born;
        v::EmitValues p;
        p.has_position = p.has_velocity = p.has_color = p.has_size = p.has_lifetime = true;
        p.apply_shape = false;
        p.velocity = {0.25f, 0, 0};
        p.color = {1, 0, 0, 1};
        p.size = 0.08f;
        p.lifetime = 8;
        auto place = [&](std::uint32_t i) {
            p.position = {0.06f * (static_cast<float>(i % 25) - 12), 0.06f * (static_cast<float>(i / 25) - 10), 0};
            JAGE_CHECK(sys.emit(e, 1, &p) == 1);
            born.push_back(frames);
            ++accepted;
        };
        auto draw = [&] {
            JAGE_CHECK(rn.render_to_image(w, settings, image, error));
            JAGE_CHECK(rn.stats().triangles == base + 2ull * accepted);
            JAGE_CHECK(jage::rhi::compare_reference(image, empty, 0) > 0);
        };
        auto tick = [&] { sys.update(dt, 1); ++frames; };
        for (std::uint32_t i = 0; i < 500; ++i) place(i);
        tick();
        JAGE_CHECK(sys.gpu_path(e));
        draw();
        std::printf("    9000 slots, 500 requested, %llu quads drawn in the first frame\n", static_cast<unsigned long long>((rn.stats().triangles - base) / 2));
        auto hand_over = [&] {
            const auto start = frames;
            do {
                place(accepted);
                tick();
                draw();
                if (frames == start + 1) JAGE_CHECK(sys.gpu_path(e));
            } while (sys.gpu_path(e) && frames - start < dev->frames_in_flight() + 5);
            std::printf("    GPU to CPU in %u ticks, %zu particles back, %u accepted\n", frames - start, count(w, e), accepted);
            JAGE_CHECK(!sys.gpu_path(e) && count(w, e) == accepted);
            const auto& particles = w.get_read<v::ParticleData>(e)->particles;
            if (particles.size() != accepted) return;
            for (std::uint32_t i = 0; i < accepted; ++i) {
                const auto& q = particles[i];
                const float age = static_cast<float>(frames - born[i]) * dt;
                JAGE_CHECK(q.id == i + 1);
                JAGE_CHECK(near(q.position.x, 0.06f * (static_cast<float>(i % 25) - 12) + 0.25f * age));
                JAGE_CHECK(near(q.position.y, 0.06f * (static_cast<float>(i / 25) - 10)));
                JAGE_CHECK(near(q.velocity.x, 0.25f) && near(q.size, p.size) && near(q.lifetime, 8) && near(q.remaining, 8 - age));
                JAGE_CHECK(near(q.color.r, 1) && near(q.color.g, 0) && near(q.color.b, 0) && near(q.color.a, 1));
            }
            JAGE_CHECK(near(particles[accepted - 1].remaining, 8 - dt));
        };
        m.path = v::ParticlePath::Cpu;
        hand_over();
        m.path = v::ParticlePath::Auto;
        place(accepted);
        tick();
        JAGE_CHECK(sys.gpu_path(e));
        place(accepted);
        draw();
        m.max_particles = 10000;
        tick();
        draw();
        auto budget = sys.budget();
        budget.max_gpu_particles = 0;
        sys.set_budget(budget);
        hand_over();
        budget.max_gpu_particles = 10000;
        sys.set_budget(budget);
        tick();
        draw();
        JAGE_CHECK(sys.gpu_path(e));
        m.max_particles = 600;
        hand_over();
        v::release_system(w);
        v::detach_renderer(rn);
    });
    jage::jobs::stop();
}

// Bug: a CPU-to-GPU path switch with many unrendered ticks stretched earlier spawns to the final system_t lifetime.
JAGE_TEST(gpu, cpu_to_gpu_path_switch_keeps_every_particles_lifetime) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX path switch");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();

    const auto make_curve = [](std::initializer_list<std::pair<float, float>> pts) {
        v::ParticleCurve c;
        c.mode = v::ParticleCurveMode::Curve;
        c.multiplier = 1.0f;
        c.count = 0;
        for (const auto& [t, val] : pts) {
            c.keys[c.count++] = v::CurveKey{t, val, 0.0f, 0.0f};
        }
        return c;
    };

    const auto run_case = [&](const v::ParticleCurve& lifetime, bool check_mid) {
        std::size_t alive_diff = 0, mid_diff = 0, dead_diff = 0;
        bool switched_to_gpu = false;
        (void)jage::test::render_without_recovery_loss(*dev, [&](int) {
            alive_diff = mid_diff = dead_diff = 0;
            switched_to_gpu = false;
            jage::renderer::Renderer rn(*dev);
            std::string error;
            JAGE_CHECK(rn.init(error));
            v::attach_renderer(rn);
            const bool can_gpu = gpu_form(rn, false);
            JAGE_CHECK(v::set_gpu_compaction(rn, v::GpuCompaction::On) && v::gpu_compacts(rn) == can_gpu);
            jage::ecs::World w;
            jage::renderer::TestScene ts;
            JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
            const Entity e = emitter(w, {0, 1.2f, 0.5f});
            v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
            m.playing = false;
            m.play_on_awake = false;
            m.loop = false;
            m.path = v::ParticlePath::Gpu;
            m.duration = 1.0f;
            m.max_particles = 400;
            m.start_lifetime = lifetime;
            m.emission_rate = make_curve({{0.0f, 300.0f}, {0.8f, 300.0f}, {0.81f, 0.0f}, {1.0f, 0.0f}});
            m.start_speed = v::constant(0.5f);
            m.start_size = v::constant(0.25f);
            m.start_color.mode = v::ParticleGradientMode::Color;
            m.start_color.color = {1.0f, 0.2f, 0.1f, 1.0f};
            w.get<v::ParticleShape>(e)->kind = v::ParticleShapeKind::Sphere;
            w.get<v::ParticleShape>(e)->radius = 0.3f;
            v::System& sys = v::system_for(w);
            jage::scene::TransformSystem t;
            const auto settings = jage::renderer::test_scene_settings();
            std::vector<std::uint8_t> empty_img, alive_img, mid_img, dead_img;
            (void)t.update(w);
            JAGE_CHECK(rn.render_to_image(w, settings, empty_img, error));

            sys.set_gpu(false);
            v::play(m, *w.get<v::ParticleState>(e), e.id());
            for (int i = 0; i < 30; ++i) {
                (void)t.update(w);
                sys.update(1.0f / 60.0f, 1);
            }
            JAGE_CHECK(!w.get_read<v::ParticleState>(e)->on_gpu);
            JAGE_CHECK(rn.render_to_image(w, settings, alive_img, error));
            alive_diff = jage::rhi::compare_reference(alive_img, empty_img, 0);

            if (check_mid) {
                for (int i = 0; i < 24; ++i) {
                    (void)t.update(w);
                    sys.update(1.0f / 60.0f, 1);
                }
                JAGE_CHECK(rn.render_to_image(w, settings, mid_img, error));
                mid_diff = jage::rhi::compare_reference(mid_img, empty_img, 0);
                for (int i = 0; i < 66; ++i) {
                    (void)t.update(w);
                    sys.update(1.0f / 60.0f, 1);
                }
            } else {
                for (int i = 0; i < 90; ++i) {
                    (void)t.update(w);
                    sys.update(1.0f / 60.0f, 1);
                }
            }
            switched_to_gpu = w.get_read<v::ParticleState>(e)->on_gpu == can_gpu;
            JAGE_CHECK(rn.render_to_image(w, settings, dead_img, error));
            dead_diff = jage::rhi::compare_reference(dead_img, empty_img, 0);
            v::release_system(w);
            v::detach_renderer(rn);
        });
        return std::tuple{switched_to_gpu, alive_diff, mid_diff, dead_diff};
    };

    const auto [gpu1, alive1, mid1, dead1] = run_case(make_curve({{0.0f, 0.3f}, {0.9f, 0.3f}, {1.0f, 5.0f}}), false);
    std::printf("    curve lifetime switch (no mid render): switched=%d alive_diff=%zu dead_diff=%zu\n", gpu1 ? 1 : 0, alive1, dead1);
    JAGE_CHECK(gpu1 && alive1 > 0 && dead1 == 0);

    const auto [gpu2, alive2, mid2, dead2] = run_case(make_curve({{0.0f, 0.3f}, {0.9f, 0.3f}, {1.0f, 5.0f}}), true);
    std::printf("    curve lifetime switch (with mid render at 0.9 s): switched=%d alive_diff=%zu mid_diff=%zu dead_diff=%zu\n", gpu2 ? 1 : 0, alive2, mid2, dead2);
    JAGE_CHECK(gpu2 && alive2 > 0 && mid2 > 0 && dead2 == 0);

    const auto [gpu3, alive3, mid3, dead3] = run_case(v::constant(0.3f), false);
    std::printf("    constant 0.3 s lifetime switch (no mid render): switched=%d alive_diff=%zu dead_diff=%zu\n", gpu3 ? 1 : 0, alive3, dead3);
    JAGE_CHECK(gpu3 && alive3 > 0 && dead3 == 0);

    jage::jobs::stop();
}

// Bug: a frame whose command buffer another process's GPU recovery discarded (an innocent victim) was compared. The run renders again instead.
JAGE_TEST(gpu, a_frame_a_foreign_gpu_recovery_discarded_is_rendered_again_never_compared) {
#if !defined(__APPLE__)
    std::printf("    not Metal: no backend hook drops a submit as a recovery's victim, not checked\n");
#else
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const CompactedFrames clean = compacted_frames(*dev, {64, lifetime_steps(0.5f, 3.0f), 2});
    const std::uint64_t recovery_before = dev->gpu_recovery_errors();
    CompactedRun victim{64, lifetime_steps(0.5f, 3.0f), 2};
    victim.dropped = 45;
    const CompactedFrames again = compacted_frames(*dev, victim);
    const std::uint64_t victims = dev->gpu_recovery_errors() - recovery_before;
    int apart = 0;
    for (std::size_t f = 0; f < clean.images.size() && f < again.images.size(); ++f) apart += clean.images[f] == again.images[f] ? 0 : 1;
    std::printf("    frame 45 dropped as a recovery's victim (%llu buffers): %zu frames compared, %d apart from the clean run\n", static_cast<unsigned long long>(victims), again.images.size(), apart);
    JAGE_CHECK(victims >= 1 && clean.images.size() == 90 && again.images.size() == 90 && apart == 0);
    jage::jobs::stop();
#endif
}

// Bug: the depth-normals prepass drew GPU particles from the frame before's arguments, read undeclared. An opaque particle adds one prepass draw,
// the expansion runs before the prepass, and the layers report nothing.
JAGE_TEST(gpu, the_depth_normals_prepass_reads_this_frames_particle_arguments) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    JAGE_CHECK(v::set_gpu_compaction(rn, v::GpuCompaction::On));  // the indirect draw on every device, software ones included
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
    const Entity e = emitter(w, {0, 1.2f, 0.5f});
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.path = v::ParticlePath::Gpu;
    m.max_particles = 200;
    m.start_lifetime = v::constant(1);
    m.emission_rate = v::constant(60);
    v::System& sys = v::system_for(w);
    sys.set_gpu(gpu_form(rn));
    constexpr std::uint64_t kOpaqueParticle = 0x5f1a2e0000000001ull;
    rn.bind_material(kOpaqueParticle, rn.materials().default_material());  // opaque and lit: a DepthNormals pass
    jage::scene::TransformSystem t;
    jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    settings.depth_normals_prepass = true;
    settings.contact_shadows = jage::renderer::ContactShadowsTier::Medium;  // a reader of the prepass, which keeps it
    const auto target_format = [](const jage::rhi::Device& d) {
        return d.capabilities().hdr_targets && d.supports_format(jage::rhi::Format::RGBA16Float, jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::Sampled)
            ? jage::rhi::Format::RGBA16Float : jage::rhi::Format::RGBA8Srgb;
    };
    jage::rhi::TextureDesc td;
    td.width = settings.width; td.height = settings.height;
    td.format = target_format(*dev);
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    td.name = "vfx-prepass-target";
    const jage::rhi::TextureHandle target = dev->create_texture(td);
    std::size_t expand = SIZE_MAX, prepass = SIZE_MAX;
    std::uint32_t prepass_draws = 0, scene_draws = 0;
    std::uint64_t messages = jage::rhi::validation_count_in_process().messages;
    for (int f = 0; f < 4; ++f) {
        // frame 0 draws the default sprite, transparent: the scene's own prepass draws
        if (f == 1) {
            scene_draws = prepass_draws;
            w.get<v::ParticleRenderer>(e)->material.id = kOpaqueParticle;
            messages = jage::rhi::validation_count_in_process().messages;
        }
        (void)t.update(w);
        sys.update(1.0f / 60.0f, 1);
        jage::rendergraph::Graph graph(*dev);
        dev->begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, jage::rhi::ResourceState::Common, "vfx-prepass-target");
        rn.render(w, graph, id, settings);
        graph.export_resource(id, jage::rhi::ResourceState::Common);
        JAGE_CHECK(graph.compile());
        graph.execute();
        dev->end_frame();
        dev->wait_idle();
        const auto& passes = graph.frame_data().passes;
        for (std::size_t i = 0; i < passes.size(); ++i) {
            if (passes[i].name == "vfx-expand") expand = i;
            if (passes[i].name == "depth-normals" && !passes[i].culled) prepass = i;
        }
        prepass_draws = rn.stats().depth_normals_draws;
        graph.release();
    }
    const jage::rhi::ValidationCount vc = jage::rhi::validation_count_in_process();
    const std::uint64_t layer = vc.messages - messages;
    if (!rn.stats().depth_normals) {
        std::printf("    %s has no depth-normals prepass (no float colour targets); %llu layer messages\n",
                    dev->capabilities().device_name.c_str(), static_cast<unsigned long long>(layer));
        JAGE_CHECK(expand != SIZE_MAX && layer == 0);
    } else {
        std::printf("    pass order: vfx-expand %zu, depth-normals %zu (%u draws, %u without the particle); %llu layer messages, validating devices %u\n", expand, prepass, prepass_draws, scene_draws,
                    static_cast<unsigned long long>(layer), vc.devices);
        JAGE_CHECK(expand != SIZE_MAX && prepass != SIZE_MAX && expand < prepass && prepass_draws == scene_draws + 1 && layer == 0);
    }
    dev->destroy(target);
    v::release_system(w);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

namespace {
constexpr std::uint64_t kParticleCube = 0x5f1a2e0000002478ull;
// A cycle of seven expansion kinds: GPU rings of 64, 1000 and 4097 slots, CPU billboards, stretched, horizontal and mesh particles.
std::vector<Entity> add_mixed_emitters(jage::renderer::Renderer& rn, jage::ecs::World& w, const jage::renderer::TestScene& ts, int count, std::span<const int> only = {}) {
    rn.bind_mesh(kParticleCube, ts.mesh_cube);
    std::vector<Entity> added;
    for (int i = 0; i < count; ++i) {
        if (!only.empty() && std::find(only.begin(), only.end(), i) == only.end()) continue;
        const int kind = i % 7;
        const Entity e = emitter(w, {-1.5f + 0.5f * static_cast<float>(kind), 1.0f + 0.15f * static_cast<float>(i % 3), 0.5f - 0.35f * static_cast<float>(i / 7)});
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.seed = 7 + static_cast<std::uint32_t>(i);
        m.playing = true;
        m.path = kind < 3 ? v::ParticlePath::Gpu : v::ParticlePath::Cpu;
        m.max_particles = kind == 0 ? 64 : kind == 1 ? 1000 : kind == 2 ? 4097 : 400;
        m.start_lifetime = v::constant(kind == 0 ? 0.5f : 1.5f);
        m.emission_rate = v::constant(kind == 0 ? 200.0f : 120.0f);
        m.start_speed = v::constant(0.4f);
        m.start_size = v::constant(kind == 6 ? 0.06f : 0.12f);
        m.start_color.mode = v::ParticleGradientMode::TwoColors;
        m.start_color.color_min = {1, 0.15f * static_cast<float>(kind), 0.1f, 0.7f};
        m.start_color.color = {0.1f, 0.3f, 1, 0.7f};
        m.simulation_space = v::ParticleSpace::World;
        w.get<v::ParticleShape>(e)->kind = v::ParticleShapeKind::Sphere;
        w.get<v::ParticleShape>(e)->radius = 0.2f;
        v::ParticleRenderer& rd = *w.get<v::ParticleRenderer>(e);
        if (kind == 4) { rd.render_mode = v::ParticleRenderMode::Stretch; rd.velocity_scale = 0.3f; rd.sort_mode = v::ParticleSort::ByDistance; }
        if (kind == 5) rd.render_mode = v::ParticleRenderMode::HorizontalBillboard;
        if (kind == 6) { rd.render_mode = v::ParticleRenderMode::Mesh; rd.mesh.id = kParticleCube; }
        added.push_back(e);
    }
    return added;
}
}  // namespace

// 14 emitters of every kind simulate in one pass, expand in one and draw the stills of a pass per emitter (multi-emitter.rgba); the CPU form expands in 14.
JAGE_TEST(gpu, a_view_expands_all_its_emitters_in_one_pass_and_draws_the_stills_of_a_pass_per_emitter) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    std::vector<std::uint8_t> stills;
    std::uint64_t layer = 0;
    std::size_t expand_passes = 0, simulate_passes = 0;
    bool compacts = false, form = false;
    (void)jage::test::render_without_recovery_loss(*dev, [&](int) {
        stills.clear();
        jage::renderer::Renderer rn(*dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        v::attach_renderer(rn);
        compacts = v::gpu_compacts(rn);
        form = gpu_form(rn);
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        add_mixed_emitters(rn, w, ts, 14);
        v::System& sys = v::system_for(w);
        sys.set_gpu(form);
        jage::scene::TransformSystem t;
        const std::uint64_t messages = jage::rhi::validation_count_in_process().messages;
        std::vector<std::uint8_t> img;
        for (int f = 0; f < 60; ++f) {
            (void)t.update(w);
            sys.update(1.0f / 60.0f, 1);
            JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
            if (f == 29 || f == 59) stills.insert(stills.end(), img.begin(), img.end());
        }
        // one more frame through a graph of the test's own: its passes
        (void)t.update(w);
        sys.update(1.0f / 60.0f, 1);
        const jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
        jage::rhi::TextureDesc td;
        td.width = settings.width; td.height = settings.height;
        td.format = dev->capabilities().hdr_targets && dev->supports_format(jage::rhi::Format::RGBA16Float, jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::Sampled)
                        ? jage::rhi::Format::RGBA16Float : jage::rhi::Format::RGBA8Srgb;
        td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
        td.name = "vfx-passes-target";
        const jage::rhi::TextureHandle target = dev->create_texture(td);
        jage::rendergraph::Graph graph(*dev);
        dev->begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, jage::rhi::ResourceState::Common, "vfx-passes-target");
        rn.render(w, graph, id, settings);
        graph.export_resource(id, jage::rhi::ResourceState::Common);
        JAGE_CHECK(graph.compile());
        graph.execute();
        dev->end_frame();
        dev->wait_idle();
        expand_passes = simulate_passes = 0;
        for (const jage::rendergraph::PassStats& p : graph.frame_data().passes) {
            if (p.name.starts_with("vfx-expand")) ++expand_passes;
            if (p.name == "vfx-simulate") ++simulate_passes;
        }
        graph.release();
        dev->destroy(target);
        layer = jage::rhi::validation_count_in_process().messages - messages;
        v::release_system(w);
        v::detach_renderer(rn);
    });
    const std::string ref_file = std::string(JAGE_VFX_REFS) + "/vfx/multi-emitter" + std::string(jage::rhi::reference_suffix(dev->capabilities().backend)) + ".rgba";
    std::vector<std::uint8_t> ref;
    std::size_t apart = 0, beyond = 0;
    // JAGE_EXACT_REFERENCES holds the frames byte for byte on the machine the file was written on; other GPUs within four levels
    if (const jage::test::ReferenceLoad loaded = jage::test::load_reference(ref_file, stills, ref, true); loaded) {
        for (std::size_t i = 0; i < stills.size() && i < ref.size(); ++i) apart += stills[i] != ref[i] ? 1 : 0;
        beyond = jage::rhi::compare_reference(stills, ref, 4);
        if (beyond != 0) jage::test::keep_actual(ref_file, stills);
        JAGE_CHECK(beyond == 0);
    }
    std::printf("    14 emitters (compacting: %s): %zu vfx-expand passes, %zu vfx-simulate passes, %zu bytes apart from the stills of a pass per emitter, %zu beyond four levels, %llu layer messages\n",
                compacts ? "yes" : "no", expand_passes, simulate_passes, apart, beyond, static_cast<unsigned long long>(layer));
    // a capture writes one buffer, its emitter's: the CPU form keeps a pass per emitter and simulates in none
    JAGE_CHECK((form ? expand_passes == 1 && simulate_passes == 1 : expand_passes == 14 && simulate_passes == 0) && layer == 0);
    jage::jobs::stop();
}

// Nine emitters, then two: the arenas keep their size for a while, then shrink, and the two draw as in a world that only ever had them.
JAGE_TEST(gpu, the_arenas_shrink_after_the_emitters_left_and_the_rest_draws_as_before) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    constexpr int kKept[] = {3, 7};  // a CPU billboard and a GPU ring placed after the others
    constexpr int kWarm = 20, kStill = 150, kAfter = 10;
    std::vector<std::vector<std::uint8_t>> alone;
    std::vector<std::uint8_t> img;
    std::uint64_t layer = 0;
    v::ParticleArenaBytes full, held, shrunk, after;
    std::size_t apart = 0;
    bool form = false;
    (void)jage::test::render_without_recovery_loss(*dev, [&](int) {
        alone.clear();
        apart = 0;
        const std::uint64_t messages = jage::rhi::validation_count_in_process().messages;
        for (const bool nine : {false, true}) {
            jage::renderer::Renderer rn(*dev);
            std::string error;
            JAGE_CHECK(rn.init(error));
            v::attach_renderer(rn);
            form = gpu_form(rn, nine);
            jage::ecs::World w;
            jage::renderer::TestScene ts;
            JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
            const std::vector<Entity> added = add_mixed_emitters(rn, w, ts, 9, nine ? std::span<const int>{} : std::span<const int>(kKept));
            v::System& sys = v::system_for(w);
            sys.set_gpu(form);
            jage::scene::TransformSystem t;
            std::size_t frame = 0;
            bool kept = false;
            const auto draw = [&](bool update) {
                if (update) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); }
                JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
                if (!kept) return;
                if (!nine) alone.push_back(img);
                else if (frame >= alone.size() || img != alone[frame]) ++apart;
                ++frame;
            };
            for (int f = 0; f < kWarm; ++f) draw(true);
            if (nine) {
                full = v::particle_arena_bytes(rn);
                for (std::size_t i = 0; i < added.size(); ++i)
                    if (std::find(std::begin(kKept), std::end(kKept), static_cast<int>(i)) == std::end(kKept)) w.destroy(added[i]);
            }
            kept = true;
            // no update: the GPU ring's records reach the frames only through the arena, also across its shrink
            for (int f = 0; f < kStill; ++f) {
                draw(false);
                if (nine && f == 100) held = v::particle_arena_bytes(rn);
            }
            if (nine) shrunk = v::particle_arena_bytes(rn);
            for (int f = 0; f < kAfter; ++f) draw(true);
            if (nine) after = v::particle_arena_bytes(rn);
            v::release_system(w);
            v::detach_renderer(rn);
        }
        layer = jage::rhi::validation_count_in_process().messages - messages;
    });
    std::printf("    records %llu, vertices %llu, indices %llu bytes with nine; frame 100 of two: %llu, %llu, %llu; frame %d: %llu, %llu, %llu; %zu of %zu frames apart from two alone, %llu layer messages\n",
                static_cast<unsigned long long>(full.records), static_cast<unsigned long long>(full.vertices), static_cast<unsigned long long>(full.indices), static_cast<unsigned long long>(held.records),
                static_cast<unsigned long long>(held.vertices), static_cast<unsigned long long>(held.indices), kStill, static_cast<unsigned long long>(shrunk.records),
                static_cast<unsigned long long>(shrunk.vertices), static_cast<unsigned long long>(shrunk.indices), apart, alone.size(), static_cast<unsigned long long>(layer));
    if (form) {
        JAGE_CHECK(full.records > 0 && full.vertices > 0 && full.indices > 0);
        JAGE_CHECK(held.records == full.records && held.vertices == full.vertices && held.indices == full.indices);
        JAGE_CHECK(shrunk.records * 4 <= full.records && shrunk.vertices * 4 <= full.vertices && shrunk.indices == 0);
        JAGE_CHECK(after.records == shrunk.records && after.vertices == shrunk.vertices);
    } else {
        // no records at any time, and each emitter's own buffers leave eight frames after it: nothing waits for a shrink
        JAGE_CHECK(full.records == 0 && full.vertices > 0 && full.indices > 0);
        JAGE_CHECK(held.records == 0 && held.vertices > 0 && held.vertices * 4 <= full.vertices && held.indices == 0);
        JAGE_CHECK(shrunk.records == 0 && shrunk.vertices == held.vertices && shrunk.indices == 0);
        JAGE_CHECK(after.records == 0 && after.vertices == shrunk.vertices && after.indices == 0);
    }
    JAGE_CHECK(alone.size() == static_cast<std::size_t>(kStill + kAfter) && apart == 0 && layer == 0);
    jage::jobs::stop();
}

// A CPU emitter that grows to 5000 particles beside one of 400: the camera's vertex arena holds their quads and at most a quarter more.
JAGE_TEST(gpu, a_growing_emitter_leaves_its_camera_arena_at_most_a_quarter_over_what_its_targets_take) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    v::ParticleArenaBytes bytes;
    std::uint64_t layer = 0;
    std::uint32_t particles = 0;
    (void)jage::test::render_without_recovery_loss(*dev, [&](int) {
        const std::uint64_t messages = jage::rhi::validation_count_in_process().messages;
        jage::renderer::Renderer rn(*dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        v::attach_renderer(rn);
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        for (const std::uint32_t most : {400u, 5000u}) {
            const Entity e = emitter(w, {most == 400u ? -0.5f : 0.5f, 1.0f, 0.0f});
            v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
            m.playing = true;
            m.path = v::ParticlePath::Cpu;
            m.max_particles = most;
            m.start_lifetime = v::constant(3.0f);
            m.emission_rate = v::constant(most == 400u ? 4000.0f : 5000.0f);
            m.start_speed = v::constant(0.3f);
            m.start_size = v::constant(0.05f);
        }
        v::System& sys = v::system_for(w);
        jage::scene::TransformSystem t;
        std::vector<std::uint8_t> img;
        for (int f = 0; f < 90; ++f) {
            (void)t.update(w);
            sys.update(1.0f / 60.0f, 1);
            JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
        }
        bytes = v::particle_arena_bytes(rn);
        particles = sys.stats().particles;
        v::release_system(w);
        v::detach_renderer(rn);
        layer = jage::rhi::validation_count_in_process().messages - messages;
    });
    // targets of 512 and 8192 quads (the next powers of two), four vertices of 64 bytes each
    constexpr std::uint64_t kTaken = (512u + 8192u) * 4u * 64u;
    std::printf("    %u particles; vertex arena %llu bytes for %llu taken, %llu layer messages\n", particles, static_cast<unsigned long long>(bytes.vertices), static_cast<unsigned long long>(kTaken),
                static_cast<unsigned long long>(layer));
    JAGE_CHECK(particles == 5400u);
    JAGE_CHECK(bytes.vertices >= kTaken && bytes.vertices * 4 <= kTaken * 5);
    JAGE_CHECK(layer == 0);
    jage::jobs::stop();
}

// Bug: the GPU path multiplied the float of its elapsed seconds by the arc speed; 30 days in it stepped by 0.25 s and the loop jumped.
JAGE_TEST(gpu, a_looping_arc_on_the_gpu_thirty_days_on_spawns_where_it_did_in_its_first_hour) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const bool form = gpu_form(rn);
    auto render = [&](double base, std::vector<std::uint8_t>& img) {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        const Entity e = emitter(w, {0, 1.2f, 0.5f});
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.playing = true;
        m.path = v::ParticlePath::Gpu;
        m.start_lifetime = v::constant(3);
        m.start_speed = v::constant(0.4f);
        m.start_size = v::constant(0.08f);
        m.start_color = v::solid({1, 0.2f, 0.1f, 1});
        m.emission_rate = v::constant(120);
        m.max_particles = 2000;
        m.simulation_space = v::ParticleSpace::World;
        v::ParticleShape& shape = *w.get<v::ParticleShape>(e);
        shape.kind = v::ParticleShapeKind::Circle;
        shape.radius = 0.6f;
        shape.arc_mode = v::ParticleArcMode::Loop;
        shape.arc_speed = 0.5f;  // 30 days are whole loops
        v::System& sys = v::system_for(w);
        sys.set_gpu(form);
        jage::scene::TransformSystem t;
        for (int f = 0; f < 24; ++f) {
            (void)t.update(w);
            sys.update(1.0f / 64.0f, 1);
            if (f == 0) {
                jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<v::ParticleState>()}, {}, {}, {}, false});
                for (jage::ecs::ChunkView& c : q.chunks()) for (v::ParticleState& st : c.get<v::ParticleState>()) st.elapsed += base;
            }
            JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
        }
        v::release_system(w);
    };
    const double month = 30.0 * 86400.0;
    std::vector<std::uint8_t> first, later, shifted;
    render(1000.0, first);
    render(1000.0 + month, later);
    render(1000.5, shifted);
    auto differing = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) n += std::memcmp(&a[i], &b[i], 4) != 0 ? 1u : 0u; return n; };
    std::printf("    pixels that differ from the first hour's: half a loop on %zu, 30 days on %zu\n", differing(first, shifted), differing(first, later));
    JAGE_CHECK(differing(first, shifted) > 20);
    JAGE_CHECK(later == first);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// Bug: the GPU noise scroll added the float of rate times elapsed seconds to z; 2^24 s on a scroll of -256 cells a second is
// 2^32 cells, the lattice's own wrap, so the field must be the one of the first hour.
JAGE_TEST(gpu, a_noise_scroll_on_the_gpu_a_whole_lattice_wrap_on_is_the_field_of_its_first_hour) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    const bool form = gpu_form(rn);
    auto render = [&](double base, std::vector<std::uint8_t>& img) {
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        const Entity e = emitter(w, {0, 1.2f, 0.5f});
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.playing = true;
        m.path = v::ParticlePath::Gpu;
        m.start_lifetime = v::constant(3);
        m.start_speed = v::constant(0.1f);
        m.start_size = v::constant(0.05f);
        m.start_color = v::solid({0.2f, 1, 0.3f, 1});
        m.emission_rate = v::constant(4000);
        m.max_particles = 4000;
        m.simulation_space = v::ParticleSpace::World;
        w.get<v::ParticleShape>(e)->kind = v::ParticleShapeKind::Sphere;
        w.get<v::ParticleShape>(e)->radius = 0.6f;
        v::ParticleNoise noise;
        noise.enabled = true;
        noise.strength = v::constant(4);
        noise.frequency = 2;
        noise.scroll_speed = v::constant(-256);  // with 1/512 s frames the scroll's fraction is 0.5: the carry runs too
        JAGE_CHECK(w.set(e, noise));
        v::System& sys = v::system_for(w);
        sys.set_gpu(form);
        jage::scene::TransformSystem t;
        for (int f = 0; f < 24; ++f) {
            (void)t.update(w);
            sys.update(1.0f / 512.0f, 1);
            if (f == 0) {
                jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<v::ParticleState>()}, {}, {}, {}, false});
                for (jage::ecs::ChunkView& c : q.chunks()) for (v::ParticleState& st : c.get<v::ParticleState>()) st.elapsed += base;
            }
            JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), img, error));
        }
        v::release_system(w);
    };
    std::vector<std::uint8_t> first, wrapped, shifted;
    render(1000.0, first);
    render(1000.0 + 16777216.0, wrapped);
    render(1000.0 + 1.0 / 1024.0, shifted);
    auto differing = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) n += std::memcmp(&a[i], &b[i], 4) != 0 ? 1u : 0u; return n; };
    std::printf("    pixels that differ from the first hour's: a quarter cell of scroll on %zu, 2^24 s on %zu\n", differing(first, shifted), differing(first, wrapped));
    JAGE_CHECK(differing(first, shifted) > 20);
    JAGE_CHECK(wrapped == first);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// The bench's GPU figure is the GPU path's: a device without the GPU simulation measures the CPU path alone.
JAGE_TEST(gpu, the_bench_measures_the_gpu_path_only_where_the_renderer_simulates_on_the_gpu) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    bool form = false;
    {
        jage::renderer::Renderer rn(*dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        v::attach_renderer(rn);
        form = gpu_form(rn);
        v::detach_renderer(rn);
    }
    v::BenchReport b;
    std::string error;
    JAGE_CHECK(v::bench(dev.get(), 1000, 4, b, error));
    std::printf("    per 10 000 particles: CPU simulation %.0f ns, CPU records %.0f ns, their expansion %.0f ns, the GPU path %.0f ns (GPU simulation: %s)\n", b.cpu_simulate_ns, b.cpu_draw_ns, b.gpu_cpu_path_ns,
                b.gpu_ns, b.gpu_simulation ? "yes" : "no");
    JAGE_CHECK(b.gpu_simulation == form && b.cpu_simulate_ns > 0);
    if (!form) JAGE_CHECK(b.gpu_ns == 0);
    jage::jobs::stop();
}

// Global pass enumerator: VFX census lists the vfx_particles.slang compute pipelines so drawing an emitter in play builds none.
JAGE_TEST(gpu, the_census_lists_vfx_compute_pipelines) {
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    jage::renderer::RenderSettings s = jage::renderer::test_scene_settings();
    s.width = 64; s.height = 36; s.msaa = 1; s.scene_clipmap = jage::renderer::SceneClipmapTier::Off;
    {
        std::unique_ptr<r::Device> dev = jage::test::create_native_device("vfx-census-rec", true, "GPU VFX census");
        if (!dev) return;
        if (!jage::jobs::started()) jage::jobs::start();
        jage::renderer::Renderer rn(*dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        v::attach_renderer(rn);
        const bool simulates = v::gpu_simulates(rn);
        v::detach_renderer(rn);
        if (!simulates) {
            std::printf("    %s uses capture expansion (covered by vfx.floor)\n", dev->capabilities().device_name.c_str());
            jage::jobs::stop();
            return;
        }
        r::record_pipelines(true);
        JAGE_CHECK(rn.census(s, jage::renderer::ShaderCensus{}) > 0);
        list = r::recorded_pipelines();
        r::record_pipelines(false);
    }
    const auto play_once = [&](const char* label, bool replay, std::size_t& replayed_out) -> std::size_t {
        std::unique_ptr<r::Device> dev = jage::test::create_native_device(label, true, "GPU VFX census");
        if (!dev) return 0;
        replayed_out = replay ? r::replay_pipelines(*dev, list) : 0;
        jage::renderer::Renderer rn(*dev);
        std::string error;
        r::note_objects(true);
        (void)r::take_noted_objects();
        JAGE_CHECK(rn.init(error));
        v::attach_renderer(rn);
        jage::ecs::World w;
        jage::renderer::TestScene ts;
        JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
        v::link_vfx_components();
        const jage::ecs::Entity em = w.create<jage::scene::Transform, v::ParticleEmitter>();
        w.get<jage::scene::Transform>(em)->position = {0.0f, 1.0f, 0.5f};
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(em);
        m.auto_random_seed = false;
        m.seed = 7;
        m.playing = true;
        m.path = v::ParticlePath::Gpu;
        m.max_particles = 200;
        m.start_lifetime = v::constant(1);
        m.emission_rate = v::constant(120);
        m.start_size = v::constant(0.1f);
        v::System& sys = v::system_for(w);
        sys.set_gpu(true);
        jage::scene::TransformSystem transforms;
        std::vector<std::uint8_t> img;
        for (int f = 0; f < 2; ++f) {
            (void)transforms.update(w);
            sys.update(1.0f / 60.0f, 1);
            JAGE_CHECK(rn.render_to_image(w, s, img, error));
        }
        const std::vector<r::NotedObject> noted = r::take_noted_objects();
        r::note_objects(false);
        std::size_t vfx_made = 0;
        for (const r::NotedObject& o : noted) {
            if (o.kind == "compute pipeline" && o.name == "vfx-particles") {
                ++vfx_made;
                if (replay) std::printf("    vfx pipeline built in play: %s\n", o.name.c_str());
            }
        }
        v::release_system(w);
        v::detach_renderer(rn);
        return vfx_made;
    };
    std::size_t replayed = 0, cold_replayed = 0;
    const std::size_t vfx_made = play_once("vfx-census-play", true, replayed);
    const std::size_t cold_made = play_once("vfx-census-cold", false, cold_replayed);
    std::printf("    [vfx] replayed %zu, vfx-particles built in play: %zu (without replay: %zu)\n", replayed, vfx_made, cold_made);
    jage::jobs::stop();
    JAGE_CHECK(replayed > 0 && vfx_made == 0 && cold_made > 0);
}

// Emitters are culled by the cull projection: 24 on a ring draw alike over eight phases, and a reference frame shifted by half the
// image draws those of the frame without the shift.
JAGE_TEST(culling, the_emitters_in_view_follow_the_cull_projection_under_jitter) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
    std::vector<Entity> ring;
    for (int k = 0; k < 24; ++k) {
        const float a = static_cast<float>(k) * 0.2617994f;
        const Entity e = emitter(w, {6.0f * std::cos(a), 1.0f, 6.0f * std::sin(a)});
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.playing = true;
        m.loop = true;
        m.start_lifetime = v::constant(30);
        m.start_speed = v::constant(0.0f);
        m.start_size = v::constant(0.2f);
        m.emission_rate = v::constant(20);
        ring.push_back(e);
    }
    run(w, 0.5f);
    // the emitters the last frame camera frame saw (a ParticleState's visible, which only the frame camera writes)
    const auto seen = [&]() { std::uint32_t n = 0; for (const Entity e : ring) if (w.get_read<v::ParticleState>(e)->visible) ++n; return n; };
    const jage::renderer::RenderSettings s = jage::renderer::test_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(rn.render_to_image(w, s, img, error));
    const std::uint32_t plain = seen();
    jage::renderer::RenderSettings shifted = s;
    shifted.reference_offset = true;
    shifted.reference_offset_pixels[0] = static_cast<float>(s.width) / 2;
    JAGE_CHECK(rn.render_to_image(w, shifted, img, error));
    const std::uint32_t in_shift = seen();
    jage::renderer::RenderSettings temporal = s;
    temporal.aa_method = jage::renderer::AaMethod::Temporal;
    std::uint32_t lowest = 0xFFFFFFFFu, highest = 0;
    for (int f = 0; f < 8; ++f) {
        JAGE_CHECK(rn.render_to_image(w, temporal, img, error));
        lowest = std::min(lowest, seen());
        highest = std::max(highest, seen());
    }
    std::printf("    emitters seen: %u without a shift, %u after a reference frame shifted by half the image, %u to %u over eight phases\n", plain, in_shift, lowest, highest);
    JAGE_CHECK(plain > 0 && plain < 24 && in_shift == plain && lowest == highest);
    v::release_system(w);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// A particle whose bounds end a quarter pixel left of the view: inside the cull projection's pixel of pad in every phase, so its
// emitter stays seen; a frustum of the raster projection would lose it in the phases that move the image left.
JAGE_TEST(culling, an_emitter_a_quarter_pixel_outside_stays_seen_over_eight_phases) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    jage::ecs::World w;
    jage::renderer::link_renderer_components();
    const Entity cam = w.create<jage::scene::Transform, jage::renderer::Camera>();
    w.get<jage::renderer::Camera>(cam)->fov = 60;
    w.get<jage::renderer::Camera>(cam)->msaa = 1;
    jage::renderer::RenderSettings s = jage::renderer::test_scene_settings();
    s.aa_method = jage::renderer::AaMethod::Temporal;
    // the view's left plane at depth 10 + r: ndc -1; the bounds' right edge at ndc -1 less a quarter pixel
    const float r = 0.1f, depth = 10.0f;
    const float p00 = 1.0f / (std::tan(30.0f * 3.14159265f / 180.0f) * static_cast<float>(s.width) / static_cast<float>(s.height));
    const float ndc = -1.0f - 0.25f * 2.0f / static_cast<float>(s.width);
    const float x = ndc * (depth + r) / p00 - r;
    const Entity e = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.simulation_space = v::ParticleSpace::World;
    m.emission_enabled = false;
    v::System& sys = v::system_for(w);
    jage::scene::TransformSystem t;
    (void)t.update(w);
    v::EmitValues at;
    at.has_position = true; at.position = {x, 0, -depth};
    at.has_size = true; at.size = r;
    at.has_velocity = true; at.velocity = {0, 0, 0};
    at.has_lifetime = true; at.lifetime = 60;
    at.apply_shape = false;
    JAGE_CHECK(sys.emit(e, 1, &at) == 1);
    (void)t.update(w);
    sys.update(1.0f / 60.0f, 1);
    std::vector<std::uint8_t> img;
    std::uint32_t seen = 0;
    for (int f = 0; f < 8; ++f) {
        JAGE_CHECK(rn.render_to_image(w, s, img, error));
        if (w.get_read<v::ParticleState>(e)->visible) ++seen;
    }
    const v::ParticleState& st = *w.get_read<v::ParticleState>(e);
    std::printf("    the emitter a quarter pixel left of the view (bounds x %.4f to %.4f, z %.4f to %.4f; the particle at x %.4f): seen in %u of 8 phases\n", static_cast<double>(st.bounds_min.x),
                static_cast<double>(st.bounds_max.x), static_cast<double>(st.bounds_min.z), static_cast<double>(st.bounds_max.z), static_cast<double>(x), seen);
    JAGE_CHECK(seen == 8);
    v::release_system(w);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// bug: a looping emitter culled out of view never drew the particles a script emitted into view (CombatFx's smoke)
JAGE_TEST(culling, particles_emitted_by_hand_into_view_draw_from_a_culled_emitter) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
    std::vector<std::uint8_t> before, after;
    JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), before, error));
    const Entity e = emitter(w, {400, 1, 0});
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.loop = true;
    m.simulation_space = v::ParticleSpace::World;
    m.emission_enabled = false;
    v::System& sys = v::system_for(w);
    jage::scene::TransformSystem t;
    v::EmitValues far;
    far.has_lifetime = true; far.lifetime = 30;
    (void)t.update(w);
    (void)sys.emit(e, 1, &far);
    for (int f = 0; f < 3; ++f) { (void)t.update(w); sys.update(1.0f / 60.0f, 1); JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), after, error)); }
    // the state the window's camera leaves it in (an image render is no primary view)
    w.get<v::ParticleState>(e)->visible = false;
    JAGE_CHECK(w.get_read<v::ParticleState>(e)->bounds_min.x > 300);
    // a script's puff in front of the camera, between the updates: it draws in this frame and simulates in the next
    v::EmitValues near_view;
    near_view.has_position = true; near_view.position = {0, 1.2f, 0.5f};
    near_view.has_size = true; near_view.size = 0.8f;
    near_view.has_color = true; near_view.color = {1, 0.2f, 0.1f, 1};
    near_view.has_lifetime = true; near_view.lifetime = 5;
    near_view.apply_shape = false;
    JAGE_CHECK(sys.emit(e, 1, &near_view) == 1);
    JAGE_CHECK(rn.render_to_image(w, jage::renderer::test_scene_settings(), after, error));
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < after.size() && i + 3 < before.size(); i += 4) if (std::abs(static_cast<int>(after[i]) - static_cast<int>(before[i])) > 24) ++n;
    std::printf("    pixels the puff changed: %zu\n", n);
    JAGE_CHECK(n > 100);
    const float remaining = w.get_read<v::ParticleData>(e)->particles[1].remaining;
    (void)t.update(w); sys.update(1.0f / 60.0f, 1);
    JAGE_CHECK(w.get_read<v::ParticleData>(e)->particles[1].remaining < remaining);
    v::release_system(w);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// The frame camera draws none, and what stands before it still counts as seen, so the systems live on for the other cameras.
JAGE_TEST(culling, a_camera_without_particles_draws_the_scene_without_them_and_stops_no_system) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    jage::ecs::World w;
    jage::renderer::TestScene ts;
    JAGE_CHECK(jage::renderer::build_test_scene(rn, w, ts, error));
    const jage::renderer::RenderSettings s = jage::renderer::test_scene_settings();
    std::vector<std::uint8_t> bare, with, without;
    JAGE_CHECK(rn.render_to_image(w, s, bare, error));
    const Entity e = emitter(w, {0, 1.2f, 0.5f});
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.playing = true;
    m.loop = true;
    m.start_lifetime = v::constant(30);
    m.start_speed = v::constant(0.0f);
    m.start_size = v::constant(0.8f);
    m.emission_rate = v::constant(20);
    run(w, 0.5f);
    JAGE_CHECK(rn.render_to_image(w, s, with, error) && with != bare && w.get_read<v::ParticleState>(e)->visible);
    w.get<jage::renderer::Camera>(ts.camera)->effects.particles = false;
    w.get<v::ParticleState>(e)->visible = false;
    JAGE_CHECK(rn.render_to_image(w, s, without, error));
    JAGE_CHECK(without == bare && w.get_read<v::ParticleState>(e)->visible);
    v::release_system(w);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// bug: particles expanded in the world and were then moved to the render origin, so far out a small quad's corners fell on the float's grid
JAGE_TEST(culling, a_two_centimetre_particle_a_thousand_kilometres_out_draws_as_its_twin_at_the_origin) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    settings.msaa = 1;
    std::vector<std::uint8_t> frames[3];
    float origin = 0;
    // 977 render origin cells out on x and z; the positions are whole sixteenths of a metre, which the float holds there
    const float out = 977.0f * jage::renderer::Renderer::kRenderOriginGrid;
    for (int k = 0; k < 3; ++k) {
        const float at = k == 1 ? out : 0.0f;
        jage::ecs::World w;
        jage::renderer::link_renderer_components();
        const Entity cam = w.create<jage::scene::Transform, jage::renderer::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {at, 1.25f, at + 1.25f};
        jage::renderer::Camera* c = w.get<jage::renderer::Camera>(cam);
        c->fov = 10; c->msaa = 1; c->clear_flags = jage::renderer::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
        const Entity sun = w.create<jage::scene::Transform, jage::renderer::Light>();
        jage::renderer::Light* l = w.get<jage::renderer::Light>(sun);
        l->kind = jage::renderer::LightKind::Directional; jage::renderer::set_reference_intensity(*l, 2); l->shadows = false;
        const Entity e = emitter(w, {at, 1, at});
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.playing = true;
        m.simulation_space = v::ParticleSpace::World;
        m.emission_enabled = false;
        m.loop = true;
        m.start_speed = v::constant(0);
        v::System& sys = v::system_for(w);
        jage::scene::TransformSystem t;
        (void)t.update(w);
        v::EmitValues puff;
        puff.has_position = true; puff.position = {at, 1.25f, at + 0.5f};
        puff.has_size = true; puff.size = 0.02f;
        puff.has_color = true; puff.color = {1, 1, 1, 1};
        puff.has_lifetime = true; puff.lifetime = 5;
        puff.apply_shape = false;
        if (k < 2) JAGE_CHECK(sys.emit(e, 1, &puff) == 1);
        (void)t.update(w);
        sys.update(1.0f / 60.0f, 1);
        w.advance_tick();
        JAGE_CHECK(rn.render_to_image(w, settings, frames[k], error));
        if (k == 1) origin = rn.render_origin().x;
        v::release_system(w);
    }
    auto apart = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) if (std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])) > 24) ++n; return n; };
    const std::size_t drawn = apart(frames[0], frames[2]), far_drawn = apart(frames[1], frames[2]), twins = apart(frames[0], frames[1]);
    std::printf("    a 2 cm particle 75 cm from the camera: %zu pixels at the origin, %zu at %.0f m (render origin %.0f m), %zu apart\n", drawn, far_drawn, static_cast<double>(out), static_cast<double>(origin), twins);
    JAGE_CHECK(origin == out && drawn > 20 && far_drawn == drawn && twins == 0);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// bug: the camera velocity of stretched particles took the origin-relative camera less the world one, -origin x 60 m/s far out;
// a camera that moves stretches them far out as it does at the origin
JAGE_TEST(culling, a_still_camera_far_out_stretches_no_particle) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    settings.msaa = 1;
    std::vector<std::uint8_t> frames[2], moved[2];
    const float out = 977.0f * jage::renderer::Renderer::kRenderOriginGrid;
    for (int k = 0; k < 2; ++k) {
        const float at = k == 1 ? out : 0.0f;
        settings.time_seconds = 0;
        jage::ecs::World w;
        jage::renderer::link_renderer_components();
        const Entity cam = w.create<jage::scene::Transform, jage::renderer::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {at, 1.25f, at + 1.25f};
        jage::renderer::Camera* c = w.get<jage::renderer::Camera>(cam);
        c->fov = 30; c->msaa = 1; c->clear_flags = jage::renderer::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
        const Entity e = emitter(w, {at, 1, at});
        (void)w.add(e, jage::ecs::type_id<v::ParticleRenderer>());
        v::ParticleRenderer& rd = *w.get<v::ParticleRenderer>(e);
        rd.render_mode = v::ParticleRenderMode::Stretch;
        rd.camera_velocity_scale = 0.5f;
        rd.length_scale = 1;
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.playing = true;
        m.simulation_space = v::ParticleSpace::World;
        m.emission_enabled = false;
        m.loop = true;
        m.start_speed = v::constant(0);
        v::System& sys = v::system_for(w);
        jage::scene::TransformSystem t;
        (void)t.update(w);
        v::EmitValues puff;
        puff.has_position = true; puff.position = {at, 1.25f, at + 0.5f};
        puff.has_size = true; puff.size = 0.05f;
        puff.has_color = true; puff.color = {1, 1, 1, 1};
        puff.has_lifetime = true; puff.lifetime = 5;
        puff.apply_shape = false;
        JAGE_CHECK(sys.emit(e, 1, &puff) == 1);
        // two frames of a camera that stands still: the second one reads the camera's velocity
        for (int f = 0; f < 2; ++f) {
            (void)t.update(w);
            sys.update(1.0f / 60.0f, 1);
            w.advance_tick();
            JAGE_CHECK(rn.render_to_image(w, settings, frames[k], error));
        }
        // a frame later the camera stands 12.5 cm further along x, 7.5 m/s
        settings.time_seconds = 1.0 / 60.0;
        w.get<jage::scene::Transform>(cam)->position.x += 0.125f;
        (void)t.update(w);
        sys.update(1.0f / 60.0f, 1);
        w.advance_tick();
        JAGE_CHECK(rn.render_to_image(w, settings, moved[k], error));
        v::release_system(w);
    }
    std::size_t stretched = 0, moved_apart = 0;
    for (std::size_t i = 0; i + 3 < moved[0].size() && i + 3 < moved[1].size() && i + 3 < frames[0].size(); i += 4) {
        if (std::abs(static_cast<int>(moved[0][i]) - static_cast<int>(frames[0][i])) > 24) ++stretched;
        if (std::abs(static_cast<int>(moved[0][i]) - static_cast<int>(moved[1][i])) > 24) ++moved_apart;
    }
    std::printf("    the camera moving at 7.5 m/s: %zu pixels changed at the origin, %zu apart at %.0f m\n", stretched, moved_apart, static_cast<double>(out));
    JAGE_CHECK(stretched > 20 && moved_apart == 0);
    std::size_t lit = 0, apart = 0;
    for (std::size_t i = 0; i + 3 < frames[0].size() && i + 3 < frames[1].size(); i += 4) {
        if (frames[0][i] > 24) ++lit;
        if (std::abs(static_cast<int>(frames[0][i]) - static_cast<int>(frames[1][i])) > 24) ++apart;
    }
    std::printf("    a 5 cm stretched particle: %zu pixels at the origin, %zu apart at %.0f m\n", lit, apart, static_cast<double>(out));
    JAGE_CHECK(lit > 20 && apart == 0);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

// bug: a 2 cm trail renderer 1,000 km out rounded its width to the world's 62.5 mm step and drew nothing
JAGE_TEST(culling, a_thin_trail_far_out_draws_as_it_does_at_the_origin) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX simulation");
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    v::attach_renderer(rn);
    jage::renderer::RenderSettings settings = jage::renderer::test_scene_settings();
    settings.msaa = 1;
    settings.time_seconds = 0;
    std::vector<std::uint8_t> frames[2];
    const float out = 977.0f * jage::renderer::Renderer::kRenderOriginGrid;
    for (int k = 0; k < 2; ++k) {
        const float at = k == 1 ? out : 0.0f;
        jage::ecs::World w;
        jage::renderer::link_renderer_components();
        const Entity cam = w.create<jage::scene::Transform, jage::renderer::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {at, 1.25f, at + 1.25f};
        jage::renderer::Camera* c = w.get<jage::renderer::Camera>(cam);
        c->fov = 30; c->msaa = 1; c->clear_flags = jage::renderer::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
        // an upright trail: its width lies along x, which is 1,000 km out in the second world
        const Entity e = w.create<jage::scene::Transform, v::TrailRenderer>();
        w.get<jage::scene::Transform>(e)->position = {at, 1.5f, at + 0.5f};
        v::TrailRenderer& tr = *w.get<v::TrailRenderer>(e);
        tr.width = v::constant(0.02f);
        tr.color = v::solid({1, 1, 1, 1});
        for (int i = 0; i < 5; ++i) { v::TrailPoint p; p.position = {at, 1.0f + 0.125f * static_cast<float>(i), at + 0.5f}; tr.points.push_back(p); }
        jage::scene::TransformSystem t;
        (void)t.update(w);
        (void)v::system_for(w);
        w.advance_tick();
        JAGE_CHECK(rn.render_to_image(w, settings, frames[k], error));
        v::release_system(w);
    }
    std::size_t lit = 0, apart = 0;
    for (std::size_t i = 0; i + 3 < frames[0].size() && i + 3 < frames[1].size(); i += 4) {
        if (frames[0][i] > 24) ++lit;
        if (std::abs(static_cast<int>(frames[0][i]) - static_cast<int>(frames[1][i])) > 24) ++apart;
    }
    std::printf("    a 2 cm trail renderer: %zu pixels at the origin, %zu apart at %.0f m\n", lit, apart, static_cast<double>(out));
    JAGE_CHECK(lit > 20 && apart == 0);
    v::detach_renderer(rn);
    jage::jobs::stop();
}

JAGE_TEST(scene, the_cpu_storm_shares_scroll_and_only_builds_keys_for_camera_sorts) {
    v::ParticleEmitter main;
    main.simulation_space = v::ParticleSpace::World;
    v::ParticleNoise noise;
    noise.enabled = true;
    noise.frequency = 0.4f;
    noise.octaves = 2;
    noise.strength = v::constant(2);
    noise.scroll_speed = v::constant(-0.375f);
    v::Modules m;
    m.main = &main;
    m.noise = &noise;
    v::Frame frame;
    frame.dt = 1.0f / 60;
    v::ParticleState state;
    state.elapsed = 524288.125;
    state.seed = 13;
    v::ParticleData data;
    constexpr std::uint32_t count = 259;
    data.particles.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        v::Particle& p = data.particles[i];
        p.id = i;
        p.seed = i + 37;
        p.position = {static_cast<float>(i) * 0.25f, -0.75f, static_cast<float>(i % 5)};
        p.remaining = i == 0 || i == 127 || i == 128 ? 0.001f : 1;
    }
    auto reference = data;
    auto reference_state = state;
    const auto shared = v::step(m, state, data, frame, nullptr);
    noise.scroll_speed.mode = v::ParticleCurveMode::TwoConstants;
    noise.scroll_speed.constant_min = noise.scroll_speed.constant;
    const auto individual = v::step(m, reference_state, reference, frame, nullptr);
    JAGE_CHECK(shared.noise_points == count && shared.noise_scrolls == 1);
    JAGE_CHECK(individual.noise_points == count && individual.noise_scrolls == count - 3);
    const auto live = data.particles.size();
    if (live != count - 3 || reference.particles.size() != live) { JAGE_CHECK(false); return; }
    JAGE_CHECK(std::memcmp(data.particles.data(), reference.particles.data(), live * sizeof(v::Particle)) == 0);

    noise.scroll_speed = v::constant(0.5f);
    v::CpuRecords draw;
    std::vector<v::ExpandRecord> records;
    const auto build = [&](v::ParticleSort mode) {
        draw.build(m, state, data, {}, 1.0f, mode, {}, {0, 0, 1}, records);
    };
    build(v::ParticleSort::ByDistance);
    jage::test_alloc::start();
    const auto next = v::step(m, state, data, frame, nullptr);
    build(v::ParticleSort::ByDistance);
    const auto distance_keys = draw.sort_keys();
    build(v::ParticleSort::None);
    const auto allocations = jage::test_alloc::stop();
    JAGE_CHECK(next.noise_scrolls == 1 && distance_keys == live && draw.sort_keys() == 0);
    if (jage::test_alloc::counts()) JAGE_CHECK(allocations.thread_count == 0);

    for (auto& p : data.particles) p.position = {static_cast<float>(p.id % 7), 0, 1};
    build(v::ParticleSort::None);
    const auto original = records;
    if (original.size() != live) { JAGE_CHECK(false); return; }
    const auto matches = [&](const auto& expected) {
        return records.size() == live && std::memcmp(records.data(), expected.data(), live * sizeof(v::ExpandRecord)) == 0;
    };
    build(v::ParticleSort::YoungestInFront);
    JAGE_CHECK(draw.sort_keys() == 0 && matches(original));
    build(v::ParticleSort::ByDepth);
    JAGE_CHECK(draw.sort_keys() == live && matches(original));
    auto ordered = original;
    std::reverse(ordered.begin(), ordered.end());
    build(v::ParticleSort::OldestInFront);
    JAGE_CHECK(draw.sort_keys() == 0 && matches(ordered));
    ordered = original;
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.a[0] > b.a[0]; });
    build(v::ParticleSort::ByDistance);
    JAGE_CHECK(draw.sort_keys() == live && matches(ordered));
    data.particles.front().position.x = std::numeric_limits<float>::quiet_NaN();
    build(v::ParticleSort::ByDistance);
    JAGE_CHECK(records.size() == live && std::isnan(records.back().a[0]));
    JAGE_CHECK(std::count_if(records.begin(), records.end(), [](const auto& r) { return std::isnan(r.a[0]); }) == 1);
}

JAGE_TEST(scene, the_vfx_test_scene_runs_its_emitters_on_their_paths) {
    if (!jage::jobs::started()) jage::jobs::start();
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", true, "GPU VFX emitters");
    // the null backend has no GPU path: its CPU then simulates the GPU emitters too
    const bool native = dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null;
    v::SceneOptions o;
    o.frames = 60;
    v::SceneReport r;
    std::string error;
    JAGE_CHECK(v::run_scene(dev.get(), o, r, error));
    std::printf("    %u emitters (%u on the GPU), %u CPU particles, %u GPU slots, %u trail points: CPU %.3f ms + %.3f ms draw prep (wall %.3f + %.3f), GPU %.3f ms; budget %.1f / %.1f ms\n", r.emitters, r.gpu_emitters,
                r.particles, r.gpu_particles, r.trail_points, r.cpu_ms, r.collect_ms, r.cpu_wall_ms, r.collect_wall_ms, r.gpu_ms, static_cast<double>(r.budget.cpu_ms), static_cast<double>(r.budget.gpu_ms));
    JAGE_CHECK(r.emitters >= 8 && r.particles > 1000);
    JAGE_CHECK(r.cpu_ms > 0 && r.cpu_wall_ms > 0);  // both measures run
    // a device without the GPU simulation runs the storm on the CPU too, as the null backend
    if (native && !r.gpu_simulation) std::printf("    %s simulates no particle on the GPU: every emitter takes the CPU path\n", dev->capabilities().device_name.c_str());
    if (native) JAGE_CHECK(r.gpu_simulation ? r.gpu_emitters > 0 && r.gpu_particles > 0 : r.gpu_emitters == 0 && r.gpu_particles == 0 && r.particles > 20000);
    jage::jobs::stop();
}

// Bug: the probe vfx/scene held a drawn run's hash against an undrawn one's wherever no emitter ran on the GPU (the mobile budget, a
// device without the GPU simulation), and a drawn world has other entity ids and seeds: it failed there. The mobile budget puts every device in that case.
JAGE_TEST(scene, the_scene_probe_passes_where_the_cpu_simulates_every_emitter) {
    if (!jage::test::require_native_backend("the VFX scene probe on a drawing device")) return;
    const jage::core::Probe* probe = nullptr;
    for (const jage::core::Probe& p : jage::core::probes()) if (p.subsystem == "vfx" && p.name == "scene") probe = &p;
    JAGE_CHECK(probe != nullptr);
    if (probe == nullptr) return;
    const std::string profile = jage::shaders::default_profile();
    jage::shaders::set_default_profile("mobile");
    const bool ok = jage::core::run_probe(*probe).ok;
    jage::shaders::set_default_profile(profile);
    JAGE_CHECK(ok);
    if (jage::jobs::started()) jage::jobs::stop();
}

JAGE_TEST(cli, jage_vfx_simulate_gives_the_same_hash_every_run) {
    const std::string_view args[] = {"vfx", "simulate", "sparks", "--seed", "3", "--seconds", "0.5", "--json"};  // the burst is still in the air
    jage::platform::ProcessResult a, b;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, a));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, b));
    const std::size_t at = a.stdout_text.find("\"hash\"");
    JAGE_CHECK(at != std::string::npos && a.stdout_text == b.stdout_text && a.stdout_text.find("\"particles\": 0") == std::string::npos);
}

JAGE_TEST(cli, jage_vfx_refuses_an_option_its_subcommand_does_not_read) {
    const std::string_view compare[] = {"vfx", "scene", "--compare", "reference.png"};
    const std::string_view json[] = {"vfx", "budget", "--json"};
    jage::platform::ProcessResult a, b;
    JAGE_CHECK(jage::test::run_process(JAGE_DEV_CLI, compare, a, 2));
    JAGE_CHECK(a.stdout_text.find("unknown option --compare for vfx scene") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, json, b, 2));
    JAGE_CHECK(b.stdout_text.find("unknown option --json for vfx budget") != std::string::npos);
}

using jage::vfx::operator-;
using jage::vfx::operator*;

namespace {
// the sparks effect on a surface whose own plane its sparks bounce off and, with `marks`, scorch
Entity sparks_on_ground(jage::ecs::World& w, std::uint32_t seed, bool marks = true) {
    v::ParticleAsset a;
    std::vector<std::string> issues;
    JAGE_CHECK(v::builtin_effect("sparks", a));
    const Entity root = v::instantiate_asset(w, a, jage::ecs::kNullEntity, issues);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(root);
    m.auto_random_seed = false; m.seed = seed; m.loop = true;
    for (const jage::ecs::TypeId t : {jage::ecs::type_id<v::ParticleCollision>(), jage::ecs::type_id<v::ParticleCollisionDecal>()}) (void)w.add(root, t);
    v::ParticleCollision& c = *w.get<v::ParticleCollision>(root);
    c.enabled = true; c.bounce = v::constant(0.3f); c.dampen = v::constant(0.4f); c.radius_scale = 0.1f;
    c.planes.push_back(sc::EntityRef{root.id()});
    v::ParticleCollisionDecal& d = *w.get<v::ParticleCollisionDecal>(root);
    d.enabled = marks; d.size = v::between(0.06f, 0.14f); d.lifetime = 8; d.fade = 2; d.opacity = 0.9f; d.probability = 0.5f; d.min_speed = 1.5f; d.depth = 0.1f;
    return root;
}
std::uint64_t pool_hash(const v::System& s) {
    std::uint64_t h = 1469598103934665603ull;
    for (std::uint32_t i = 0; i < s.decal_count(); ++i) {
        const v::PooledDecal& d = s.decal(i);
        const float f[11] = {d.position.x, d.position.y, d.position.z, d.normal.x, d.normal.y, d.normal.z, d.tangent.x, d.tangent.y, d.tangent.z, d.size, d.age};
        unsigned char bytes[sizeof f];
        std::memcpy(bytes, f, sizeof f);
        for (const unsigned char b : bytes) h = (h ^ b) * 1099511628211ull;
    }
    return h;
}
}  // namespace

// Acceptance: a hit places a decal at the hit point, along the plane's normal, turned by a hash; the same frames place the same decals.
JAGE_TEST(decals, particle_hits_place_decals_at_the_hit_points_along_the_normal) {
    jage::ecs::World w;
    const Entity plane = w.create<jage::scene::Transform>();
    jage::scene::Transform& pt = *w.get<jage::scene::Transform>(plane);
    pt.position = {0.5f, 0.25f, -0.3f};
    pt.rotation = v::euler_degrees({30, 0, 0});
    const jage::scene::Mat4 pm = jage::scene::local_matrix(pt);
    const sc::Vec3 n = jage::scene::normalize(sc::Vec3{pm.m[4], pm.m[5], pm.m[6]});
    const Entity e = emitter(w);
    v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
    m.simulation_space = v::ParticleSpace::World; m.loop = false; m.emission_rate = v::constant(0); m.play_on_awake = false;
    for (const jage::ecs::TypeId t : {jage::ecs::type_id<v::ParticleCollision>(), jage::ecs::type_id<v::ParticleCollisionDecal>()}) (void)w.add(e, t);
    v::ParticleCollision& c = *w.get<v::ParticleCollision>(e);
    c.enabled = true; c.planes.push_back(sc::EntityRef{plane.id()}); c.min_kill_speed = 1e6f;
    v::ParticleCollisionDecal& d = *w.get<v::ParticleCollisionDecal>(e);
    d.enabled = true; d.size = v::constant(0.2f);
    v::System& s = v::system_for(w);
    // 16 particles falling straight down onto the tilted plane: where each touches it is known
    const float radius = 0.05f;
    std::vector<sc::Vec3> expected;
    for (int i = 0; i < 16; ++i) {
        v::EmitValues values;
        values.has_position = values.has_velocity = values.has_size = true;
        values.apply_shape = false;
        values.position = {-1.5f + static_cast<float>(i % 4), 3, -1.5f + static_cast<float>(i / 4)};
        values.velocity = {0, -4, 0};
        values.size = radius * 2;
        (void)s.emit(e, 1, &values);
        // the centre on its vertical line one radius off the plane, then the plane's point under it
        const float y = pt.position.y + (radius - n.x * (values.position.x - pt.position.x) - n.z * (values.position.z - pt.position.z)) / n.y;
        expected.push_back(sc::Vec3{values.position.x, y, values.position.z} - n * radius);
    }
    run(w, 1.5f);
    std::printf("decals %u of 16 hits\n", s.decal_count());
    JAGE_CHECK(s.decal_count() == 16);
    float worst = 0;
    for (std::uint32_t i = 0; i < s.decal_count(); ++i) {
        const v::PooledDecal& p = s.decal(i);
        float best = 1e9f;
        for (const sc::Vec3& x : expected) best = std::min(best, jage::scene::length(p.position - x));
        worst = std::max(worst, best);
        JAGE_CHECK(jage::scene::length(p.normal - n) < 1e-5f && std::fabs(jage::scene::dot(p.tangent, n)) < 1e-5f && near(jage::scene::length(p.tangent), 1, 1e-5f) && p.size == 0.2f);
    }
    std::printf("farthest decal from its hit point: %.6f m (bound 0.001)\n", static_cast<double>(worst));
    JAGE_CHECK(worst <= 0.001f);
    // the rolls differ by the hash
    JAGE_CHECK(s.decal_count() < 2 || jage::scene::length(s.decal(0).tangent - s.decal(1).tangent) > 1e-3f);
    v::release_system(w);

    // sparks on the ground: scorch marks on it, within the sparks' reach (8 m/s for 0.8 s)
    std::uint64_t hashes[2] = {0, 0};
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) jage::jobs::start();
        jage::ecs::World g;
        (void)sparks_on_ground(g, 11);
        (void)sparks_on_ground(g, 12);  // two emitters: the second pass steps them on the job system
        run(g, 2);
        const v::System& gs = v::system_for(g);
        JAGE_CHECK(gs.decal_count() > 10);
        for (std::uint32_t i = 0; i < gs.decal_count(); ++i) {
            const v::PooledDecal& p = gs.decal(i);
            JAGE_CHECK(std::fabs(p.position.y) <= 0.001f && near(p.normal.y, 1, 1e-6f) && std::sqrt(p.position.x * p.position.x + p.position.z * p.position.z) <= 6.4f);
            JAGE_CHECK(p.look == v::ParticleDecalLook::Scorch && p.size >= 0.06f && p.size <= 0.14f);
        }
        hashes[pass] = pool_hash(gs);
        std::printf("sparks: %u scorch marks, pool hash %016llx%s\n", gs.decal_count(), static_cast<unsigned long long>(hashes[pass]), pass == 1 ? " (job system)" : "");
        v::release_system(g);
        if (pass == 1) jage::jobs::stop();
    }
    JAGE_CHECK(hashes[0] == hashes[1]);
}

// Acceptance: the pool holds max_decals and recycles its oldest, decals fade and expire, the switch and the profile's decals key place none.
JAGE_TEST(decals, the_pool_bound_recycling_the_frame_budget_the_fade_and_the_switch) {
    jage::ecs::World w;
    v::System& s = v::system_for(w);
    v::Budget b = v::budget_for("desktop");
    b.max_decals = 8;
    s.set_budget(b);
    v::PooledDecal d;
    d.lifetime = 100;
    for (int i = 0; i < 5; ++i) JAGE_CHECK(s.place_decal(d));
    s.update(1.0f / 60, 1);
    for (int i = 0; i < 8; ++i) JAGE_CHECK(s.place_decal(d));
    std::printf("pool %u of %u, oldest serial %u, recycled %u\n", s.decal_count(), s.decal_capacity(), s.decal(0).serial, s.stats().decals_recycled);
    JAGE_CHECK(s.decal_count() == 8 && s.decal_capacity() == 8 && s.decal(0).serial == 5 && s.decal(7).serial == 12 && s.stats().decals_recycled == 5);
    // a ninth placement in the same frame is over the frame's budget
    JAGE_CHECK(!s.place_decal(d) && s.stats().decals_capped == 1 && s.decal(0).serial == 5);
    s.update(1.0f / 60, 1);
    JAGE_CHECK(s.place_decal(d) && s.decal(0).serial == 6);
    // fade over the last half second of one, then gone
    s.clear_decals();
    d.lifetime = 1; d.fade = 0.5f; d.opacity = 0.8f;
    JAGE_CHECK(s.place_decal(d));
    s.update(0.75f, 1);
    JAGE_CHECK(s.decal_count() == 1 && near(s.decal(0).alpha(), 0.4f, 1e-5f));
    s.update(0.3f, 1);
    JAGE_CHECK(s.decal_count() == 0 && s.stats().decals_expired == 1);
    // the profiles' pools
    JAGE_CHECK(v::budget_for("desktop").max_decals == 512 && v::budget_for("web").max_decals == 256 && v::budget_for("low").max_decals == 128 && v::budget_for("android").max_decals == 64);
    JAGE_CHECK(v::budget_for("server").max_decals == 0 && !v::budget_for("server").decals);
    // off at run time: none placed, the pool emptied
    JAGE_CHECK(s.place_decal(d) && s.decal_count() == 1);
    s.set_decals(false);
    JAGE_CHECK(s.decal_count() == 0 && !s.place_decal(d) && !s.decals_enabled());
    s.set_decals(true);
    v::release_system(w);
    // the sparks with the profile's switch off: no decals, the same particles
    std::uint64_t particles[2] = {0, 0};
    for (int off = 0; off < 2; ++off) {
        jage::ecs::World g;
        (void)sparks_on_ground(g, 11);
        v::System& gs = v::system_for(g);
        std::vector<std::string> issues;
        jage::core::json::Value j{jage::core::json::Object{}};
        j.set("decals", jage::core::json::Value(off == 0));
        gs.set_budget(v::budget_from_json(j, v::budget_for("desktop"), issues));
        run(g, 1);
        JAGE_CHECK(issues.empty() && (off == 0 ? gs.decal_count() > 0 : gs.decal_count() == 0));
        particles[off] = v::state_hash(g);
        v::release_system(g);
    }
    JAGE_CHECK(particles[0] == particles[1]);
}

// Acceptance: a full pool that recycles allocates nothing beyond what the same particles do without it.
JAGE_TEST(decals, frames_with_a_full_recycling_pool_allocate_nothing) {
    std::uint64_t allocations[2] = {0, 0}, placed = 0;
    for (int marks = 0; marks < 2; ++marks) {
        jage::ecs::World g;
        (void)sparks_on_ground(g, 11, marks == 1);
        v::System& s = v::system_for(g);
        v::Budget b = v::budget_for("desktop");
        b.max_decals = 16;
        s.set_budget(b);
        run(g, 3);
        JAGE_CHECK(s.decal_count() == (marks == 1 ? 16u : 0u));
        for (int f = 0; f < 240; ++f) {
            jage::test_alloc::start();
            s.update(1.0f / 60, 1);
            allocations[marks] += jage::test_alloc::stop().thread_count;
            placed += s.stats().decals_placed;
        }
        v::release_system(g);
    }
    std::printf("240 frames, %llu decals placed into a full pool of 16: %llu allocations, %llu without the decals\n", static_cast<unsigned long long>(placed), static_cast<unsigned long long>(allocations[1]),
                static_cast<unsigned long long>(allocations[0]));
    JAGE_CHECK(placed > 0);
    if (jage::test_alloc::counts()) JAGE_CHECK(allocations[1] <= allocations[0]);
}

// Acceptance: a burst at a point leaves from there, the effect's +y along the normal, in either space; the emitter stays where it is.
JAGE_TEST(modules, a_burst_at_a_point_leaves_along_the_normal) {
    for (const v::ParticleSpace space : {v::ParticleSpace::World, v::ParticleSpace::Local}) {
        jage::ecs::World w;
        const Entity e = emitter(w, {10, 0, 0});
        // without a shape particles leave along -z: a quarter turn makes that up
        w.get<v::ParticleShape>(e)->enabled = false;
        w.get<jage::scene::Transform>(e)->rotation = v::euler_degrees({90, 0, 0});
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(e);
        m.play_on_awake = m.loop = false;
        m.emission_rate = v::constant(0);
        m.simulation_space = space;
        m.start_speed = v::constant(2);
        m.bursts.push_back({0, 3, 3});
        run(w, 1.0f / 60);
        v::System& s = v::system_for(w);
        const jage::scene::Mat4 place = space == v::ParticleSpace::World ? jage::scene::Mat4{} : jage::scene::local_matrix(*w.get_read<jage::scene::Transform>(e));
        const sc::Vec3 at{1, 2, 3}, origin = place.transform_point({0, 0, 0});
        const sc::Vec3 normals[3] = {{0, 1, 0}, {1, 0, 0}, {0, -1, 0}};
        for (std::size_t i = 0; i < 3; ++i) {
            JAGE_CHECK(s.burst_at(e, at, normals[i], 1.5f) == 3);
            const v::ParticleData& data = *w.get_read<v::ParticleData>(e);
            JAGE_CHECK(data.particles.size() == 3 * (i + 1));
            for (std::size_t k = 3 * i; k < data.particles.size(); ++k) {
                const v::Particle& p = data.particles[k];
                const sc::Vec3 there = place.transform_point(p.position), thrown = place.transform_point(p.velocity) - origin;
                JAGE_CHECK(jage::scene::length(there - at) < 1e-4f && jage::scene::length(thrown - normals[i] * 3.0f) < 1e-4f);
            }
        }
        JAGE_CHECK(w.get_read<jage::scene::Transform>(e)->position.x == 10);
        v::release_system(w);
    }
}

// Acceptance: a decal stays on its surface when the floating origin moves.
JAGE_TEST(decals, a_floating_origin_move_takes_the_decals_along) {
    jage::ecs::World w;
    jage::scene::link_builtin_components();
    const Entity origin = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    v::System& s = v::system_for(w);
    run(w, 1.0f / 60);
    jage::scene::OriginWatch watch(w);
    (void)watch.moved();
    v::PooledDecal d;
    d.position = {990, 1, 2};
    JAGE_CHECK(s.place_decal(d));
    w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    JAGE_CHECK(watch.moved());
    const sc::Vec3 at = watch.map(d.position);
    run(w, 1.0f / 60);
    JAGE_CHECK(s.decal_count() == 1);
    if (s.decal_count() != 1) return;
    std::printf("after the move a decal is %.5f m from its surface point, %.1f m from where it was\n", static_cast<double>(jage::scene::length(s.decal(0).position - at)), static_cast<double>(jage::scene::length(at - d.position)));
    JAGE_CHECK(jage::scene::length(s.decal(0).position - at) < 1e-3f && jage::scene::length(at - d.position) > 100);
    v::release_system(w);
}

// Acceptance: queued decals draw in a pass of their own, absent with no decal and with the switch off; the frustum culls them.
JAGE_TEST(decals, the_queue_draws_in_its_own_pass_and_the_switch_drops_it) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("vfx-tests", false, "the queued decals' pass");
    if (dev == nullptr) return;
    jage::jobs::start();
    v::DecalBenchOptions o;
    o.width = 320; o.height = 180; o.frames = 3;
    v::DecalBenchReport on, off, none;
    std::string error;
    o.count = 64;
    JAGE_CHECK(v::run_decal_bench(dev.get(), o, on, error));
    o.off = true;
    JAGE_CHECK(v::run_decal_bench(dev.get(), o, off, error));
    o.off = false; o.count = 0;
    JAGE_CHECK(v::run_decal_bench(dev.get(), o, none, error));
    std::printf("on: %u queued, %u drawn, pass %d, %u feature passes; off: %u queued, pass %d, %u; none: pass %d, %u\n", on.queued, on.drawn, on.pass ? 1 : 0, on.feature_passes,
                off.queued, off.pass ? 1 : 0, off.feature_passes, none.pass ? 1 : 0, none.feature_passes);
    JAGE_CHECK(error.empty() && on.queued == 64 && on.drawn > 0 && on.drawn <= 64 && on.pass);
    JAGE_CHECK(off.queued == 0 && !off.pass && off.feature_passes + 1 == on.feature_passes);
    JAGE_CHECK(none.queued == 0 && !none.pass && none.feature_passes == off.feature_passes);
    jage::jobs::stop();
}
