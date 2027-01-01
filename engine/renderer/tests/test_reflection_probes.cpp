// Reflection probes (manual chapter 15, "Reflection probes"): the atlas, culling and shading rules on the CPU, then on the GPU.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>

#include "cache_frame.hpp"
#include "mesh_census.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/reflection_probes.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "../../rhi/tests/forwarding_device.hpp"
#include "probe_reader.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace rn = jage::renderer;
namespace p = jage::platform;
namespace sc = jage::schema;
using jage::ecs::Entity;
using jage::ecs::TypeId;

namespace {
bool close(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) <= eps; }
rn::ExtractedReflectionProbe probe_at(std::uint64_t id, sc::Vec3 center, sc::Vec3 size, float blend, int importance) {
    rn::ExtractedReflectionProbe e;
    e.entity = id;
    e.position = center;
    e.center = center;
    e.extents = {size.x / 2, size.y / 2, size.z / 2};
    e.probe.blend_distance = blend;
    e.probe.importance = importance;
    e.probe.box_size = size;
    return e;
}
rn::GpuReflectionProbe gpu_of(const rn::ExtractedReflectionProbe& e) { rn::ProbeAtlasRecord r; r.mip_count = 7; return rn::gpu_reflection_probe(e, r); }
float srgb8_to_linear(std::uint8_t v) { const float s = static_cast<float>(v) / 255.0f; return s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f); }
float half_value(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, mant = h & 1023u;
    const float v = exp == 0 ? std::ldexp(static_cast<float>(mant), -24) : std::ldexp(static_cast<float>(mant | 1024u), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}
}

// Level 0 has four blocks. Take the lowest child from the newest mask and merge on free.
JAGE_TEST(probes, buddy_allocator_splits_merges_and_takes_the_newest_mask) {
    rn::BuddyAllocator quad(5, 2);
    JAGE_CHECK(quad.level_count() == 5);
    rn::BuddyAllocation a;
    // a fresh tree splits block 0 down to level 4; the siblings of each split come next, then the parent's sibling
    for (int expect = 0; expect < 6; ++expect) JAGE_CHECK(quad.try_allocate(4, a) && a.level == 4 && a.index == expect);
    JAGE_CHECK(quad.try_allocate(3, a) && a.level == 3 && a.index == 2);
    JAGE_CHECK(quad.try_allocate(2, a) && a.level == 2 && a.index == 1);
    JAGE_CHECK(quad.try_allocate(1, a) && a.level == 1 && a.index == 1);
    // the three untouched level-0 blocks, then nothing at level 0; level 1 still has the split's siblings
    for (int expect = 1; expect < 4; ++expect) JAGE_CHECK(quad.try_allocate(0, a) && a.level == 0 && a.index == expect);
    JAGE_CHECK(!quad.try_allocate(0, a) && !quad.try_allocate(5, a) && !quad.try_allocate(-1, a));
    JAGE_CHECK(quad.try_allocate(1, a) && a.index == 2);

    // level 3 holds 256 blocks in four masks: a mask that gains a free bit is taken before older ones
    rn::BuddyAllocator deep(4, 2);
    for (int i = 0; i < 256; ++i) JAGE_CHECK(deep.try_allocate(3, a) && a.index == i);
    JAGE_CHECK(!deep.try_allocate(3, a) && !deep.try_allocate(0, a));
    deep.free({3, 3});
    deep.free({3, 200});
    JAGE_CHECK(deep.try_allocate(3, a) && a.index == 200);
    JAGE_CHECK(deep.try_allocate(3, a) && a.index == 3);
    // freeing the four children of a block frees the block; the whole tree merges back into level 0
    for (int i = 0; i < 256; ++i) deep.free({3, i});
    for (int expect = 0; expect < 4; ++expect) JAGE_CHECK(deep.try_allocate(0, a) && a.index == expect);
    JAGE_CHECK(!deep.try_allocate(3, a));
    deep.free({0, 2});
    JAGE_CHECK(deep.try_allocate(3, a) && a.index == 128);

    // three of four siblings free: no merge, so level 0 hands out the next whole block
    rn::BuddyAllocator part(2, 2);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(part.try_allocate(1, a) && a.index == i);
    part.free({1, 1}); part.free({1, 2}); part.free({1, 3});
    JAGE_CHECK(part.try_allocate(0, a) && a.index == 1);
    JAGE_CHECK(part.try_allocate(1, a) && a.index == 1);
    part.free({1, 1});
    part.free({1, 0});
    JAGE_CHECK(part.try_allocate(0, a) && a.index == 0);

    // Morton order: x in the even bits, y in the odd bits, 16 bits each
    JAGE_CHECK(rn::encode_morton2d(1, 0) == 1u && rn::encode_morton2d(0, 1) == 2u && rn::encode_morton2d(3, 5) == 39u);
    JAGE_CHECK(rn::encode_morton2d(0xFFFFu, 0) == 0x55555555u && rn::encode_morton2d(0, 0xFFFFu) == 0xAAAAAAAAu);
    JAGE_CHECK((rn::decode_morton2d(39u) == std::array<std::uint32_t, 2>{3, 5}));
    JAGE_CHECK((rn::decode_morton2d(0xAAAAAAAAu) == std::array<std::uint32_t, 2>{0, 0xFFFFu}));
    for (std::uint32_t code : {0u, 7u, 12345u, 0x9E3779B9u}) {
        const std::array<std::uint32_t, 2> xy = rn::decode_morton2d(code);
        JAGE_CHECK(rn::encode_morton2d(xy[0], xy[1]) == code);
    }
}

// A cap of one with a probe still capturing ahead of a ready one keeps the ready one: the cap counts captures.
JAGE_TEST(probes, the_cap_counts_probes_with_a_capture) {
    rn::ProbeAtlas atlas(16384);
    std::map<std::uint64_t, rn::ProbeAtlasInput> current;
    rn::ProbeAtlasInput capturing, ready;
    capturing.id = 1; capturing.has_texture = false; capturing.size = 64;
    ready.id = 2; ready.has_texture = true; ready.texture = 20; ready.size = 64; ready.update_count = 1; ready.intensity = 1;
    current[1] = capturing;
    current[2] = ready;
    const rn::ProbeAtlasInput visible[] = {capturing, ready};
    const rn::ProbeAtlasFrame f = atlas.update(visible, 1, current, 1);
    JAGE_CHECK(f.records.size() == 1 && f.records[0].id == 2 && f.records[0].input == 1);
}

JAGE_TEST(probes, the_smallest_padded_square_covers_six_faces) {
    for (const std::uint32_t face : {16u, 25u, 26u, 128u, 2048u}) {
        const auto chain = rn::probe_chain_layout(face);
        const std::uint32_t inner = chain.height - 2, smaller = chain.height / 2 - 2;
        JAGE_CHECK(inner * inner >= 6 * face * face && smaller * smaller < 6 * face * face);
        JAGE_CHECK(chain.mips == 7 && (chain.height & (chain.height - 1)) == 0);
        std::uint32_t x = 0;
        for (std::uint32_t m = 0; m < chain.mips; ++m) {
            JAGE_CHECK(chain.offset[m] == x && chain.size[m] == std::max(4u, chain.height >> m));
            x += chain.size[m];
        }
        JAGE_CHECK(chain.width == x);
    }
    rn::ProbeAtlas atlas(128);
    const rn::ProbeAtlasInput p25{1, true, 10, 25};
    const auto f = atlas.update({&p25, 1}, 1, {{1, p25}}, 1);
    JAGE_CHECK(f.records.size() == 1 && f.blits.size() == 7 && f.blits.front().size == 64);
}

JAGE_TEST(probes, atlas_grows_and_refills_only_changed_chains) {
    rn::ProbeAtlas atlas(16384);
    JAGE_CHECK(atlas.level_count() == 12 && atlas.width() == 1 && atlas.height() == 1);
    std::map<std::uint64_t, rn::ProbeAtlasInput> current;
    rn::ProbeAtlasInput a;
    a.id = 7; a.has_texture = true; a.texture = 70; a.size = 128; a.update_count = 1; a.intensity = 1;
    current[7] = a;
    rn::ProbeAtlasFrame f = atlas.update(std::span<const rn::ProbeAtlasInput>(&a, 1), 64, current, 1);
    JAGE_CHECK(f.grew && f.old_width == 1 && f.width == 1024 && f.height == 512 && f.records.size() == 1 && f.records[0].mip_count == 7);
    const std::uint32_t xs[7] = {0, 512, 768, 896, 960, 992, 1008}, sizes[7] = {512, 256, 128, 64, 32, 16, 8};
    JAGE_CHECK(f.blits.size() == 7);
    for (std::uint32_t m = 0; m < 7 && m < f.blits.size(); ++m) JAGE_CHECK(f.blits[m].mip == m && f.blits[m].x == xs[m] && f.blits[m].y == 0 && f.blits[m].size == sizes[m]);
    // Leave the mirrored texels outside the lookup rectangle.
    for (std::uint32_t m = 0; m < 7; ++m) {
        const float* so = f.records[0].mip_scale_offset[m];
        JAGE_CHECK(close(so[0], static_cast<float>(sizes[m] - 2) / 1024.0f) && close(so[1], static_cast<float>(sizes[m] - 2) / 512.0f) && close(so[2], static_cast<float>(xs[m] + 1) / 1024.0f) && close(so[3], 1.0f / 512.0f));
    }
    const rn::ProbeChainLayout l128 = rn::probe_chain_layout(128);
    JAGE_CHECK(l128.mips == 7 && l128.width == 1016 && l128.height == 512);
    for (std::uint32_t m = 0; m < 7; ++m) JAGE_CHECK(l128.size[m] == sizes[m]);
    // A four-texel square has two texels inside the border.
    const rn::ProbeChainLayout l16 = rn::probe_chain_layout(16);
    const std::uint32_t s16[7] = {64, 32, 16, 8, 4, 4, 4};
    for (std::uint32_t m = 0; m < 7; ++m) JAGE_CHECK(l16.size[m] == s16[m]);
    // A new intensity rewrites every mip.
    f = atlas.update(std::span<const rn::ProbeAtlasInput>(&a, 1), 64, current, 2);
    JAGE_CHECK(f.blits.empty() && !f.grew && f.records.size() == 1);
    a.intensity = 2; current[7] = a;
    f = atlas.update(std::span<const rn::ProbeAtlasInput>(&a, 1), 64, current, 3);
    JAGE_CHECK(f.blits.size() == 7 && close(f.blits[0].intensity, 2));
    a.update_count = 2; current[7] = a;
    f = atlas.update(std::span<const rn::ProbeAtlasInput>(&a, 1), 64, current, 4);
    JAGE_CHECK(f.blits.size() == 7);
    // a second probe: level-4 block 2 (Morton (0, 1)) below the first; the atlas grows to 1024 x 1024
    rn::ProbeAtlasInput b = a;
    b.id = 9; b.texture = 90;
    current[9] = b;
    const rn::ProbeAtlasInput both[2] = {a, b};
    f = atlas.update(both, 64, current, 5);
    JAGE_CHECK(f.grew && f.old_width == 1024 && f.old_height == 512 && f.width == 1024 && f.height == 1024 && f.records.size() == 2);
    JAGE_CHECK(!f.blits.empty() && f.blits[0].id == 9 && f.blits[0].x == 0 && f.blits[0].y == 512);
    f = atlas.update(both, 1, current, 6);
    JAGE_CHECK(f.records.size() == 1 && f.records[0].id == 7 && atlas.cached() == 2);
    // Replacing a finished chain at the same size changes the texels in place.
    a.texture = 71;
    current[7] = a;
    f = atlas.update({&a, 1}, 64, current, 10);
    JAGE_CHECK(f.evicted.empty() && f.blits.size() == 7 && f.blits[0].x == 0 && f.blits[0].y == 0);
    current.erase(9);
    a.size = 64;
    current[7] = a;
    f = atlas.update({&a, 1}, 64, current, 11);
    JAGE_CHECK(f.evicted.size() == 2 && atlas.cached() == 1 && f.blits.size() == 7 && f.blits[0].size == 256);
    a.has_texture = false;
    current[7] = a;
    f = atlas.update({&a, 1}, 64, current, 12);
    JAGE_CHECK(f.records.empty() && atlas.cached() == 0);
}

JAGE_TEST(probes, live_and_idle_chains_keep_their_squares_until_space_runs_out) {
    rn::ProbeAtlas atlas(128);
    rn::ProbeAtlasInput a{3, true, 30, 16, 1, 1, true}, b{4, true, 40, 16, 1}, c{5, true, 50, 16, 1};
    std::map<std::uint64_t, rn::ProbeAtlasInput> current{{3, a}, {4, b}, {5, c}};
    const rn::ProbeAtlasInput both[] = {a, b};
    const auto initial = atlas.update(both, 2, current, 1);
    JAGE_CHECK(initial.records.size() == 2 && initial.blits.size() == 14);
    if (initial.records.size() != 2 || initial.blits.size() != 14) return;
    auto f = atlas.update({&a, 1}, 2, current, 2);
    JAGE_CHECK(f.blits.empty() && f.evicted.empty());
    f = atlas.update(both, 2, current, 100);
    JAGE_CHECK(f.blits.empty() && f.evicted.empty() && atlas.cached() == 2);
    // Two chains fit. With both equally old, the second visible record must already be protected.
    ++a.update_count;
    current[3] = a;
    const rn::ProbeAtlasInput changed[] = {c, a};
    f = atlas.update(changed, 2, current, 101);
    JAGE_CHECK(f.evicted == std::vector<std::uint64_t>{4} && f.records.size() == 2 && !f.full_warning);
    JAGE_CHECK(f.blits.size() == 14 && atlas.cached() == 2);
    if (f.records.size() == 2) JAGE_CHECK(std::memcmp(initial.records[0].mip_scale_offset, f.records[1].mip_scale_offset, sizeof f.records[1].mip_scale_offset) == 0);
    for (std::size_t i = 7; i < f.blits.size() && i < 14; ++i) {
        const auto& before = initial.blits[i - 7];
        const auto& after = f.blits[i];
        JAGE_CHECK(after.id == a.id && after.x == before.x && after.y == before.y && after.size == before.size);
    }
    // Reuse the older chain when neither is visible.
    (void)atlas.update({&a, 1}, 1, current, 102);
    f = atlas.update({&b, 1}, 1, current, 103);
    JAGE_CHECK(f.evicted == std::vector<std::uint64_t>{5} && f.blits.size() == 7 && atlas.cached() == 2);
}

JAGE_TEST(probes, a_failed_placement_preserves_every_cached_square) {
    rn::ProbeAtlas atlas(256);
    const rn::ProbeAtlasInput a{1, true, 10, 32}, b{2, true, 20, 32}, c{3, true, 30, 16}, d{4, true, 40, 32}, huge{5, true, 50, 128};
    const std::map<std::uint64_t, rn::ProbeAtlasInput> current{{1, a}, {2, b}, {3, c}, {4, d}, {5, huge}};
    const rn::ProbeAtlasInput first[] = {a, b, c}, next[] = {huge, d, b, a};
    auto f = atlas.update(first, 3, current, 1);
    JAGE_CHECK(f.records.size() == 3 && f.blits.size() == 21);
    // Three 32-texel chains exceed 256 squared even without the idle 16-texel chain.
    f = atlas.update(next, 4, current, 2);
    JAGE_CHECK(f.full_warning && f.evicted.empty() && f.records.size() == 2 && f.blits.empty());
    f = atlas.update(first, 3, current, 3);
    JAGE_CHECK(!f.full_warning && f.blits.empty() && f.records.size() == 3 && atlas.cached() == 3);
}

JAGE_TEST(probes, one_part_in_256_ends_both_probe_and_sky_lookups) {
    auto first = gpu_of(probe_at(1, {}, {2, 2, 2}, 2, 1));
    const auto last = gpu_of(probe_at(3, {}, {4, 4, 4}, 1, 1));
    for (const float rest : {3.0f / 512, 2.0f / 512, 1.0f / 512}) {
        const auto second = gpu_of(probe_at(2, {}, {2, 1 - 2 * rest, 2}, 1, 1));
        const rn::GpuReflectionProbe list[] = {first, second, last};
        const auto probes = rn::blend_reflection_probes({}, list, false);
        const auto sky = rn::blend_reflection_probes({}, {list, 2}, false);
        const float left = rest > 1.0f / 256 ? rest : 0;
        JAGE_CHECK(probes.weights[0] == 0.5f && probes.weights[1] == 0.5f - rest);
        JAGE_CHECK(probes.weights[2] == left && probes.environment == 0 && sky.environment == left);
    }
    first.position[3] = -7.25f;
    const auto fading = rn::blend_reflection_probes({}, {&first, 1}, false);
    JAGE_CHECK(fading.weights[0] == 0.25f && fading.environment == 0.75f);
}

JAGE_TEST(probes, ordering_weights_box_projection_and_choice) {
    // importance first, then the smaller box, then the entity id; boxes outside the frustum drop out
    const rn::Mat4 view = rn::Mat4::look_at({0, 0, 10}, {0, 0, 0}, {0, 1, 0});
    const rn::Frustum fr = rn::Frustum::from(rn::Mat4::perspective(1.0f, 1.0f, 0.1f, 100.0f) * view);
    const std::vector<rn::ExtractedReflectionProbe> probes = {probe_at(1, {0, 0, 0}, {10, 10, 10}, 1, 1), probe_at(2, {0, 0, 0}, {4, 4, 4}, 1, 1), probe_at(3, {0, 0, 0}, {20, 20, 20}, 1, 5), probe_at(4, {0, 0, 40}, {2, 2, 2}, 1, 9), probe_at(5, {1, 0, 0}, {4, 4, 4}, 1, 1)};
    const std::vector<std::uint32_t> vis = rn::visible_reflection_probes(probes, fr, true, 64);
    JAGE_CHECK(vis.size() == 4 && vis[0] == 2 && vis[1] == 1 && vis[2] == 4 && vis[3] == 0);  // probe 4 sits behind the camera
    JAGE_CHECK(rn::visible_reflection_probes(probes, fr, true, 2).size() == 2);
    // at (4.5, 0, 0): A gives min(9.5, 0.5) / 1 = 0.5, B 2.25 -> 1 capped by what A left (0.5); total 1
    const rn::GpuReflectionProbe A = gpu_of(probe_at(1, {0, 0, 0}, {10, 10, 10}, 1, 1)), B = gpu_of(probe_at(2, {5, 0, 0}, {10, 10, 10}, 2, 1));
    {
        const rn::GpuReflectionProbe list[2] = {A, B};
        const rn::ProbeBlend w = rn::blend_reflection_probes({4.5f, 0, 0}, list, false);
        JAGE_CHECK(close(w.weights[0], 0.5f) && close(w.weights[1], 0.5f) && close(w.environment, 0));
        // B first takes everything; the loop stops before A
        const rn::GpuReflectionProbe swapped[2] = {B, A};
        const rn::ProbeBlend s = rn::blend_reflection_probes({4.5f, 0, 0}, swapped, false);
        JAGE_CHECK(close(s.weights[0], 1) && close(s.weights[1], 0) && close(s.environment, 0));
        // near both faces: A 0.25, B 0.1 / 2 = 0.05 at x 4.75... at (4.9, 0, 0): A 0.1, B min(4.9, 5) / 2 -> 1 capped 0.9
        const rn::ProbeBlend n = rn::blend_reflection_probes({-4.75f, 0, 0}, list, false);
        JAGE_CHECK(close(n.weights[0], 0.25f) && close(n.weights[1], 0) && close(n.environment, 0.75f));
    }
    {
        // box [-5, 5]^3 from (2, 0, 0): ray (1, 0.2, 0.1) meets x = 5 first at (5, 0.6, 0.3); w < 0 returns the ray
        rn::ExtractedReflectionProbe e = probe_at(1, {0, 0, 0}, {10, 10, 10}, 1, 1);
        e.probe.box_projection = true;
        const rn::GpuReflectionProbe g = gpu_of(e);
        JAGE_CHECK(g.position[3] > 0 && close(g.position[3], 7));
        const sc::Vec3 d1 = rn::box_projected_direction({1, 0.2f, 0.1f}, {2, 0, 0}, g);
        JAGE_CHECK(close(d1.x, 5, 1e-4f) && close(d1.y, 0.6f, 1e-4f) && close(d1.z, 0.3f, 1e-4f));
        const sc::Vec3 d2 = rn::box_projected_direction({1, 1, 0.1f}, {2, 0, 0}, g);
        JAGE_CHECK(close(d2.x, 5, 1e-4f) && close(d2.y, 3, 1e-4f) && close(d2.z, 0.3f, 1e-4f));
        e.probe.box_projection = false;
        const sc::Vec3 d3 = rn::box_projected_direction({1, 1, 0.1f}, {2, 0, 0}, gpu_of(e));
        JAGE_CHECK(close(d3.x, 1) && close(d3.y, 1) && close(d3.z, 0.1f));
        // turned +90 degrees about y: the ray meets x = -2 after 0.5, world (0.05, 0.05, 2); unturned: (0.65, 0.65, 8)
        rn::ExtractedReflectionProbe t = probe_at(2, {0, 0, 0}, {4, 2, 16}, 1, 1);
        t.probe.box_projection = true;
        t.rotation = rn::quat_from_euler_degrees(0, 90, 0);
        const rn::GpuReflectionProbe gt = gpu_of(t);
        const sc::Vec3 local = rn::probe_local_position({0, 0, 1.5f}, gt);
        JAGE_CHECK(close(local.x, -1.5f, 1e-4f) && close(local.y, 0, 1e-4f) && close(local.z, 0, 1e-4f));
        JAGE_CHECK(close(rn::probe_weight(local, gt), 0.5f, 1e-4f));
        const sc::Vec3 dr = rn::box_projected_direction_rotated({0.1f, 0.1f, 1}, local, gt);
        JAGE_CHECK(close(dr.x, 0.05f, 1e-4f) && close(dr.y, 0.05f, 1e-4f) && close(dr.z, 2, 1e-4f));
        const sc::Vec3 du = rn::box_projected_direction({0.1f, 0.1f, 1}, {0, 0, 1.5f}, gt);
        JAGE_CHECK(close(du.x, 0.65f, 1e-4f) && close(du.y, 0.65f, 1e-4f) && close(du.z, 8, 1e-4f));
        // the blend with rotation measures in the turned frame: (0, 0, 1.5) lies inside (weight 0.5)
        const rn::GpuReflectionProbe one[1] = {gt};
        JAGE_CHECK(close(rn::blend_reflection_probes({0, 0, 1.5f}, one, true).weights[0], 0.5f, 1e-4f));
        JAGE_CHECK(close(rn::blend_reflection_probes({0, 0, 1.5f}, one, false).weights[0], 1, 1e-4f));
    }
    {
        // per renderer: importance, then the smaller box, then the larger share of the bounds
        const rn::GpuReflectionProbe big = gpu_of(probe_at(1, {0, 0, 0}, {10, 10, 10}, 1, 1)), small = gpu_of(probe_at(2, {0, 0, 0}, {4, 4, 4}, 1, 1)), important = gpu_of(probe_at(3, {0, 0, 0}, {20, 20, 20}, 1, 3));
        const rn::GpuReflectionProbe l1[2] = {big, small};
        JAGE_CHECK(rn::renderer_reflection_probe({-1, -1, -1}, {1, 1, 1}, l1, true) == 1);
        const rn::GpuReflectionProbe l2[3] = {big, small, important};
        JAGE_CHECK(rn::renderer_reflection_probe({-1, -1, -1}, {1, 1, 1}, l2, true) == 2);
        const rn::GpuReflectionProbe left = gpu_of(probe_at(1, {-2, 0, 0}, {4, 4, 4}, 1, 1)), right = gpu_of(probe_at(2, {2, 0, 0}, {4, 4, 4}, 1, 1));
        const rn::GpuReflectionProbe l3[2] = {left, right};
        JAGE_CHECK(rn::renderer_reflection_probe({-0.5f, -1, -1}, {1.5f, 1, 1}, l3, true) == 1);  // three quarters in the right box
        JAGE_CHECK(rn::renderer_reflection_probe({20, 20, 20}, {21, 21, 21}, l3, true) == -1);   // in none: the environment
    }
}

JAGE_TEST(probes, baked_strip_downsamples_per_face) {
    // six faces of 100 texels (not a power of two) to 64: every output face keeps its own colour
    const std::uint32_t src = 100;
    auto texel = [&](std::uint32_t x, std::uint32_t, int c) { return c == 3 ? 1.0f : static_cast<float>(x / src) + 0.25f * static_cast<float>(c); };
    const std::vector<float> out = rn::downsample_probe_strip(src, 64, texel);
    JAGE_CHECK(out.size() == 64u * 6 * 64 * 4);
    bool faces_kept = true;
    for (std::uint32_t x = 0; x < 64 * 6; ++x) for (std::uint32_t y : {0u, 31u, 63u}) faces_kept = faces_kept && out[(static_cast<std::size_t>(y) * 64 * 6 + x) * 4] == static_cast<float>(x / 64);
    JAGE_CHECK(faces_kept);
    // a power-of-two face halves by the plain 2 x 2 box: texel (x mod 8) + 10 y; output (5, 1) is face 1 texel (1, 1), source x 2..3, y 2..3
    auto ramp = [](std::uint32_t x, std::uint32_t y, int) { return static_cast<float>(x % 8) + 10.0f * static_cast<float>(y); };
    const std::vector<float> half = rn::downsample_probe_strip(8, 4, ramp);
    JAGE_CHECK(half[0] == 5.5f && half[(1 * 24 + 4 + 1) * 4] == 2.5f + 25.0f);
}

JAGE_TEST(probes, cluster_stride_matches_the_shader) {
    // common.slang's kMaxProbesPerCluster sizes the cluster lists the C++ side allocates and reads
    std::string text;
    const char* lib = std::getenv("JAGE_SHADER_LIBRARY");
    JAGE_CHECK(lib != nullptr && p::read_text(p::join(lib, "renderer/common.slang"), text));
    const std::size_t at = text.find("kMaxProbesPerCluster = ");
    JAGE_CHECK(at != std::string::npos && std::strtoul(text.c_str() + at + 23, nullptr, 10) == rn::kMaxVisibleReflectionProbes);
}

JAGE_TEST(probes, only_new_probes_default_to_a_neutral_background) {
    rn::link_renderer_components();
    const auto* t = sc::find_type("ReflectionProbe");
    JAGE_CHECK(t && t->version == 2);
    if (!t) return;
    const auto load = [&](const jage::core::json::Value& fields) {
        rn::ReflectionProbe result;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(sc::from_json(*t, fields, &result, issues));
        return result.background;
    };
    const auto neutral = [](sc::Color c) { return c.r == 0.125f && c.g == c.r && c.b == c.r && c.a == 0; };
    JAGE_CHECK(neutral(rn::ReflectionProbe{}.background));
    jage::core::json::Value fields{jage::core::json::Object{}};
    const auto old = load(fields);
    JAGE_CHECK(old.r == 0.030713f && old.g == 0.074214f && old.b == 0.191202f && old.a == 0);
    fields.set("$v", 1);
    fields.set("background", jage::core::json::Array{0.25, 0.75, 0.5, 1.0});
    const auto saved = load(fields);
    JAGE_CHECK(saved.r == 0.25f && saved.g == 0.75f && saved.b == 0.5f && saved.a == 1);
    fields.set("$v", 2);
    fields.erase("background");
    JAGE_CHECK(neutral(load(fields)));
}

JAGE_TEST(probes, component_settings_and_the_low_profile) {
    rn::link_renderer_components();
    const sc::Type* t = sc::find_type("ReflectionProbe");
    JAGE_CHECK(t != nullptr && t->is_component && t->fields.size() == 20 && std::ranges::any_of(t->fields, [](const sc::Field& f) { return f.name == "exclude_vegetation"; }));
    const rn::ReflectionProbe d;
    JAGE_CHECK(d.type == rn::ReflectionProbeType::Baked && d.importance == 1 && d.intensity == 1 && !d.box_projection && d.blend_distance == 1 && d.box_size.x == 10 && d.resolution == 128 && d.hdr && d.shadow_distance == 100 && d.clear_flags == rn::ReflectionProbeClearFlags::Skybox && d.near_clip == 0.3f && d.far_clip == 1000 && d.culling_mask == 0xFFFFFFFFu);
    rn::ReflectionProbe rt;
    rt.type = rn::ReflectionProbeType::Realtime;
    rt.time_slicing = rn::ReflectionProbeTimeSlicing::IndividualFaces;
    const jage::core::json::Value v = sc::to_json(*t, &rt);
    JAGE_CHECK(v.find("type")->as_string() == "Realtime" && v.find("time_slicing")->as_string() == "IndividualFaces" && v.find("refresh_mode")->as_string() == "EveryFrame");
    rn::ReflectionProbe back;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::from_json(*t, v, &back, issues) && back.type == rn::ReflectionProbeType::Realtime && back.time_slicing == rn::ReflectionProbeTimeSlicing::IndividualFaces);
    // Settings round trip from their defaults.
    const rn::RenderSettings def;
    JAGE_CHECK(!def.reflection_probe_blending && !def.reflection_probe_box_projection && def.reflection_probe_rotation && def.max_reflection_probes == 64 && !def.reflection_probe_atlas_rgba16f && def.reflection_probe_every_frame);
    rn::RenderSettings s;
    s.reflection_probe_blending = true; s.reflection_probe_atlas_rgba16f = true; s.max_reflection_probes = 12;
    rn::RenderSettings r;
    std::vector<std::string> unknown;
    rn::render_settings_from_json(rn::render_settings_to_json(s), r, unknown);
    JAGE_CHECK(unknown.empty() && r.reflection_probe_blending && r.reflection_probe_atlas_rgba16f && r.max_reflection_probes == 12);
    // the low tier: eight probes, 64-texel faces, a 1024 atlas in RG11B10, no EveryFrame; the project's and the profile's keys win over its preset
    jage::core::json::Value project, profile;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "renderer": { "reflection_probe_blending": true, "max_reflection_probes": 32 } })", project, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "renderer": { "reflection_probe_max_resolution": 32 } })", profile, perr));
    rn::RenderSettings sw;
    unknown.clear();
    rn::render_settings_from_json(rn::project_renderer_json(project, &profile, "low"), sw, unknown);
    JAGE_CHECK(unknown.empty() && sw.reflection_probe_blending && sw.max_reflection_probes == 32 && sw.reflection_probe_max_resolution == 32 && sw.reflection_probe_atlas_max == 1024 && !sw.reflection_probe_atlas_rgba16f && !sw.reflection_probe_every_frame);
    rn::RenderSettings desk;
    rn::render_settings_from_json(rn::project_renderer_json(project, nullptr, "desktop"), desk, unknown);
    JAGE_CHECK(desk.max_reflection_probes == 32 && desk.reflection_probe_every_frame && desk.reflection_probe_atlas_max == 0);
    const jage::core::json::Value desktop = rn::renderer_profile_defaults("desktop");
    JAGE_CHECK(desktop.find("anisotropic_filtering") != nullptr && desktop.find("max_reflection_probes") == nullptr);
    std::string error;
    // the OpenEXR encoder: half floats, read back exactly, byte-identical twice
    jage::assets::Image img;
    img.width = 3; img.height = 2; img.format = jage::assets::PixelFormat::RGBA32F; img.srgb = false;
    const float px[24] = {0, 0.5f, 1, 1, 2, 4, 1000, 1, 0.1f, 0.2f, 0.3f, 0.25f, 65504, 0, 0, 1, 1e-5f, 3, 7, 1, 0.75f, 0.125f, 6, 0};
    img.pixels.resize(sizeof px);
    std::memcpy(img.pixels.data(), px, sizeof px);
    const std::vector<std::uint8_t> exr = jage::assets::encode_exr(img);
    JAGE_CHECK(exr == jage::assets::encode_exr(img));
    jage::assets::Image dec;
    JAGE_CHECK(jage::assets::decode_image(exr, dec, error) && dec.width == 3 && dec.height == 2 && dec.format == jage::assets::PixelFormat::RGBA32F);
    for (int i = 0; i < 24; ++i) {
        float got;
        std::memcpy(&got, dec.pixels.data() + static_cast<std::size_t>(i) * 4, 4);
        JAGE_CHECK(got == half_value(jage::assets::half_from_float(px[i])));
    }
    JAGE_CHECK(jage::assets::half_from_float(1.0f) == 0x3C00 && jage::assets::half_from_float(65504.0f) == 0x7BFF && jage::assets::half_from_float(0.1f) == 0x2E66 && jage::assets::half_from_float(1e9f) == 0x7C00);
}

namespace {
// a perspective camera 10 above the origin looking straight down (screen right +x, screen up -z)
constexpr std::uint32_t kSize = 64;
constexpr float kHeight = 10, kFov = 60;
sc::Vec3 ground_point(std::uint32_t px, std::uint32_t py) {
    const float t = std::tan(kFov * 3.14159265f / 360);
    const float nx = (static_cast<float>(px) + 0.5f) / static_cast<float>(kSize) * 2 - 1, ny = 1 - (static_cast<float>(py) + 0.5f) / static_cast<float>(kSize) * 2;
    return {kHeight * nx * t, 0, -kHeight * ny * t};
}
struct ProbeScene {
    jage::ecs::World world;
    rn::TestScene ts;
    Entity camera, plane, env;
};
// a Lit ground plane (smoothness 1) from above, an Environment without a skybox (reflects the blue clear colour)
bool make_scene(rn::Renderer& renderer, ProbeScene& s, std::string& error) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    if (renderer.meshes().find("test/plane") == 0) {
        jage::ecs::World meshes_only;  // the test scene's meshes; its entities stay out
        if (!rn::build_test_scene(renderer, meshes_only, s.ts, error)) return false;
    }
    rn::GpuMaterial m;
    m.smoothness = 1;
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.5f;
    const std::uint32_t mat = renderer.materials().add("probe-test/mirror", m, "Lit", false, false);
    const TypeId mt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    s.plane = s.world.create(mt);
    rn::MeshRenderer* mr = s.world.get<rn::MeshRenderer>(s.plane);
    mr->mesh.id = 4001; mr->material.id = 4002;
    renderer.bind_mesh(4001, renderer.meshes().find("test/plane"));
    renderer.bind_material(4002, mat);
    const TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    s.camera = s.world.create(ct);
    s.world.get<jage::scene::Transform>(s.camera)->position = {0, kHeight, 0};
    s.world.get<jage::scene::Transform>(s.camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Camera* cam = s.world.get<rn::Camera>(s.camera);
    cam->fov = kFov; cam->msaa = 1; cam->clear_color = {0, 0, 1, 1}; cam->near_plane = 0.5f; cam->far_plane = 50;
    const TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
    s.env = s.world.create(et);
    s.world.advance_tick();
    return true;
}
Entity add_probe(jage::ecs::World& w, sc::Vec3 pos, rn::ReflectionProbe probe, sc::Quat rot = {}) {
    const TypeId pt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
    const Entity e = w.create(pt);
    w.get<jage::scene::Transform>(e)->position = pos;
    w.get<jage::scene::Transform>(e)->rotation = rot;
    *w.get<rn::ReflectionProbe>(e) = probe;
    w.advance_tick();
    return e;
}
// a cube texture with one colour per face (face order +X, -X, +Y, -Y, +Z, -Z), 4 texels a side
std::uint64_t add_cubemap(rn::Renderer& renderer, std::uint64_t id, const float colors[6][3]) {
    std::array<jage::assets::Image, 6> faces;
    for (int f = 0; f < 6; ++f) {
        faces[static_cast<std::size_t>(f)].width = faces[static_cast<std::size_t>(f)].height = 4;
        faces[static_cast<std::size_t>(f)].format = jage::assets::PixelFormat::RGBA32F;
        faces[static_cast<std::size_t>(f)].srgb = false;
        faces[static_cast<std::size_t>(f)].pixels.resize(16 * 16);
        for (int t = 0; t < 16; ++t) { const float c[4] = {colors[f][0], colors[f][1], colors[f][2], 1}; std::memcpy(faces[static_cast<std::size_t>(f)].pixels.data() + t * 16, c, 16); }
    }
    const std::string key = "probe-test/cube-" + std::to_string(id);
    (void)renderer.textures().add_cube(key, faces);
    renderer.bind_reflection_cubemap(id, key);
    return id;
}
std::array<float, 3> pixel(const std::vector<std::uint8_t>& img, std::uint32_t x, std::uint32_t y) {
    const std::size_t o = (static_cast<std::size_t>(y) * kSize + x) * 4;
    return {srgb8_to_linear(img[o]), srgb8_to_linear(img[o + 1]), srgb8_to_linear(img[o + 2])};
}
rn::RenderSettings probe_settings() {
    rn::RenderSettings s;
    s.width = s.height = kSize;
    s.msaa = 1;
    s.shadows = false;
    s.debug_view = 10;  // the glossy environment reflection
    return s;
}
}  // namespace

// one probe of two moves: only the records its old or new box reaches pick their probe again, and every record names the probe the CPU picks
JAGE_TEST(probegpu, a_moved_probe_picks_again_only_for_the_records_it_reaches) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    ProbeScene s;
    JAGE_CHECK(make_scene(renderer, s, error));
    renderer.bind_mesh(4003, renderer.meshes().find("test/cube"));
    const TypeId mt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    for (int x = 0; x < 40; ++x) for (int z = 0; z < 40; ++z) {
        const Entity e = s.world.create(mt);
        s.world.get<jage::scene::Transform>(e)->position = {static_cast<float>(x) * 0.5f - 10, 0.1f, static_cast<float>(z) * 0.5f - 10};
        s.world.get<jage::scene::Transform>(e)->scale = {0.1f, 0.1f, 0.1f};
        rn::MeshRenderer* mr = s.world.get<rn::MeshRenderer>(e);
        mr->mesh.id = 4003; mr->material.id = 4002;
    }
    s.world.advance_tick();
    const float red[6][3] = {{1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}}, green[6][3] = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
    rn::ReflectionProbe pa;
    pa.type = rn::ReflectionProbeType::Custom;
    pa.custom_cubemap.id = add_cubemap(renderer, 801, red);
    pa.box_size = {2, 2, 2};
    rn::ReflectionProbe pb = pa;
    pb.custom_cubemap.id = add_cubemap(renderer, 802, green);
    pb.box_size = {6, 2, 6};
    const Entity a = add_probe(s.world, {-6, 0, -6}, pa);
    (void)add_probe(s.world, {4, 0, 4}, pb);
    // a probe turned 45 degrees; below, a wall its turned box reaches only after a move, beyond its half diagonal
    const Entity c = add_probe(s.world, {-4, 0, 0}, pa, rn::quat_from_euler_degrees(0, 45, 0));
    rn::RenderSettings settings = probe_settings();
    settings.reflection_probe_blending = false;
    settings.debug_view = 0;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.render_to_image(s.world, settings, img, error));
    s.world.get<jage::scene::Transform>(a)->position = {-5, 0, -6};
    s.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    const std::uint32_t built = renderer.stats().store_built, records = renderer.stats().store_records;
    {
        rn::ProbeAtlasReadback before;
        JAGE_CHECK(renderer.read_probe_atlas(before));
        float reach = 0;
        for (const rn::GpuReflectionProbe& p : before.records) {
            const float hx = (p.box_max[0] - p.box_min[0]) * 0.5f, hy = (p.box_max[1] - p.box_min[1]) * 0.5f, hz = (p.box_max[2] - p.box_min[2]) * 0.5f;
            if (std::fabs(p.box_min[0] + hx + 4) < 0.5f && std::fabs(p.box_min[2] + hz) < 0.5f) reach = std::sqrt(hx * hx + hy * hy + hz * hz);
        }
        JAGE_CHECK(reach > 0);
        const Entity wall = s.world.create(mt);
        s.world.get<jage::scene::Transform>(wall)->position = {reach + 0.1f, 0.1f, 0};
        s.world.get<jage::scene::Transform>(wall)->scale = {0.1f, 0.2f, 2 * reach + 3};
        rn::MeshRenderer* mr = s.world.get<rn::MeshRenderer>(wall);
        mr->mesh.id = 4003; mr->material.id = 4002;
        s.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    }
    s.world.get<jage::scene::Transform>(c)->position = {0, 0, 0};
    s.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    rn::ProbeAtlasReadback atlas;
    JAGE_CHECK(renderer.read_probe_atlas(atlas) && atlas.records.size() == 3);
    // every record of the store, drawn or not, names the probe the CPU picks
    std::size_t stored = 0, stored_wrong = 0, wall_probe = 0;
    for (const rn::GpuInstance& gi : renderer.instances()) {
        if (gi.world[15] == 0) continue;
        const int want = rn::renderer_reflection_probe({gi.bounds_min[0], gi.bounds_min[1], gi.bounds_min[2]}, {gi.bounds_max[0], gi.bounds_max[1], gi.bounds_max[2]}, atlas.records, settings.reflection_probe_rotation);
        ++stored;
        if (static_cast<int>(gi.flags >> 8) - 1 != want) ++stored_wrong;
        if (gi.world[0] < 0.11f && gi.world[10] > 3 && want >= 0) ++wall_probe;
    }
    std::printf("    the turned probe moved: %zu stored records checked, %zu name another probe, the wall picks a probe: %zu\n", stored, stored_wrong, wall_probe);
    JAGE_CHECK(stored > 1600 && stored_wrong == 0 && wall_probe == 1 && settings.reflection_probe_rotation);
    std::size_t checked = 0, wrong = 0, in_box = 0;
    for (const rn::Bucket& b : renderer.buckets())
        for (std::uint32_t k = 0; k < b.instance_count; ++k) {
            const rn::GpuInstance gi = renderer.drawn_record(b, k);
            const int want = rn::renderer_reflection_probe({gi.bounds_min[0], gi.bounds_min[1], gi.bounds_min[2]}, {gi.bounds_max[0], gi.bounds_max[1], gi.bounds_max[2]}, atlas.records, settings.reflection_probe_rotation);
            ++checked;
            if (want >= 0) ++in_box;
            if (static_cast<int>(gi.flags >> 8) - 1 != want) ++wrong;
        }
    std::printf("    a probe moved: %u of %u records picked again; %zu drawn records checked (%zu in a box), %zu name another probe\n", built, records, checked, in_box, wrong);
    JAGE_CHECK(checked > 400 && in_box > 20 && wrong == 0 && built * 10 < records);
}

JAGE_TEST(probegpu, a_rejected_atlas_growth_keeps_the_old_probe_and_fills_the_new_one) {
    auto dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings settings = probe_settings();
    settings.reflection_probe_blending = true;
    std::vector<std::uint8_t> reference;
    for (bool reject : {false, true}) {
        rn::Renderer renderer(*dev);
        std::string error;
        if (!renderer.init(error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
        ProbeScene s;
        JAGE_CHECK(make_scene(renderer, s, error));
        const float red[6][3] = {{1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}};
        const float green[6][3] = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
        rn::ReflectionProbe probe;
        probe.type = rn::ReflectionProbeType::Custom;
        probe.box_size = {6, 4, 6};
        probe.custom_cubemap.id = add_cubemap(renderer, 801, red);
        const auto second = add_cubemap(renderer, 802, green);
        add_probe(s.world, {-2, 0, 0}, probe);
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.stats().probe_blits == 7);
        probe.custom_cubemap.id = second;
        add_probe(s.world, {2, 0, 0}, probe);
        if (reject) {
            rn::test::cache_frame(renderer, s.world, settings, true);
            JAGE_CHECK(renderer.stats().probe_atlas_grew && renderer.stats().probe_blits == 7 && renderer.probe_atlas_frame().old_width > 1);
        }
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        if (!reject) {
            JAGE_CHECK(renderer.stats().probe_atlas_grew && renderer.stats().probe_blits == 7);
            JAGE_CHECK(img.size() == kSize * kSize * 4 && pixel(img, 20, 32)[0] > 0.95f && pixel(img, 44, 32)[1] > 0.95f);
            reference = std::move(img);
            continue;
        }
        const auto& frame = renderer.probe_atlas_frame();
        std::printf("    after rejected growth: %ux%u to %ux%u, grew %d, %u blits, %zu bytes, equal %d\n", frame.old_width, frame.old_height,
                    frame.width, frame.height, int(frame.grew), renderer.stats().probe_blits, img.size(), int(img == reference));
        JAGE_CHECK(frame.grew && frame.old_width > 1 && renderer.stats().probe_blits == 7 && img == reference);
        rn::test::cache_frame(renderer, s.world, settings, false);
    }
    jage::jobs::stop();
}

JAGE_TEST(probegpu, the_last_probe_and_the_sky_stop_at_the_same_coverage_as_the_cpu) {
    auto dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    ProbeScene s;
    JAGE_CHECK(make_scene(renderer, s, error));
    const float red[6][3] = {{1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}};
    const float green[6][3] = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
    rn::ReflectionProbe box;
    box.type = rn::ReflectionProbeType::Custom;
    box.custom_cubemap.id = add_cubemap(renderer, 801, red);
    box.importance = 2;
    box.blend_distance = 1;
    const auto first = add_probe(s.world, {}, box);
    box.custom_cubemap.id = add_cubemap(renderer, 802, green);
    box.importance = 1;
    box.box_size = {6, 4, 6};
    add_probe(s.world, {3, 0, 0}, box);
    auto settings = probe_settings();
    settings.reflection_probe_blending = true;
    for (const float coverage : {509.0f / 512, 510.0f / 512}) {
        // At ground height the red weight is the box's half height. Only the right pixel sees green.
        s.world.get<rn::ReflectionProbe>(first)->box_size = {12, 2 * coverage, 12};
        std::vector<std::uint8_t> image;
        rn::ProbeAtlasReadback atlas;
        if (!renderer.render_to_image(s.world, settings, image, error) || !renderer.read_probe_atlas(atlas) || atlas.records.size() != 2) {
            JAGE_CHECK(false);
            break;
        }
        for (const std::uint32_t x : {24u, 40u}) {
            const auto weights = rn::blend_reflection_probes(ground_point(x, 32), atlas.records, true);
            const auto rgb = pixel(image, x, 32);
            const float rest = coverage < 255.0f / 256 ? 1 - coverage : 0;
            std::printf("    cover %.8f x %u: CPU green %.6f sky %.6f, shader green %.6f sky %.6f\n",
                        double(coverage), x, double(weights.weights[1]), double(weights.environment), double(rgb[1]), double(rgb[2]));
            JAGE_CHECK(weights.weights[0] == coverage && weights.weights[1] == (x == 40 ? rest : 0) && weights.environment == (x == 24 ? rest : 0));
            JAGE_CHECK(rgb[0] > 0.98f && close(rgb[1], weights.weights[1], 0.001f) && close(rgb[2], weights.environment, 0.001f));
        }
    }
    jage::jobs::stop();
}

// two uniform Custom probes (red, green) over a blue environment: the debug view matches the CPU blend
JAGE_TEST(probegpu, blend_weights_per_renderer_choice_and_clusters) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    ProbeScene s;
    JAGE_CHECK(make_scene(renderer, s, error));
    const float red[6][3] = {{1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}}, green[6][3] = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
    rn::ReflectionProbe pa;
    pa.type = rn::ReflectionProbeType::Custom;
    pa.custom_cubemap.id = add_cubemap(renderer, 801, red);
    pa.box_size = {6, 4, 6};
    pa.blend_distance = 1;
    rn::ReflectionProbe pb = pa;
    pb.custom_cubemap.id = add_cubemap(renderer, 802, green);
    pb.blend_distance = 2;
    const Entity a = add_probe(s.world, {-2, 0, 0}, pa);
    const Entity b = add_probe(s.world, {2, 0, 0}, pb);
    rn::RenderSettings settings = probe_settings();
    settings.reflection_probe_blending = true;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    JAGE_CHECK(renderer.stats().reflection_probes == 2 && renderer.stats().probe_blits == 14 && renderer.stats().probe_atlas_grew);
    rn::ProbeAtlasReadback atlas;
    JAGE_CHECK(renderer.read_probe_atlas(atlas) && atlas.records.size() == 2 && atlas.ids.size() == 2 && atlas.ids[0] == a.id() && atlas.ids[1] == b.id());
    JAGE_CHECK(atlas.format == (dev->supports_format(jage::rhi::Format::RG11B10Float, jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::Sampled) ? jage::rhi::Format::RG11B10Float : jage::rhi::Format::RGBA16Float));
    std::size_t checked = 0, wrong = 0;
    for (std::uint32_t y = 2; y < kSize; y += 4)
        for (std::uint32_t x = 2; x < kSize; x += 4) {
            const sc::Vec3 g = ground_point(x, y);
            const rn::ProbeBlend w = rn::blend_reflection_probes(g, atlas.records, true);
            const std::array<float, 3> want{w.weights[0], w.weights[1], w.environment};
            const std::array<float, 3> got = pixel(img, x, y);
            ++checked;
            bool ok = true;
            for (int c = 0; c < 3; ++c) ok = ok && std::fabs(got[static_cast<std::size_t>(c)] - want[static_cast<std::size_t>(c)]) < 0.02f;
            if (!ok && wrong < 4) std::printf("    (%.2f, %.2f): %.3f %.3f %.3f, expected %.3f %.3f %.3f\n", double(g.x), double(g.z), double(got[0]), double(got[1]), double(got[2]), double(want[0]), double(want[1]), double(want[2]));
            if (!ok) ++wrong;
        }
    JAGE_CHECK(checked == 256 && wrong == 0);
    // the cluster lists: both probes somewhere, in record order, none beyond the boxes' reach
    std::vector<std::uint32_t> clusters;
    JAGE_CHECK(renderer.read_cluster_probes(clusters));
    std::size_t with_both = 0, with_none = 0, total = clusters.size() / (rn::kMaxVisibleReflectionProbes + 1);
    for (std::size_t c = 0; c < total; ++c) {
        const std::uint32_t n = clusters[c * (rn::kMaxVisibleReflectionProbes + 1)];
        JAGE_CHECK(n <= 2);
        if (n == 2) { ++with_both; JAGE_CHECK(clusters[c * (rn::kMaxVisibleReflectionProbes + 1) + 1] == 0 && clusters[c * (rn::kMaxVisibleReflectionProbes + 1) + 2] == 1); }
        if (n == 0) ++with_none;
    }
    JAGE_CHECK(total == 16 * 9 * 24 && with_both > 0 && with_none > total / 2);
    // B more important: first in the list, its weight before A's
    s.world.get<rn::ReflectionProbe>(b)->importance = 2;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.read_probe_atlas(atlas) && atlas.ids[0] == b.id());
    {
        const sc::Vec3 g = ground_point(30, 32);  // the overlap near x 0
        const rn::ProbeBlend w = rn::blend_reflection_probes(g, atlas.records, true);
        const std::array<float, 3> got = pixel(img, 30, 32);
        JAGE_CHECK(std::fabs(got[1] - w.weights[0]) < 0.02f && std::fabs(got[0] - w.weights[1]) < 0.02f);
    }
    // blending off: the plane takes B (importance 2) everywhere, unweighted
    settings.reflection_probe_blending = false;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    for (const std::uint32_t q : {2u, 31u, 61u}) { const std::array<float, 3> c = pixel(img, q, q); JAGE_CHECK(c[1] > 0.98f && c[0] < 0.02f && c[2] < 0.02f); }
    // equal importance and boxes: the plane's bounds overlap both equally (no height), the first record wins
    s.world.get<rn::ReflectionProbe>(b)->importance = 1;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    { const std::array<float, 3> c = pixel(img, 61, 61); JAGE_CHECK(c[0] > 0.98f && c[1] < 0.02f); }
    // the plane outside every box: the environment
    s.world.get<jage::scene::Transform>(a)->position = {-40, 0, 0};
    s.world.get<jage::scene::Transform>(b)->position = {40, 0, 0};
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    { const std::array<float, 3> c = pixel(img, 32, 32); JAGE_CHECK(c[2] > 0.98f && c[0] < 0.02f && c[1] < 0.02f && renderer.stats().reflection_probes == 0); }
    // intensity 2 re-uploads the probe; RGBA16F on request
    s.world.get<jage::scene::Transform>(a)->position = {-2, 0, 0};
    s.world.get<rn::ReflectionProbe>(a)->intensity = 2;
    settings.reflection_probe_atlas_rgba16f = true;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.probe_atlas_format() == jage::rhi::Format::RGBA16Float && renderer.read_probe_atlas(atlas));
    {
        const rn::GpuReflectionProbe& rec = atlas.records[0];
        const auto ix = static_cast<std::size_t>((0.5f * rec.mip_scale_offset[0][0] + rec.mip_scale_offset[0][2]) * static_cast<float>(atlas.width));
        const auto iy = static_cast<std::size_t>((0.5f * rec.mip_scale_offset[0][1] + rec.mip_scale_offset[0][3]) * static_cast<float>(atlas.height));
        const std::size_t o = (iy * atlas.width + ix) * 3;
        JAGE_CHECK(atlas.ids[0] == a.id() && close(atlas.rgb[o], 2, 0.01f) && close(atlas.rgb[o + 1], 0, 0.01f));
    }
    jage::jobs::stop();
}

// a Custom probe with one colour per cube face: the face each reflection reaches matches the CPU's box projection
JAGE_TEST(probegpu, box_projection_with_and_without_rotation) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    ProbeScene s;
    JAGE_CHECK(make_scene(renderer, s, error));
    const float colors[6][3] = {{1, 0, 0}, {0, 1, 1}, {0, 1, 0}, {1, 0, 1}, {0, 0, 1}, {1, 1, 0}};
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Custom;
    pr.custom_cubemap.id = add_cubemap(renderer, 811, colors);
    pr.box_size = {12, 2, 12};
    pr.box_offset = {-3, 0, 0};
    pr.box_projection = true;
    const Entity e = add_probe(s.world, {3, 0, 0}, pr);
    // the face colour a JAGE direction reads: sample the cube with z flipped
    auto face_color = [&](sc::Vec3 d, bool& ambiguous) {
        const float a[3] = {std::fabs(d.x), std::fabs(d.y), std::fabs(d.z)};
        int axis = a[0] >= a[1] && a[0] >= a[2] ? 0 : (a[1] >= a[2] ? 1 : 2);
        float second = 0;
        for (int k = 0; k < 3; ++k) if (k != axis) second = std::max(second, a[k]);
        ambiguous = second > 0.7f * a[axis];
        const float v = axis == 0 ? d.x : axis == 1 ? d.y : -d.z;
        const int f = axis * 2 + (v >= 0 ? 0 : 1);
        return std::array<float, 3>{colors[f][0], colors[f][1], colors[f][2]};
    };
    for (int pass = 0; pass < 3; ++pass) {
        rn::RenderSettings settings = probe_settings();
        settings.reflection_probe_box_projection = true;
        settings.reflection_probe_rotation = pass != 0;
        settings.reflection_probe_blending = pass == 2;
        if (pass >= 1) s.world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(0, 30, 0);
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        rn::ProbeAtlasReadback atlas;
        JAGE_CHECK(renderer.read_probe_atlas(atlas) && atlas.records.size() == 1);
        const rn::GpuReflectionProbe& rec = atlas.records[0];
        std::size_t matched = 0, wrong = 0;
        for (std::uint32_t y = 1; y < kSize; y += 2)
            for (std::uint32_t x = 1; x < kSize; x += 2) {
                const sc::Vec3 g = ground_point(x, y);
                const sc::Vec3 v = rn::normalize({0 - g.x, kHeight - g.y, 0 - g.z});
                const sc::Vec3 r{-v.x, v.y, -v.z};  // reflect(-v, (0, 1, 0))
                const sc::Vec3 local = settings.reflection_probe_rotation ? rn::probe_local_position(g, rec) : g;
                if (pass == 2 && rn::probe_weight(local, rec) < 1.0f) continue;  // blending: only where the probe takes everything
                const sc::Vec3 d = settings.reflection_probe_rotation ? rn::box_projected_direction_rotated(r, local, rec) : rn::box_projected_direction(r, g, rec);
                bool ambiguous = false;
                const std::array<float, 3> want = face_color(d, ambiguous);
                if (ambiguous) continue;
                const std::array<float, 3> got = pixel(img, x, y);
                bool ok = true;
                for (int c = 0; c < 3; ++c) ok = ok && std::fabs(got[static_cast<std::size_t>(c)] - want[static_cast<std::size_t>(c)]) < 0.1f;
                if (ok) ++matched;
                else { if (wrong < 4) std::printf("    pass %d (%.2f, %.2f) dir %.2f %.2f %.2f: %.2f %.2f %.2f, expected %.0f %.0f %.0f\n", pass, double(g.x), double(g.z), double(d.x), double(d.y), double(d.z), double(got[0]), double(got[1]), double(got[2]), double(want[0]), double(want[1]), double(want[2])); ++wrong; }
            }
        std::printf("    pass %d: %zu pixels match the predicted face\n", pass, matched);
        JAGE_CHECK(matched > 100 && wrong == 0);
    }
    jage::jobs::stop();
}

namespace {
// a realtime probe at (0, 1, 0) with a red unlit cube at (3, 1, 0) and the default sky
struct RealtimeScene { jage::ecs::World world; rn::TestScene ts; Entity probe, cube, camera; };
bool make_realtime(rn::Renderer& renderer, RealtimeScene& s, rn::ReflectionProbe probe, std::string& error) {
    {
        jage::ecs::World meshes_only;
        if (!rn::build_test_scene(renderer, meshes_only, s.ts, error)) return false;
    }
    rn::GpuMaterial m;
    m.base_color[0] = 1; m.base_color[1] = 0; m.base_color[2] = 0;
    m.flags = rn::kUnlit;
    const std::uint32_t mat = renderer.materials().add("probe-test/red", m, "Unlit", false, false);
    const TypeId mt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    s.cube = s.world.create(mt);
    s.world.get<jage::scene::Transform>(s.cube)->position = {3, 1, 0};
    s.world.get<jage::scene::Transform>(s.cube)->scale = {2, 2, 2};
    rn::MeshRenderer* mr = s.world.get<rn::MeshRenderer>(s.cube);
    mr->mesh.id = 4101; mr->material.id = 4102;
    renderer.bind_mesh(4101, s.ts.mesh_cube);
    renderer.bind_material(4102, mat);
    const TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const Entity cam = s.world.create(ct);
    s.world.get<jage::scene::Transform>(cam)->position = {0, 1, 6};
    s.world.get<rn::Camera>(cam)->msaa = 1;
    s.camera = cam;
    s.probe = add_probe(s.world, {0, 1, 0}, probe);
    return true;
}
using rn::test::chain_texel;
}  // namespace

JAGE_TEST(probegpu, moonlit_room_survives_capture_bake_and_atlas) {
    auto dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    ProbeScene s;
    JAGE_CHECK(make_scene(renderer, s, error));
    auto& cam = *s.world.get<rn::Camera>(s.camera);
    cam.exposure_mode = rn::ExposureMode::Fixed;
    cam.ev100 = -5;
    cam.layers = 1;
    cam.clear_color = {0, 0, 0, 1};
    rn::GpuMaterial mirror;
    mirror.metallic = mirror.smoothness = 1;
    mirror.base_color[0] = mirror.base_color[1] = mirror.base_color[2] = 1;
    renderer.bind_material(4002, renderer.materials().add("probe-test/silver", mirror, "Lit", false, false));
    constexpr float radiance = 0.01f / static_cast<float>(rn::kReferenceLuminance);
    const TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    renderer.bind_mesh(4200, s.ts.mesh_cube);
    const auto panel = [&](std::uint64_t id, sc::Vec3 pos, sc::Vec3 size, float light) {
        rn::GpuMaterial m;
        m.flags = rn::kUnlit;
        m.base_color[0] = m.base_color[1] = m.base_color[2] = radiance * light;
        renderer.bind_material(id, renderer.materials().add("probe-test/panel" + std::to_string(id), m, "Unlit", false, true));
        const auto e = s.world.create(types);
        auto& transform = *s.world.get<jage::scene::Transform>(e);
        transform.position = pos;
        transform.scale = size;
        auto& mr = *s.world.get<rn::MeshRenderer>(e);
        mr.mesh.id = 4200;
        mr.material.id = id;
        mr.layers = 2;
    };
    panel(4201, {0, 1, 0}, {12, 12, 12}, 1);
    panel(4202, {-1.6f, 5, 0}, {0.4f, 0.2f, 8}, 0.25f);
    panel(4203, {1.6f, 5, 0}, {0.4f, 0.2f, 8}, 0.5f);
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 64;
    pr.culling_mask = 2;
    pr.box_size = {24, 24, 24};
    const auto e = add_probe(s.world, {0, 1, 0}, pr);
    rn::RenderSettings settings = probe_settings();
    settings.debug_view = 0;
    settings.post = false;
    settings.width = settings.height = 256;
    settings.reflection_probe_blending = true;
    jage::assets::Image strip;
    JAGE_CHECK(renderer.capture_reflection_probe(s.world, settings, e.id(), strip, error));
    // A bright texel outside the mirror's view must not erase the dim walls.
    const float candle = 0.02f;
    std::memcpy(strip.pixels.data(), &candle, sizeof candle);
    renderer.bind_reflection_probe_faces(4204, strip);
    std::vector<std::uint8_t> img;
    for (bool baked : {true, false}) {
        pr.type = baked ? rn::ReflectionProbeType::Baked : rn::ReflectionProbeType::Realtime;
        pr.baked_texture.id = baked ? 4204u : 0u;
        *s.world.get<rn::ReflectionProbe>(e) = pr;
        s.world.advance_tick();
        settings.reflection_probe_atlas_rgba16f = !baked;
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        const float measured = srgb8_to_linear(img[(128 * 256 + 128) * 4]) / renderer.frame_pre_exposure();
        std::printf("    baked %d: reflected %.7f cd/m2 at scale %.1f\n", baked, double(measured) * rn::kReferenceLuminance, double(renderer.frame_pre_exposure()));
        JAGE_CHECK(std::fabs(measured - radiance) < 0.1f * radiance);
    }
    for (int ev : {6, 5}) {
        s.world.get<rn::Camera>(s.camera)->ev100 = static_cast<float>(ev);
        s.world.advance_tick();
        const auto request = renderer.render_reflection_probe(e.id());
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.reflection_probe_finished(request));
        rn::ReflectionProbeReadback result;
        JAGE_CHECK(renderer.read_reflection_probe(e.id(), result) && result.inverse_scale == std::ldexp(1.0f, ev - 15));
    }
    s.world.destroy(e);
    s.world.advance_tick();
    auto& automatic = *s.world.get<rn::Camera>(s.camera);
    automatic.exposure_mode = rn::ExposureMode::Auto;
    automatic.ev100 = rn::Camera{}.ev100;
    settings.reflection_probe_atlas_rgba16f = false;
    for (auto mode : {rn::ReflectionProbeRefreshMode::OnAwake, rn::ReflectionProbeRefreshMode::EveryFrame}) {
        renderer.reset_exposure();
        pr.refresh_mode = mode;
        const auto id = add_probe(s.world, {0, 1, 0}, pr);
        for (std::uint32_t frame = 0; frame < dev->frames_in_flight() + 4; ++frame) {
            settings.time_seconds += 1.0 / 30.0;
            JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        }
        const float measured = srgb8_to_linear(img[(128 * 256 + 128) * 4]) / renderer.frame_pre_exposure();
        std::printf("    Auto %s: EV %.2f reflected %.7f cd/m2\n",
                    mode == rn::ReflectionProbeRefreshMode::OnAwake ? "OnAwake" : "EveryFrame",
                    double(renderer.stats().exposure_ev100), double(measured) * rn::kReferenceLuminance);
        JAGE_CHECK(renderer.stats().exposure_auto && renderer.frame_pre_exposure() > 1024);
        rn::ReflectionProbeReadback result;
        JAGE_CHECK(renderer.read_reflection_probe(id.id(), result));
        if (mode == rn::ReflectionProbeRefreshMode::OnAwake) JAGE_CHECK(result.update_count == 2);
        else JAGE_CHECK(result.update_count == dev->frames_in_flight() + 4);
        JAGE_CHECK(std::fabs(measured - radiance) < 0.1f * radiance);
        s.world.destroy(id);
        s.world.advance_tick();
    }
    jage::jobs::stop();
}

JAGE_TEST(probegpu, a_sliced_capture_limits_filter_work_and_publishes_the_whole_chain_on_time) {
    auto dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 128;
    pr.box_size = {20, 20, 20};
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.reflection_probe_blending = true;
    std::vector<std::uint8_t> image;
    const auto first = renderer.render_reflection_probe(s.probe.id());
    JAGE_CHECK(renderer.render_to_image(s.world, settings, image, error));
    JAGE_CHECK(renderer.reflection_probe_finished(first));
    rn::ReflectionProbeReadback reference;
    JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), reference) && reference.has_content && reference.layout.face_size == 128);
    constexpr std::uint64_t total = 256 * 256 + 128 * 128 + 64 * 64 + 32 * 32 + 16 * 16 + 8 * 8;
    JAGE_CHECK(renderer.stats().probe_filter_texels == total);
    for (const auto slicing : {rn::ReflectionProbeTimeSlicing::IndividualFaces, rn::ReflectionProbeTimeSlicing::AllFacesAtOnce}) {
        s.world.get<rn::ReflectionProbe>(s.probe)->time_slicing = slicing;
        s.world.advance_tick();
        const auto id = renderer.render_reflection_probe(s.probe.id());
        const int faces = slicing == rn::ReflectionProbeTimeSlicing::IndividualFaces ? 6 : 1;
        std::uint64_t peak = 0, sum = 0, with_source = 0;
        for (int f = 0; f < faces + 8; ++f) {
            JAGE_CHECK(renderer.render_to_image(s.world, settings, image, error));
            const auto texels = renderer.stats().probe_filter_texels;
            if (f == faces) with_source = texels;
            peak = std::max(peak, texels);
            sum += texels;
            JAGE_CHECK(renderer.reflection_probe_finished(id) == (f == faces + 7));
        }
        rn::ReflectionProbeReadback result;
        JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), result));
        std::printf("    %d frames: rough texels with source %llu, peak %llu, total %llu, equal chain %d\n", faces + 8,
                    static_cast<unsigned long long>(with_source), static_cast<unsigned long long>(peak), static_cast<unsigned long long>(sum), result.chain == reference.chain);
        JAGE_CHECK(with_source == 0 && peak <= 128 * 128 && sum == total);
        JAGE_CHECK(result.update_count == reference.update_count + 1 && result.chain == reference.chain);
        reference = std::move(result);
    }
    jage::jobs::stop();
}

// realtime capture: byte-identical captures, baked parity, frame counts; the low profile turns EveryFrame into OnAwake
JAGE_TEST(probegpu, realtime_capture_time_slicing_and_baked_parity) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 16;
    pr.box_size = {20, 20, 20};
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.reflection_probe_blending = true;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    JAGE_CHECK(renderer.stats().probe_faces == 6 && renderer.stats().reflection_probes == 1);
    rn::ReflectionProbeReadback first;
    JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), first) && first.has_content && first.update_count == 1 && first.layout.face_size == 16);
    JAGE_CHECK(first.inverse_scale == 1);
    const std::array<float, 3> towards_cube = chain_texel(first, 1, 0, 0), up = chain_texel(first, 0, 1, 0);
    std::printf("    +x %.3f %.3f %.3f, +y %.3f %.3f %.3f\n", double(towards_cube[0]), double(towards_cube[1]), double(towards_cube[2]), double(up[0]), double(up[1]), double(up[2]));
    JAGE_CHECK(towards_cube[0] > 0.9f && towards_cube[1] < 0.05f && towards_cube[2] < 0.05f && up[2] > up[0]);
    // OnAwake: no second update by itself
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.stats().probe_faces == 0);
    // RenderProbe: a second capture of the unchanged world, byte for byte the first
    const std::uint32_t id = renderer.render_reflection_probe(s.probe.id());
    JAGE_CHECK(!renderer.reflection_probe_finished(id));
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.reflection_probe_finished(id));
    rn::ReflectionProbeReadback second;
    JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), second) && second.update_count == 2 && second.chain == first.chain);
    // the faces as `jage probe bake` captures them, bound to a Baked probe at the same place: the same chain
    jage::assets::Image faces;
    JAGE_CHECK(renderer.capture_reflection_probe(s.world, settings, s.probe.id(), faces, error) && faces.width == 96 && faces.height == 16);
    renderer.bind_reflection_probe_faces(9001, faces);
    rn::ReflectionProbe baked = pr;
    baked.type = rn::ReflectionProbeType::Baked;
    baked.baked_texture.id = 9001;
    const Entity be = add_probe(s.world, {0, 1, 0}, baked);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    rn::ReflectionProbeReadback from_bake;
    JAGE_CHECK(renderer.read_reflection_probe(be.id(), from_bake) && from_bake.has_content && from_bake.chain == first.chain);
    s.world.destroy(be);
    s.world.advance_tick();
    // EveryFrame with All Faces At Once: an update every nine frames, the faces on its first frame
    rn::ReflectionProbe* live = s.world.get<rn::ReflectionProbe>(s.probe);
    live->refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
    live->time_slicing = rn::ReflectionProbeTimeSlicing::AllFacesAtOnce;
    std::vector<std::uint32_t> counts, face_frames;
    std::uint32_t blits = 0, evictions = 0;
    for (int f = 0; f < 18; ++f) {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        blits += renderer.stats().probe_blits;
        if (std::ranges::find(renderer.probe_atlas_frame().evicted, s.probe.id()) != renderer.probe_atlas_frame().evicted.end()) ++evictions;
        JAGE_CHECK(renderer.stats().probe_blits == (f == 8 || f == 17 ? 7u : 0u));
        rn::ReflectionProbeReadback r;
        JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), r));
        counts.push_back(r.update_count);
        face_frames.push_back(renderer.stats().probe_faces);
    }
    std::printf("    18 frames, two captures: %u blits, %u live evictions\n", blits, evictions);
    JAGE_CHECK(blits == 14 && evictions == 0);
    JAGE_CHECK(counts[0] == 2 && counts[7] == 2 && counts[8] == 3 && counts[16] == 3 && counts[17] == 4);
    JAGE_CHECK(face_frames[0] == 6 && face_frames[1] == 0 && face_frames[8] == 0 && face_frames[9] == 6);
    // Individual Faces: one face per frame for six frames, fourteen frames an update
    live = s.world.get<rn::ReflectionProbe>(s.probe);
    live->time_slicing = rn::ReflectionProbeTimeSlicing::IndividualFaces;
    counts.clear(); face_frames.clear();
    for (int f = 0; f < 14; ++f) {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        rn::ReflectionProbeReadback r;
        JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), r));
        counts.push_back(r.update_count);
        face_frames.push_back(renderer.stats().probe_faces);
    }
    JAGE_CHECK(counts[12] == 4 && counts[13] == 5);
    JAGE_CHECK(face_frames[0] == 1 && face_frames[5] == 1 && face_frames[6] == 0);
    // Via Scripting: nothing until RenderProbe, then one update (with All Faces At Once, nine frames)
    live = s.world.get<rn::ReflectionProbe>(s.probe);
    live->refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
    live->time_slicing = rn::ReflectionProbeTimeSlicing::AllFacesAtOnce;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.stats().probe_faces == 0);
    const std::uint32_t scripted = renderer.render_reflection_probe(s.probe.id());
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    const auto more = renderer.render_reflection_probe(s.world, s.probe.id());
    const auto also = renderer.render_reflection_probe(s.world, s.probe.id());
    JAGE_CHECK(more && also && more != also && renderer.reflection_probe_status(0) == rn::ReflectionProbeStatus::Refused);
    for (int f = 1; f < 8; ++f) { JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error)); JAGE_CHECK(!renderer.reflection_probe_finished(scripted)); }
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.reflection_probe_finished(scripted));
    JAGE_CHECK(renderer.reflection_probe_status(more) == rn::ReflectionProbeStatus::Pending && !renderer.reflection_probe_finished(also));
    for (int f = 0; f < 9; ++f) JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    JAGE_CHECK(renderer.reflection_probe_finished(more) && renderer.reflection_probe_finished(also));
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.stats().probe_faces == 0);
    rn::ReflectionProbeReadback shared;
    JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), shared) && shared.update_count == 7);
    live = s.world.get<rn::ReflectionProbe>(s.probe);
    live->time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    const auto oldest = renderer.render_reflection_probe(s.world, s.probe.id());
    for (int i = 1; i < 1024; ++i) (void)renderer.render_reflection_probe(s.world, s.probe.id());
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.reflection_probe_finished(oldest));
    JAGE_CHECK(renderer.reflection_probe_status(also) == rn::ReflectionProbeStatus::Refused);
    // the low profile: EveryFrame refreshes OnAwake (a fresh probe captures once), with one warning
    rn::RenderSettings sw = settings;
    std::vector<std::string> unknown;
    rn::render_settings_from_json(rn::renderer_profile_defaults("low"), sw, unknown);
    rn::ReflectionProbe ef = pr;
    ef.refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
    ef.resolution = 128;
    s.world.destroy(s.probe);
    const Entity sp = add_probe(s.world, {0, 1, 0}, ef);
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    const std::uint64_t warnings = jage::core::diagnostic_counts().warning;
    std::uint32_t faces_total = 0;
    for (int f = 0; f < 4; ++f) { JAGE_CHECK(renderer.render_to_image(s.world, sw, img, error)); faces_total += renderer.stats().probe_faces; }
    rn::ReflectionProbeReadback sr;
    JAGE_CHECK(faces_total == 6 && renderer.read_reflection_probe(sp.id(), sr) && sr.update_count == 1 && sr.layout.face_size == 64);
    JAGE_CHECK(jage::core::diagnostic_counts().warning == warnings + 1);
    jage::jobs::stop();
}

JAGE_TEST(probegpu, switching_after_sixteen_frames_keeps_the_wall_in_the_probe_and_atlas) {
    auto dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    using Slicing = rn::ReflectionProbeTimeSlicing;
    for (const auto slicing : {Slicing::IndividualFaces, Slicing::AllFacesAtOnce, Slicing::NoTimeSlicing}) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        rn::ReflectionProbe pr;
        pr.type = rn::ReflectionProbeType::Realtime;
        pr.time_slicing = slicing;
        pr.resolution = 16;
        pr.box_projection = true;
        pr.clear_flags = rn::ReflectionProbeClearFlags::SolidColor;
        pr.background = {0, 0, 0, 1};
        RealtimeScene s;
        JAGE_CHECK(make_realtime(renderer, s, pr, error));
        s.world.get<jage::scene::Transform>(s.cube)->position.x = -3;
        const Entity other = add_probe(s.world, {-6, 1, 0}, pr);
        rn::RenderSettings settings;
        settings.width = 64; settings.height = 36; settings.msaa = 1;
        settings.reflection_probe_box_projection = true;
        std::vector<std::uint8_t> img;
        const auto frame = [&] { JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error)); };
        const auto wall = [&](Entity e) {
            rn::ReflectionProbeReadback r;
            const bool ready = renderer.read_reflection_probe(e.id(), r) && r.has_content;
            JAGE_CHECK(ready);
            if (!ready) return std::array<float, 3>{};
            return chain_texel(r, e == s.probe ? -1.0f : 1.0f, 0, 0);
        };
        const int first = slicing == Slicing::IndividualFaces ? 14 : slicing == Slicing::AllFacesAtOnce ? 9 : 15;
        for (int i = 0; i < first; ++i) frame();
        JAGE_CHECK(wall(s.probe)[0] > 0.9f && wall(other)[0] > 0.9f);
        // The probes see opposite sides of a wall whose new pipeline is still on the worker.
        rn::GpuMaterial m;
        m.base_color[0] = 0; m.base_color[1] = 1; m.base_color[2] = 0;
        m.flags = rn::kUnlit;
        renderer.bind_material(4102, renderer.materials().add("probe-test/new-wall", m, "Unlit", false, true));
        renderer.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        settings.reflection_probes_beside = true;
        for (int i = first; i < 16; ++i) frame();
        JAGE_CHECK(renderer.threaded_jobs_unfinished() > 0);
        for (const Entity e : {s.probe, other}) s.world.get<rn::ReflectionProbe>(e)->refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        s.world.advance_tick();
        frame();
        const bool pending = renderer.reflection_probes_come();
        int frames = 0;
        do {
            while (renderer.step_threaded_pipelines()) {}
            frame();
            ++frames;
        } while (frames < 64 && (renderer.reflection_probe_captures(s.probe.id()).capturing || renderer.reflection_probe_captures(other.id()).capturing));
        rn::ProbeAtlasReadback atlas;
        JAGE_CHECK(renderer.read_probe_atlas(atlas) && atlas.records.size() == 2);
        for (std::size_t i = 0; i < atlas.records.size(); ++i) {
            const Entity e = Entity::from_id(atlas.ids[i]);
            const auto rgb = wall(e);
            const auto& rect = atlas.records[i].mip_scale_offset[0];
            const float edge = rect[2] + (e == s.probe ? 0.0f : rect[0]);
            const auto x = static_cast<std::size_t>(edge * static_cast<float>(atlas.width) + (e == s.probe ? 0.5f : -0.5f));
            const auto y = static_cast<std::size_t>((rect[3] + 0.5f * rect[1]) * static_cast<float>(atlas.height));
            const float green = atlas.rgb[(y * atlas.width + x) * 3 + 1];
            std::printf("    slicing %d, switch 16, %sX %.3f %.3f %.3f, atlas green %.3f, pending %d\n", static_cast<int>(slicing),
                        e == s.probe ? "-" : "+", double(rgb[0]), double(rgb[1]), double(rgb[2]), double(green), static_cast<int>(pending));
            JAGE_CHECK(rgb[0] < 0.05f && rgb[1] > 0.9f && green > 0.9f);
        }
        JAGE_CHECK(pending && frames < 64 && !renderer.reflection_probes_come());
        renderer.set_threaded_pipelines(false);
    }
    jage::jobs::stop();
}

JAGE_TEST(probegpu, a_probe_request_waits_for_the_first_frame_of_its_own_world) {
    auto dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 16;
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    settings.msaa = 1;
    std::vector<std::uint8_t> pixels;
    const auto frame = [&](RealtimeScene& scene) { JAGE_CHECK(renderer.render_to_image(scene.world, settings, pixels, error)); };
    auto a = std::make_unique<RealtimeScene>();
    RealtimeScene b;
    JAGE_CHECK(make_realtime(renderer, *a, pr, error) && make_realtime(renderer, b, pr, error));
    const auto entity = a->probe.id();
    JAGE_CHECK(entity == b.probe.id());
    const auto first = renderer.render_reflection_probe(entity);
    const auto second = renderer.render_reflection_probe(b.world, entity);
    using Status = rn::ReflectionProbeStatus;
    frame(*a);
    JAGE_CHECK(renderer.reflection_probe_finished(first) && renderer.reflection_probe_captured(entity));
    JAGE_CHECK(renderer.reflection_probe_status(second) == Status::Pending && renderer.reflection_probe_status(second, a->world.id()) == Status::Refused);
    JAGE_CHECK(!renderer.reflection_probe_captures(entity).capturing);
    frame(b);
    JAGE_CHECK(renderer.reflection_probe_finished(second) && renderer.reflection_probe_captured(entity));
    // A sliced request survives intervening frames that draw another live world.
    a->world.get<rn::ReflectionProbe>(a->probe)->time_slicing = rn::ReflectionProbeTimeSlicing::AllFacesAtOnce;
    const auto paused = renderer.render_reflection_probe(a->world, entity);
    frame(*a);
    JAGE_CHECK(renderer.stats().probe_faces == 6 && renderer.reflection_probe_status(paused) == Status::Pending);
    frame(b);
    JAGE_CHECK(renderer.stats().probe_faces == 0 && renderer.reflection_probe_status(paused) == Status::Pending);
    for (int i = 0; i < 9; ++i) frame(*a);
    JAGE_CHECK(renderer.reflection_probe_finished(paused));
    const auto interrupted = renderer.render_reflection_probe(a->world, entity);
    frame(*a);
    JAGE_CHECK(renderer.stats().probe_faces == 6 && renderer.reflection_probe_status(interrupted) == Status::Pending);
    frame(b);
    void* previous = nullptr;
    const auto sink = jage::core::diagnostic_sink(&previous);
    std::vector<std::string> warnings;
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* data) {
        if (d.severity == jage::core::Severity::Warning && d.message.starts_with("reflection probe "))
            static_cast<std::vector<std::string>*>(data)->emplace_back(d.message);
    }, &warnings);
    const auto refused = [&](std::uint32_t id, std::uint64_t who) {
        JAGE_CHECK(id && renderer.reflection_probe_status(id) == Status::Refused && !renderer.reflection_probe_finished(id));
        JAGE_CHECK(warnings.size() == 1 && warnings.front().find(std::to_string(who)) != std::string::npos);
        warnings.clear();
    };
    a.reset();
    refused(interrupted, entity);
    JAGE_CHECK(renderer.reflection_probe_finished(paused));
    std::uint32_t unseen = 0;
    std::uint64_t absent = 0;
    {
        jage::ecs::World never_drawn;
        absent = add_probe(never_drawn, {}, pr).id();
        unseen = renderer.render_reflection_probe(never_drawn, absent);
    }
    refused(unseen, absent);
    const auto gone = add_probe(b.world, {}, pr);
    const auto destroyed = renderer.render_reflection_probe(b.world, gone.id());
    b.world.destroy(gone);
    refused(destroyed, gone.id());
    const auto changed = renderer.render_reflection_probe(b.world, entity);
    b.world.get<rn::ReflectionProbe>(b.probe)->type = rn::ReflectionProbeType::Baked;
    frame(b);
    refused(changed, entity);
    const auto removed = add_probe(b.world, {}, pr);
    const auto lost = renderer.render_reflection_probe(b.world, removed.id());
    b.world.remove(removed, jage::ecs::type_id<rn::ReflectionProbe>());
    frame(b);
    frame(b);
    refused(lost, removed.id());
    jage::core::replace_diagnostic_sink(sink, previous);
    jage::jobs::stop();
}

// texture, atlas and refresh state are keyed by entity ids, which two worlds share: a world swap drops them
JAGE_TEST(probegpu, a_world_swap_recaptures_probes_instead_of_keeping_the_old_worlds_content) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 16;
    pr.box_size = {20, 20, 20};
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.reflection_probe_blending = true;
    std::vector<std::uint8_t> img;
    auto a = std::make_unique<RealtimeScene>();
    JAGE_CHECK(make_realtime(renderer, *a, pr, error));
    const std::uint64_t probe_entity = a->probe.id();
    JAGE_CHECK(renderer.render_to_image(a->world, settings, img, error) && renderer.stats().probe_faces == 6);
    rn::ReflectionProbeReadback first;
    JAGE_CHECK(renderer.read_reflection_probe(probe_entity, first) && first.has_content);
    JAGE_CHECK(chain_texel(first, 1, 0, 0)[0] > 0.9f && chain_texel(first, -1, 0, 0)[0] < 0.5f);  // the cube is at +x
    const std::uint64_t switches = renderer.world_switches();
    const std::uint32_t stale_request = renderer.render_reflection_probe(probe_entity);  // never fulfilled in world a
    a.reset();
    // the next world: the same entity ids and layout, the cube on the other side
    auto b = std::make_unique<RealtimeScene>();
    JAGE_CHECK(make_realtime(renderer, *b, pr, error));
    JAGE_CHECK(b->probe.id() == probe_entity);
    b->world.get<jage::scene::Transform>(b->cube)->position = {-3, 1, 0};
    b->world.advance_tick();
    const auto early = renderer.render_reflection_probe(probe_entity);
    JAGE_CHECK(renderer.render_to_image(b->world, settings, img, error) && renderer.reflection_probe_finished(early));
    JAGE_CHECK(renderer.world_switches() == switches + 1 && renderer.stats().probe_faces == 6);  // captured again, not kept
    rn::ReflectionProbeReadback second;
    JAGE_CHECK(renderer.read_reflection_probe(probe_entity, second) && second.has_content && second.update_count == 1);
    JAGE_CHECK(chain_texel(second, -1, 0, 0)[0] > 0.9f && chain_texel(second, 1, 0, 0)[0] < 0.5f);  // the cube is at -x
    JAGE_CHECK(renderer.reflection_probe_status(stale_request) == rn::ReflectionProbeStatus::Refused);
    // the same world again: nothing is recaptured (OnAwake)
    JAGE_CHECK(renderer.render_to_image(b->world, settings, img, error) && renderer.stats().probe_faces == 0 && renderer.world_switches() == switches + 1);
    jage::jobs::stop();
}

JAGE_TEST(probegpu, an_ldr_scene_prewarms_the_hdr_target_of_a_probe_capture) {
    namespace r = jage::rhi;
    auto dev = jage::test::try_create_native_device("jage-probe-census", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.scene_hdr = false;
    settings.reflection_probe_blending = true;
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 16;
    pr.box_size = {20, 20, 20};
    const auto bind = [](rn::Renderer& renderer) {
        rn::GpuMaterial m;
        m.base_color[0] = 1; m.base_color[1] = 0; m.base_color[2] = 0;
        m.flags = rn::kUnlit;
        renderer.bind_material(4102, renderer.materials().add("probe-test/red-two-sided", m, "Unlit", false, true));
    };
    std::string error;
    std::vector<std::uint8_t> list, img;
    {
        r::record_pipelines(true);
        rn::Renderer census(*dev);
        JAGE_CHECK(census.init(error));
        RealtimeScene scene;
        JAGE_CHECK(make_realtime(census, scene, pr, error));
        bind(census);
        JAGE_CHECK(census.census(settings, mesh_census()) > 0);
        const auto dropped = census.census_unlisted_groups();
        list = r::merge_pipeline_lists(r::recorded_pipelines_without(dropped), r::described_pipelines_without(dropped));
        r::record_pipelines(false);
    }
    dev = jage::test::try_create_native_device("jage-probe-play", true);
    JAGE_CHECK(dev != nullptr);
    if (!dev) { jage::jobs::stop(); return; }
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    JAGE_CHECK(r::replay_pipelines(*dev, list) > 0);
    RealtimeScene scene;
    JAGE_CHECK(make_realtime(renderer, scene, pr, error));
    const auto capture = [&] {
        const auto id = renderer.render_reflection_probe(scene.probe.id());
        JAGE_CHECK(renderer.render_to_image(scene.world, settings, img, error) && renderer.reflection_probe_finished(id));
    };
    JAGE_CHECK(renderer.render_to_image(scene.world, settings, img, error));
    capture();
    bind(renderer);
    void* previous = nullptr;
    const auto sink = jage::core::diagnostic_sink(&previous);
    unsigned misses = 0;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Error && d.message.find("pass key not in material_pass_keys") != std::string::npos) ++*static_cast<unsigned*>(u);
    }, &misses);
    r::note_objects(true);
    (void)r::take_noted_objects();
    capture();
    const auto objects = r::take_noted_objects();
    r::note_objects(false);
    jage::core::set_diagnostic_sink(sink, previous);
    const auto made = std::count_if(objects.begin(), objects.end(), [](const auto& o) { return o.kind == "pipeline" || o.kind == "compute pipeline"; });
    rn::ReflectionProbeReadback result;
    JAGE_CHECK(renderer.read_reflection_probe(scene.probe.id(), result) && result.update_count == 2);
    const auto towards_cube = chain_texel(result, 1, 0, 0), away = chain_texel(result, -1, 0, 0);
    std::printf("    +x %.3f %.3f %.3f, -x %.3f %.3f %.3f\n", double(towards_cube[0]), double(towards_cube[1]), double(towards_cube[2]), double(away[0]), double(away[1]), double(away[2]));
    JAGE_CHECK(towards_cube[0] > 0.9f && towards_cube[1] < 0.05f && towards_cube[2] < 0.05f);
    std::printf("    capture in an LDR scene: %u key errors, %zu pipelines built\n", misses, static_cast<std::size_t>(made));
    JAGE_CHECK(misses == 0 && made == 0);
    jage::jobs::stop();
}

// Bugs: a capture in an LDR scene was copied raw into sRGB faces, and a baked probe kept its clamped faces when the scene turned HDR
JAGE_TEST(probegpu, a_capture_is_the_same_in_an_ldr_scene_and_baked_faces_follow_the_scene) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Baked;
    pr.resolution = 16;
    pr.hdr = true;
    pr.box_size = {20, 20, 20};
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::RenderSettings hdr;
    hdr.width = 64; hdr.height = 36; hdr.msaa = 1;
    hdr.reflection_probe_blending = true;
    rn::RenderSettings ldr = hdr;
    ldr.scene_hdr = false;
    jage::assets::Image in_hdr, in_ldr;
    JAGE_CHECK(renderer.capture_reflection_probe(s.world, hdr, s.probe.id(), in_hdr, error) && renderer.capture_reflection_probe(s.world, ldr, s.probe.id(), in_ldr, error));
    JAGE_CHECK(!in_hdr.pixels.empty() && in_hdr.pixels == in_ldr.pixels);
    jage::assets::Image bright = in_hdr;  // every face at 4
    for (std::size_t i = 0; i < bright.pixels.size() / 4; ++i) { const float v = (i & 3) == 3 ? 1.0f : 4.0f; std::memcpy(bright.pixels.data() + i * 4, &v, 4); }
    renderer.bind_reflection_probe_faces(9002, bright);
    s.world.get<rn::ReflectionProbe>(s.probe)->baked_texture.id = 9002;
    s.world.advance_tick();
    const auto shown = [&](const rn::RenderSettings& settings) {
        std::vector<std::uint8_t> img;
        rn::ReflectionProbeReadback r;
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.read_reflection_probe(s.probe.id(), r) && r.has_content);
        return r.chain.empty() ? 0.0f : chain_texel(r, 1, 0, 0)[0];
    };
    const float first = shown(ldr), second = shown(hdr), third = shown(ldr);
    std::printf("    faces at 4: LDR %.3f, HDR %.3f, LDR again %.3f\n", double(first), double(second), double(third));
    JAGE_CHECK(std::fabs(first - 1.0f) < 0.02f && std::fabs(second - 4.0f) < 0.05f && std::fabs(third - 1.0f) < 0.02f);
    jage::jobs::stop();
}

namespace {
// A device whose GPU a test holds: nothing submitted after `hold` counts as completed until `release`. It counts the waits for such work.
class HeldProbeGpu final : public jage::rhi::testing::ForwardingDevice {
public:
    HeldProbeGpu(std::unique_ptr<jage::rhi::Device> inner, const jage::rhi::Device& real) : ForwardingDevice(std::move(inner), "held-gpu"), real_(real) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return real_.capabilities(); }
    std::uint64_t completed_value(jage::rhi::QueueType q) const noexcept override { return std::min(ForwardingDevice::completed_value(q), held_ ? at_[static_cast<std::size_t>(q)] : ~std::uint64_t{0}); }
    void wait(jage::rhi::QueueType q, std::uint64_t v) override { waits += held_ && v > at_[static_cast<std::size_t>(q)] ? 1 : 0; ForwardingDevice::wait(q, v); }
    void wait_idle() override { waits += held_ ? 1 : 0; ForwardingDevice::wait_idle(); }
    void hold() {
        ForwardingDevice::wait_idle();
        for (std::size_t q = 0; q < at_.size(); ++q) at_[q] = ForwardingDevice::completed_value(static_cast<jage::rhi::QueueType>(q));
        held_ = true;
    }
    void release() { held_ = false; ForwardingDevice::wait_idle(); }
    jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& d, std::span<const std::uint8_t> initial) override {
        if (d.name.starts_with("probe-work-") || d.name == "probe-chain") ++probe_textures;
        return ForwardingDevice::create_texture(d, initial);
    }
    int waits = 0, probe_textures = 0;

private:
    const jage::rhi::Device& real_;
    std::array<std::uint64_t, 3> at_{};
    bool held_ = false;
};
}  // namespace

// Bug: a Realtime probe's capture held the frame's thread until the GPU had drawn it, seven times a cube
JAGE_TEST(probegpu, a_capture_beside_the_frames_waits_for_no_gpu_and_ends_as_the_one_at_once) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(native, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::rhi::Device& real = *native;
    HeldProbeGpu dev(std::move(native), real);
    {
        rn::Renderer renderer(dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        rn::ReflectionProbe pr;
        pr.type = rn::ReflectionProbeType::Realtime;
        pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
        pr.resolution = 16;
        pr.box_size = {20, 20, 20};
        RealtimeScene s;
        JAGE_CHECK(make_realtime(renderer, s, pr, error));
        rn::RenderSettings at_once;
        at_once.width = 64; at_once.height = 36; at_once.msaa = 1;
        at_once.reflection_probe_blending = true;
        rn::RenderSettings beside = at_once;
        beside.reflection_probes_beside = true;
        const auto read = [&] {
            rn::ReflectionProbeReadback r;
            JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), r));
            return r;
        };
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(s.world, at_once, img, error) && !renderer.reflection_probes_come());
        const rn::ReflectionProbeReadback first = read();
        JAGE_CHECK(first.update_count == 1);
        jage::rendergraph::Graph graph(dev);
        const auto frame = [&] {
            dev.hold();
            dev.begin_frame();
            graph.begin();
            JAGE_CHECK(renderer.render_frame(s.world, graph, beside).valid() && graph.compile());
            graph.execute();
            dev.end_frame();
            dev.release();
        };
        const auto until_captured = [&] {
            int frames = 0;
            do { frame(); ++frames; } while (renderer.reflection_probes_come() && frames < 60);
            return frames;
        };
        rn::ReflectionProbe* live = s.world.get<rn::ReflectionProbe>(s.probe);
        for (const auto slicing : {rn::ReflectionProbeTimeSlicing::NoTimeSlicing, rn::ReflectionProbeTimeSlicing::AllFacesAtOnce, rn::ReflectionProbeTimeSlicing::IndividualFaces}) {
            live->time_slicing = slicing;
            const std::uint32_t before = read().update_count, id = renderer.render_reflection_probe(s.probe.id());
            const int frames = until_captured();
            const rn::ReflectionProbeReadback r = read();
            std::printf("    slicing %d: %d frames, %d waits\n", static_cast<int>(slicing), frames, dev.waits);
            JAGE_CHECK(renderer.reflection_probe_finished(id) && dev.waits == 0);
            JAGE_CHECK(r.update_count == before + 1 && r.inverse_scale == first.inverse_scale && r.chain == first.chain);
        }
        // every frame an update
        live->refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
        live->time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
        const std::uint32_t before = read().update_count;
        for (int i = 0; i < 4; ++i) { frame(); JAGE_CHECK(renderer.stats().probe_faces == 6 && !renderer.reflection_probes_come()); }
        const rn::ReflectionProbeReadback last = read();
        JAGE_CHECK(dev.waits == 0 && last.update_count == before + 4 && last.chain == first.chain);
        // probes that wake together take turns, one cube a frame
        live->refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        const Entity more[] = {add_probe(s.world, {0, 1, 0}, pr), add_probe(s.world, {1, 1, 0}, pr), add_probe(s.world, {2, 1, 0}, pr)};
        std::uint32_t most = 0, all = 0;
        for (int frames = 0; frames < 60 && (frames == 0 || renderer.reflection_probes_come()); ++frames) {
            frame();
            most = std::max(most, renderer.stats().probe_faces);
            all += renderer.stats().probe_faces;
        }
        JAGE_CHECK(most == 6 && all == 18 && dev.waits == 0);
        for (const Entity e : more) JAGE_CHECK(renderer.reflection_probe_captured(e.id()));
        dev.wait_idle();
    }
    jage::jobs::stop();
}

// Bug: a probe taken once kept the working copies of its capture for good, twice the size of its finished picture
JAGE_TEST(probegpu, captures_share_their_working_copies_and_give_them_back) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(native, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::rhi::Device& real = *native;
    HeldProbeGpu dev(std::move(native), real);
    {
        rn::Renderer renderer(dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        rn::ReflectionProbe pr;
        pr.type = rn::ReflectionProbeType::Realtime;
        pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::IndividualFaces;
        pr.resolution = 64;
        pr.box_size = {20, 20, 20};
        RealtimeScene s;
        JAGE_CHECK(make_realtime(renderer, s, pr, error));
        std::vector<Entity> probes = {s.probe};
        for (int i = 1; i < 8; ++i) probes.push_back(add_probe(s.world, {static_cast<float>(i) * 0.25f, 1, 0}, pr));
        rn::RenderSettings settings;
        settings.width = 64; settings.height = 36; settings.msaa = 1;
        settings.reflection_probes_beside = true;
        jage::rendergraph::Graph graph(dev);
        const auto frames = [&](int count, bool drain = true) {
            for (int i = 0; i < count; ++i) {
                dev.begin_frame();
                graph.begin();
                JAGE_CHECK(renderer.render_frame(s.world, graph, settings).valid() && graph.compile());
                graph.execute();
                dev.end_frame();
            }
            if (drain) dev.wait_idle();
        };
        // the memory report's rows: the finished pictures, the working copies
        struct Held { std::uint64_t pictures = 0, picture_bytes = 0, sets = 0, work_bytes = 0; };
        const auto held = [] {
            Held h;
            const auto report = jage::core::memory_report();
            for (const jage::core::MemoryRow& row : report.rows) {
                if (row.deferred || !row.texture) continue;
                if (row.name == "probe-chain") { h.pictures += row.count; h.picture_bytes += row.bytes; }
                else if (row.name.starts_with("probe-")) h.work_bytes += row.bytes;
                if (row.name == "probe-work-faces") h.sets += row.count;
            }
            return h;
        };
        const auto told = [&](const char* when, const Held& h) {
            std::printf("    %s: %llu pictures, %.2f MiB; %llu sets of working copies, %.2f MiB\n", when, static_cast<unsigned long long>(h.pictures), static_cast<double>(h.picture_bytes) / 1048576.0,
                        static_cast<unsigned long long>(h.sets), static_cast<double>(h.work_bytes) / 1048576.0);
        };
        std::uint64_t most = 0;
        for (int i = 0; i < 300 && (i == 0 || renderer.reflection_probes_come()); ++i) { frames(1); most = std::max(most, held().sets); }
        for (const Entity e : probes) JAGE_CHECK(renderer.reflection_probe_captured(e.id()));
        frames(10);
        const Held after = held();
        std::printf("    at most %llu sets at once\n", static_cast<unsigned long long>(most));
        told("after the last capture", after);
        JAGE_CHECK(most > 0 && most <= 8 && after.pictures == 8 && after.sets == 1 && after.work_bytes > 0);
        rn::ReflectionProbeReadback before;
        JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), before));
        // A periodic request uses the spare even when no other capture needs it.
        const int periodic = dev.probe_textures;
        for (int i = 0; i < 3; ++i) {
            const auto requested = renderer.render_reflection_probe(s.probe.id());
            frames(30);
            JAGE_CHECK(renderer.reflection_probe_finished(requested) && dev.probe_textures == periodic);
        }
        // eight probes taken every frame work in what is there
        for (const Entity e : probes) s.world.get<rn::ReflectionProbe>(e)->refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
        frames(20);
        const Held busy = held();
        told("eight taken every frame", busy);
        const int made = dev.probe_textures;
        frames(30);
        JAGE_CHECK(dev.probe_textures == made && held().sets == busy.sets);
        for (const Entity e : probes) s.world.get<rn::ReflectionProbe>(e)->refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        frames(20);
        JAGE_CHECK(held().sets == 1);
        frames(120);
        const Held rest = held();
        told("after 120 idle frames", rest);
        rn::ReflectionProbeReadback after_idle;
        JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), after_idle) && after_idle.chain == before.chain);
        JAGE_CHECK(rest.pictures == 8 && rest.picture_bytes == after.picture_bytes && rest.sets == 0 && rest.work_bytes == 0);
        // the next capture makes them again
        const std::uint32_t id = renderer.render_reflection_probe(s.probe.id());
        frames(20);
        JAGE_CHECK(renderer.reflection_probe_finished(id) && held().sets == 1);
        // A second probe cannot borrow a returned set while the first one's GPU work is outstanding.
        auto& first = *s.world.get<rn::ReflectionProbe>(probes[0]);
        auto& second = *s.world.get<rn::ReflectionProbe>(probes[1]);
        first.time_slicing = second.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
        first.refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
        const auto requested = renderer.render_reflection_probe(s.world, probes[0].id());
        dev.hold();
        frames(1, false);
        JAGE_CHECK(renderer.reflection_probe_status(requested) == rn::ReflectionProbeStatus::Pending);
        first.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        second.refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
        frames(1, false);
        JAGE_CHECK(held().sets == 2);
        dev.release();
        JAGE_CHECK(renderer.reflection_probe_finished(requested));
        // The baked replacement is still coming when the same realtime settings return.
        jage::assets::Image strip;
        strip.width = 96; strip.height = 16;
        strip.format = jage::assets::PixelFormat::RGBA32F;
        strip.pixels.resize(96 * 16 * 4 * sizeof(float));
        renderer.bind_reflection_probe_faces(812, std::move(strip));
        const auto step = [&](rn::ReflectionProbeType type) {
            s.world.advance_tick();
            auto& probe = *s.world.get<rn::ReflectionProbe>(probes[1]);
            probe.type = type;
            probe.baked_texture.id = 812;
            probe.time_slicing = rn::ReflectionProbeTimeSlicing::AllFacesAtOnce;
            frames(1, false);
        };
        dev.hold();
        step(rn::ReflectionProbeType::Realtime);
        JAGE_CHECK(renderer.stats().probe_faces == 6 && renderer.stats().probe_chains == 0);
        step(rn::ReflectionProbeType::Baked);
        JAGE_CHECK(renderer.stats().probe_faces == 0);
        step(rn::ReflectionProbeType::Realtime);
        JAGE_CHECK(renderer.stats().probe_faces == 6 && renderer.stats().probe_chains == 0);
        dev.release();
        // The last copy was submitted, but the probe disappears before it completes.
        s.world.get<rn::ReflectionProbe>(probes[1])->refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        frames(12);
        for (const bool remove_component : {false, true}) {
            const Entity entity = probes[remove_component ? 3 : 2];
            s.world.advance_tick();
            auto& probe = *s.world.get<rn::ReflectionProbe>(entity);
            probe.refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
            probe.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
            const auto pending = renderer.render_reflection_probe(s.world, entity.id());
            dev.hold();
            frames(1, false);
            JAGE_CHECK(renderer.stats().probe_faces == 6 && renderer.stats().probe_chains > 0);
            JAGE_CHECK(pending && renderer.reflection_probe_status(pending) == rn::ReflectionProbeStatus::Pending);
            void* previous = nullptr;
            const auto sink = jage::core::diagnostic_sink(&previous);
            std::vector<std::string> warnings;
            jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* data) {
                if (d.severity == jage::core::Severity::Warning && d.message.starts_with("reflection probe "))
                    static_cast<std::vector<std::string>*>(data)->emplace_back(d.message);
            }, &warnings);
            s.world.advance_tick();
            if (remove_component) s.world.remove(entity, jage::ecs::type_id<rn::ReflectionProbe>());
            else s.world.get<rn::ReflectionProbe>(entity)->type = rn::ReflectionProbeType::Baked;
            settings.neutral_light = remove_component;
            frames(1, false);
            JAGE_CHECK(renderer.reflection_probe_status(pending) == rn::ReflectionProbeStatus::Refused && warnings.size() == 1);
            dev.release();
            settings.neutral_light = false;
            frames(1);
            jage::core::replace_diagnostic_sink(sink, previous);
            JAGE_CHECK(renderer.reflection_probe_status(pending) == rn::ReflectionProbeStatus::Refused && !renderer.reflection_probe_finished(pending));
            JAGE_CHECK(warnings.size() == 1 && warnings.front().find(std::to_string(entity.id())) != std::string::npos);
        }
    }
    jage::jobs::stop();
}

// Bug: the cube of a Baked or Custom probe held the frame's thread for its upload and its whole chain, and its light came in one step
JAGE_TEST(probegpu, a_baked_or_custom_cube_comes_beside_the_frames_and_takes_over_from_the_sky) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(native, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::rhi::Device& real = *native;
    HeldProbeGpu dev(std::move(native), real);
    {
        rn::Renderer renderer(dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        ProbeScene s;
        JAGE_CHECK(make_scene(renderer, s, error));
        const float red[6][3] = {{1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}};
        const std::uint64_t cube = add_cubemap(renderer, 811, red);
        jage::assets::Image strip;
        strip.width = 96; strip.height = 16;
        strip.format = jage::assets::PixelFormat::RGBA32F;
        strip.srgb = false;
        for (int t = 0; t < 96 * 16; ++t) { const float c[4] = {1, 0, 0, 1}; const auto* b = reinterpret_cast<const std::uint8_t*>(c); strip.pixels.insert(strip.pixels.end(), b, b + sizeof c); }
        renderer.bind_reflection_probe_faces(812, strip);
        rn::RenderSettings at_once = probe_settings(), beside = at_once;
        beside.reflection_probes_beside = true;
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(s.world, at_once, img, error) && renderer.render_to_image(s.world, at_once, img, error));
        const std::array<float, 3> sky = pixel(img, 32, 32);
        JAGE_CHECK(sky[0] < 0.01f && sky[2] > 0.5f);
        jage::rendergraph::Graph graph(dev);
        const auto frame = [&] {
            dev.hold();
            dev.begin_frame();
            graph.begin();
            JAGE_CHECK(renderer.render_frame(s.world, graph, beside).valid() && graph.compile());
            graph.execute();
            dev.end_frame();
            dev.release();
        };
        const auto leave = [&](Entity e) { s.world.destroy(e); s.world.advance_tick(); };
        for (const auto type : {rn::ReflectionProbeType::Baked, rn::ReflectionProbeType::Custom}) {
            at_once.reflection_probe_blending = beside.reflection_probe_blending = type == rn::ReflectionProbeType::Custom;  // both ways a surface reads a probe
            rn::ReflectionProbe pr;
            pr.type = type;
            pr.box_size = {40, 40, 40};
            if (type == rn::ReflectionProbeType::Baked) pr.baked_texture.id = 812;
            else pr.custom_cubemap.id = cube;
            const auto read = [&](Entity e) { rn::ReflectionProbeReadback r; JAGE_CHECK(renderer.read_reflection_probe(e.id(), r)); return r; };
            Entity e = add_probe(s.world, {0, 0, 0}, pr);
            JAGE_CHECK(renderer.render_to_image(s.world, at_once, img, error) && !renderer.reflection_probes_come());
            const rn::ReflectionProbeReadback want = read(e);
            const std::array<float, 3> lit = pixel(img, 32, 32);
            JAGE_CHECK(want.has_content && lit[0] > 0.5f && lit[2] < 0.05f);
            // another asset's bind, as they come while a world streams, fills no chain again
            renderer.bind_reflection_probe_faces(813, strip);
            JAGE_CHECK(renderer.render_to_image(s.world, at_once, img, error) && renderer.stats().probe_chains == 0);
            leave(e);
            // the frames that show the scene wait for nothing, and the cube ends as the one at once
            beside.reflection_probe_fade = 0;
            e = add_probe(s.world, {0, 0, 0}, pr);
            dev.waits = 0;
            int frames = 0;
            {
                const jage::core::FrameThread drawing("probe-test");
                jage::core::reset_frame_load_waits();
                const jage::test::HangDeadline deadline(60.0);
                do { frame(); ++frames; } while (renderer.reflection_probes_come() && deadline.open());
                JAGE_CHECK(jage::core::frame_load_waits().count == 0);
            }
            const rn::ReflectionProbeReadback got = read(e);
            std::printf("    %s: %d frames, %d waits\n", type == rn::ReflectionProbeType::Baked ? "Baked" : "Custom", frames, dev.waits);
            JAGE_CHECK(frames > 2 && dev.waits == 0 && got.has_content && got.inverse_scale == want.inverse_scale && got.chain == want.chain);
            leave(e);
            // over frames that showed the sky it takes over from the sky
            beside.reflection_probe_fade = 0.25f;
            e = add_probe(s.world, {0, 0, 0}, pr);
            std::vector<std::array<float, 3>> shown;
            bool before = true;
            const jage::test::HangDeadline deadline(60.0);
            do {
                JAGE_CHECK(renderer.render_to_image(s.world, beside, img, error));
                // no chain to read before the first content
                if (rn::ReflectionProbeReadback r; renderer.read_reflection_probe(e.id(), r) && r.has_content) shown.push_back(pixel(img, 32, 32));
                else before = before && pixel(img, 32, 32) == sky;
            } while (renderer.reflection_probes_come() && deadline.open());
            JAGE_CHECK(before && shown.size() > 1);
            if (shown.empty()) continue;
            std::printf("    red %.3f in the first of %zu frames, %.3f in the last\n", double(shown.front()[0]), shown.size(), double(shown.back()[0]));
            JAGE_CHECK(shown.front()[0] < 0.02f && std::fabs(shown.front()[2] - sky[2]) < 0.02f && shown.back() == lit);
            JAGE_CHECK(std::is_sorted(shown.begin(), shown.end(), [](const auto& a, const auto& b) { return a[0] < b[0]; }));
            leave(e);
        }
        dev.wait_idle();
    }
    jage::jobs::stop();
}

// Bug: a capture in a window or a running game held its thread for every pipeline the worker still had to make
JAGE_TEST(probegpu, a_capture_beside_the_frames_waits_for_no_pipeline_and_lacks_none) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 16;
    pr.box_size = {20, 20, 20};
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.reflection_probe_blending = true;
    std::vector<std::uint8_t> img;
    // a whole capture of the scene as it is: its pipelines and the probe's programs are made
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    rn::GpuMaterial m;
    m.base_color[0] = 0; m.base_color[1] = 1; m.base_color[2] = 0;
    m.flags = rn::kUnlit;
    renderer.bind_material(4102, renderer.materials().add("probe-test/green-two-sided", m, "Unlit", false, true));
    renderer.set_threaded_pipelines(true, 0, 2'000'000'000);
    settings.reflection_probes_beside = true;
    const std::uint32_t id = renderer.render_reflection_probe(s.probe.id());
    int left_behind = 0, frames = 0;
    bool kept = true;
    for (const jage::test::HangDeadline deadline(120.0); !renderer.reflection_probe_finished(id) && deadline.open(); ++frames) {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        rn::ReflectionProbeReadback r;
        // drawn while the worker still had work: the frame did not wait, and the probe shows its last content
        if (renderer.stats().probe_faces == 0 || renderer.off_frame_work().unfinished == 0) continue;
        ++left_behind;
        kept = kept && renderer.reflection_probes_come() && renderer.read_reflection_probe(s.probe.id(), r) && r.update_count == 1;
    }
    rn::ReflectionProbeReadback r;
    JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), r) && r.update_count == 2 && !renderer.reflection_probes_come());
    const std::array<float, 3> towards_cube = chain_texel(r, 1, 0, 0);
    std::printf("    +x %.3f %.3f %.3f after %d frames, %d of them drew a capture without waiting\n", double(towards_cube[0]), double(towards_cube[1]), double(towards_cube[2]), frames, left_behind);
    JAGE_CHECK(left_behind > 0 && kept && towards_cube[1] > 0.9f && towards_cube[0] < 0.05f);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// Bug: a capture was drawn again only when every program anybody had asked for was made
JAGE_TEST(probegpu, a_capture_waits_for_the_programs_its_own_faces_lack_and_they_are_made_first) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 16;
    pr.box_size = {20, 20, 20};
    pr.culling_mask = 1;
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.reflection_probe_blending = true;
    std::vector<std::uint8_t> img;
    // the probe's own passes and the red cube's pipelines are made here
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    renderer.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    settings.reflection_probes_beside = true;
    // the camera's alone: the probe leaves their layer out
    const TypeId mt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    for (std::uint32_t i = 0; i < 4; ++i) {
        rn::GpuMaterial m;
        const std::uint32_t mat = renderer.materials().add("probe-test/camera-" + std::to_string(i), m, "Lit", (i & 1) != 0, (i & 2) != 0);
        renderer.bind_material(4110 + i, mat);
        const Entity e = s.world.create(mt);
        s.world.get<jage::scene::Transform>(e)->position = {static_cast<float>(i) - 1.5f, 1, 2};
        rn::MeshRenderer* mr = s.world.get<rn::MeshRenderer>(e);
        mr->mesh.id = 4101; mr->material.id = 4110 + i;
        mr->layers = 2;
    }
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    const std::uint64_t others = renderer.threaded_jobs_unfinished();
    rn::GpuMaterial m;
    m.base_color[0] = 0; m.base_color[1] = 1; m.base_color[2] = 0;
    m.flags = rn::kUnlit;
    renderer.bind_material(4102, renderer.materials().add("probe-test/green-two-sided", m, "Unlit", false, true));
    const std::uint32_t id = renderer.render_reflection_probe(s.probe.id());
    int steps = 0, frames = 0;
    bool named = false, goes_on = false;
    for (; frames < 200 && !renderer.reflection_probe_finished(id); ++frames) {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        if (renderer.reflection_probes_go_on()) continue;
        const rn::Renderer::ProbeWaits w = renderer.reflection_probe_waits();
        if (w.programs == 0) continue;
        named = named || (w.captures == 1 && w.lacks.find(" program") != std::string::npos && w.lacks.find("material") != std::string::npos);
        if (steps == 0) std::printf("    the capture lacks %s\n", w.lacks.c_str());
        JAGE_CHECK(renderer.step_threaded_pipelines());
        ++steps;
        goes_on = goes_on || renderer.reflection_probes_go_on();
    }
    const std::uint64_t left = renderer.threaded_jobs_unfinished();
    std::printf("    drawn after %d programs and %d frames, %llu of %llu others still to be made\n", steps, frames, static_cast<unsigned long long>(left), static_cast<unsigned long long>(others));
    rn::ReflectionProbeReadback r;
    JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), r) && r.update_count == 2 && chain_texel(r, 1, 0, 0)[1] > 0.9f);
    JAGE_CHECK(others > 0 && left > 0 && steps > 0 && named && goes_on && !renderer.reflection_probes_come());
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// Bug: an On Awake probe that woke before its surroundings were loaded kept the bare sky
JAGE_TEST(probegpu, a_probe_loaded_before_its_surroundings_shows_them_afterwards) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    for (const bool beside : {false, true}) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        rn::ReflectionProbe pr;
        pr.type = rn::ReflectionProbeType::Realtime;
        pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
        pr.resolution = 16;
        pr.box_size = {20, 20, 20};
        pr.far_clip = 10;
        RealtimeScene s;
        JAGE_CHECK(make_realtime(renderer, s, pr, error));
        const Entity second = add_probe(s.world, {0.5f, 1, 0}, pr);
        s.world.get<jage::scene::Transform>(s.cube)->position = {3, 400, 0};  // not there yet
        rn::RenderSettings settings;
        settings.width = 64; settings.height = 36; settings.msaa = 1;
        settings.reflection_probe_blending = true;
        settings.reflection_probes_beside = beside;
        std::vector<std::uint8_t> img;
        // the first frame of a world forgets the arrivals of the one before
        settings.neutral_light = true;
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        settings.neutral_light = false;
        const auto capturing = [&] { return renderer.reflection_probe_captures(s.probe.id()).capturing || renderer.reflection_probe_captures(second.id()).capturing; };
        std::uint32_t most = 0, all = 0;
        const auto frames = [&](bool on) {
            most = all = 0;
            const jage::test::HangDeadline deadline(60.0);
            for (int i = 0; i < 6 || ((renderer.reflection_probes_come() || capturing() || (on && renderer.reflection_probes_lack())) && deadline.open()); ++i) {
                JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
                most = std::max(most, renderer.stats().probe_faces);
                all += renderer.stats().probe_faces;
            }
        };
        const auto towards_cube = [&] { rn::ReflectionProbeReadback r; JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), r)); return chain_texel(r, 1, 0, 0); };
        const rn::local_shadows::Box here{{2, 0, -1}, {4, 2, 1}}, far_off{{200, 0, -1}, {202, 2, 1}};
        // on its way: each probe takes what is there and is not drawn again before the rest has come
        renderer.set_scene_arrivals({}, {here});
        frames(false);
        const std::array<float, 3> bare = towards_cube();
        // beside the frames a face whose pipeline was still being made is drawn twice
        JAGE_CHECK((all == 12 || (beside && all > 12)) && bare[1] > 0.05f && renderer.reflection_probes_lack() && !renderer.reflection_probes_due());
        // another part than theirs comes
        renderer.set_scene_arrivals({&far_off, 1}, {here});
        frames(false);
        JAGE_CHECK(all == 0 && renderer.wants_scene_arrivals());
        s.world.get<jage::scene::Transform>(s.cube)->position = {3, 1, 0};
        renderer.set_scene_arrivals({&here, 1}, {});
        frames(true);
        const std::array<float, 3> after = towards_cube();
        std::printf("    %s: +x %.3f %.3f %.3f, %u faces, %u in a frame at most\n", beside ? "beside" : "at once", double(after[0]), double(after[1]), double(after[2]), all, most);
        JAGE_CHECK((all == 12 || (beside && all > 12)) && most == 6 && after[0] > 0.9f && after[1] < 0.05f && !renderer.reflection_probes_lack());
        JAGE_CHECK(renderer.reflection_probe_captured(second.id()));
        // settled: nothing draws them again, and what comes outside their far distance does not either
        renderer.set_scene_arrivals({&far_off, 1}, {});
        frames(true);
        JAGE_CHECK(all == 0);
        // moved: only a view that follows its probes captures the moved one, once
        s.world.get<jage::scene::Transform>(s.probe)->position = {-1, 1, 0};
        frames(true);
        JAGE_CHECK(all == 0);
        settings.reflection_probes_follow = true;
        frames(true);
        JAGE_CHECK(all == 6);
        const std::int64_t before = renderer.reflection_probe_captures(s.probe.id()).captured_ns;
        (void)renderer.render_reflection_probe(s.probe.id());
        JAGE_CHECK(before != 0 && renderer.reflection_probe_captures(s.probe.id()).capturing);
        frames(true);
        const auto now = renderer.reflection_probe_captures(s.probe.id());
        JAGE_CHECK(all == 6 && !now.capturing && now.captured_ns > before);
        // a Flat world's origin moves everything's numbers and no probe
        jage::scene::SceneOrigin* origin = s.world.get<jage::scene::SceneOrigin>(s.world.create<jage::scene::SceneOrigin>());
        origin->space = jage::scene::WorldSpace::Flat;
        origin->ecef = {512, 0, -256};
        for (const Entity e : {s.camera, s.cube, s.probe, second}) {
            jage::schema::Vec3& at = s.world.get<jage::scene::Transform>(e)->position;
            at = {at.x - 512, at.y, at.z + 256};
        }
        s.world.advance_tick();
        frames(true);
        JAGE_CHECK(all == 0);
        dev->wait_idle();
    }
    jage::jobs::stop();
}

// Scripted captures wait for the ground in the authored grid, across render and scene origin shifts.
JAGE_TEST(probegpu, a_render_asked_for_waits_for_its_ground_and_is_made_good_once) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    struct Place { float far; double origin; bool geodetic = false; };
    for (const auto& [far, origin, geodetic] : {Place{0, 0}, Place{16384, 0}, Place{0, 16384}, Place{2048, 16384, true}}) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        rn::ReflectionProbe pr;
        pr.type = rn::ReflectionProbeType::Realtime;
        pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::IndividualFaces;
        pr.resolution = 16;
        pr.box_size = {20, 20, 20};
        pr.far_clip = 10;
        RealtimeScene s;
        JAGE_CHECK(make_realtime(renderer, s, pr, error));
        for (const Entity e : {s.camera, s.cube, s.probe}) s.world.get<jage::scene::Transform>(e)->position.x += far;
        if (geodetic) {
            const auto frame = jage::core::geo::enu_frame({0, 0, 0});
            auto& at = *s.world.get<jage::scene::SceneOrigin>(s.world.create<jage::scene::SceneOrigin>());
            at.space = jage::scene::WorldSpace::Geodetic;
            at.frame_ecef = frame.origin;
            at.ecef = jage::core::geo::from_local(frame, {origin, 0, 0});
        } else if (origin != 0) {
            jage::scene::SceneOrigin* flat = s.world.get<jage::scene::SceneOrigin>(s.world.create<jage::scene::SceneOrigin>());
            flat->space = jage::scene::WorldSpace::Flat;
            flat->ecef = {origin, 0, 0};
        }
        const float there = far + static_cast<float>(origin);
        s.world.advance_tick();
        rn::RenderSettings settings;
        settings.width = 64; settings.height = 36; settings.msaa = 1;
        settings.reflection_probe_blending = true;
        std::vector<std::uint8_t> img;
        std::uint32_t faces = 0;
        const auto frames = [&](int n) {
            faces = 0;
            for (int i = 0; i < n; ++i) { JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error)); faces += renderer.stats().probe_faces; }
        };
        frames(2);
        JAGE_CHECK(faces == 0 && renderer.wants_scene_arrivals() && renderer.render_origin().x == far);
        const rn::local_shadows::Box ground{{there - 8, -1000, -8}, {there + 8, 1000, 8}}, elsewhere{{there + 100, -1000, -8}, {there + 116, 1000, 8}};
        renderer.set_scene_arrivals({}, {}, {elsewhere, ground});
        const std::uint32_t first = renderer.render_reflection_probe(s.probe.id());
        frames(4);
        JAGE_CHECK(faces == 0 && renderer.reflection_probes_come() && !renderer.reflection_probe_finished(first));
        renderer.set_scene_arrivals({}, {}, {elsewhere});
        frames(20);
        JAGE_CHECK(faces == 6 && !renderer.reflection_probes_come() && renderer.reflection_probe_finished(first));
        // ground that is asked for while the faces are drawn
        const std::uint32_t second = renderer.render_reflection_probe(s.probe.id());
        frames(2);
        renderer.set_scene_arrivals({}, {}, {ground});
        frames(20);
        JAGE_CHECK(faces == 4 && renderer.reflection_probe_finished(second) && renderer.reflection_probes_lack());
        renderer.set_scene_arrivals({}, {}, {});
        frames(2);
        renderer.set_scene_arrivals({}, {}, {ground});
        frames(20);
        renderer.set_scene_arrivals({}, {}, {});
        const std::uint32_t drawn = faces + 2;
        frames(20);
        std::printf("    at x %.0f: %u faces make the bare capture good, %u after them\n", static_cast<double>(there), drawn, faces);
        JAGE_CHECK(drawn == 6 && faces == 0 && !renderer.reflection_probes_lack());
        // a probe asked for in its first frame, drawn whole before its world could tell of any ground
        s.world.destroy(s.probe);
        frames(1);
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
        const Entity late = add_probe(s.world, {far, 1, 0}, pr);
        (void)renderer.render_reflection_probe(late.id());
        frames(1);
        JAGE_CHECK(faces == 6);
        renderer.set_scene_arrivals({}, {}, {ground});
        frames(3);
        JAGE_CHECK(faces == 0 && renderer.reflection_probes_lack());
        renderer.set_scene_arrivals({}, {}, {});
        frames(3);
        JAGE_CHECK(faces == 6 && !renderer.reflection_probes_lack());
        dev->wait_idle();
    }
    jage::jobs::stop();
}

namespace {
// Counts what the renderer asks of a procedural source, a terrain's (`probes`) or a particle system's.
class CountedSource final : public rn::ProceduralSource {
public:
    explicit CountedSource(bool probes) : probes_(probes) {}
    std::uint32_t faces = 0, cameras = 0, recorded = 0;
    bool as_a_face = true;  // every face came at the probe's place and size
    [[nodiscard]] bool in_probes() const noexcept override { return probes_; }
    void collect(rn::Renderer&, const rn::ProceduralView& v, std::vector<rn::ProceduralDraw>&) override {
        ++(v.capture ? faces : cameras);
        const sc::Vec3 eye = v.camera.world.transform_point({0, 0, 0});
        if (v.capture) as_a_face = as_a_face && v.width == 16 && v.height == 16 && !v.primary && close(eye.x, 0) && close(eye.y, 1) && close(eye.z, 0);
    }
    void record(rn::Renderer&, const rn::ProceduralView&, std::vector<jage::rendergraph::ResourceUse>&) override { ++recorded; }

private:
    bool probes_;
};
}  // namespace

// Bug: beside the frames no first capture begins in the frame that asks for it, and one asked for by a single EveryFrame frame was forgotten in the next
JAGE_TEST(probegpu, a_first_capture_begun_for_one_frame_beside_the_frames_is_not_lost) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::IndividualFaces;
    pr.resolution = 128;
    pr.box_size = {20, 20, 20};
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.reflection_probe_blending = true;
    settings.reflection_probes_beside = settings.environment_beside = true;
    std::vector<std::uint8_t> img;
    // a game's frames, 16 ms apart
    const auto frame = [&] { JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error)); std::this_thread::sleep_for(std::chrono::milliseconds(16)); };
    for (int f = 0; f < 60; ++f) frame();
    for (int time = 1; time <= 2; ++time) {
        s.world.get<rn::ReflectionProbe>(s.probe)->refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
        s.world.advance_tick();
        frame();
        s.world.get<rn::ReflectionProbe>(s.probe)->refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        s.world.advance_tick();
        rn::ReflectionProbeReadback r;
        const std::uint32_t before = static_cast<std::uint32_t>(time) - 1;
        int frames = 1;
        for (; frames < 200 && renderer.read_reflection_probe(s.probe.id(), r) && r.update_count == before; ++frames) frame();
        std::printf("    capture %d: %s after %d frames of its fourteen\n", time, r.update_count == before + 1 ? "done" : "not done", frames);
        JAGE_CHECK(r.update_count == before + 1 && r.has_content);
    }
    for (int f = 0; f < 20; ++f) { frame(); JAGE_CHECK(renderer.stats().probe_faces == 0); }
    dev->wait_idle();
    jage::jobs::stop();
}

// A game without a call to ask with writes the probe EveryFrame for one frame and Via Scripting from the next on, and counts fourteen frames.
JAGE_TEST(probegpu, a_capture_begun_for_one_frame_ends_in_its_frames_and_is_made_good_once) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    for (const bool beside : {false, true}) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        rn::ReflectionProbe pr;
        pr.type = rn::ReflectionProbeType::Realtime;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::IndividualFaces;
        pr.resolution = 16;
        pr.box_size = {20, 20, 20};
        pr.far_clip = 10;
        RealtimeScene s;
        JAGE_CHECK(make_realtime(renderer, s, pr, error));
        s.world.destroy(s.probe);
        s.world.advance_tick();
        rn::RenderSettings settings;
        settings.width = 64; settings.height = 36; settings.msaa = 1;
        settings.reflection_probe_blending = true;
        settings.reflection_probes_beside = beside;
        std::vector<std::uint8_t> img;
        std::uint32_t faces = 0;
        const auto frames = [&](int n) {
            faces = 0;
            for (int i = 0; i < n; ++i) { JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error)); faces += renderer.stats().probe_faces; }
        };
        frames(2);
        const rn::local_shadows::Box ground{{-8, -1000, -8}, {8, 1000, 8}};
        const Entity e = add_probe(s.world, {0, 1, 0}, pr);
        const auto begin = [&](sc::Vec3 at) {
            pr.refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
            s.world.get<jage::scene::Transform>(e)->position = at;
            *s.world.get<rn::ReflectionProbe>(e) = pr;
            s.world.advance_tick();
            frames(1);
            pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
            *s.world.get<rn::ReflectionProbe>(e) = pr;
            s.world.advance_tick();
        };
        const auto picture = [&] {
            rn::ReflectionProbeReadback r;
            JAGE_CHECK(renderer.read_reflection_probe(e.id(), r));
            return r;
        };
        // beside the frames a first capture waits for its programs and for the light
        const auto until = [&](std::uint32_t updates) {
            int n = 0;
            for (; n < 600 && picture().update_count < updates; ++n) { frames(1); if (beside) std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
            return n;
        };
        renderer.set_scene_arrivals({}, {}, {ground});
        begin({0, 1, 0});
        const int first = until(1);
        const rn::ReflectionProbeReadback bare = picture();
        std::printf("    %s the frames: the first picture after %d frames\n", beside ? "beside" : "within", first + 1);
        JAGE_CHECK(bare.has_content && bare.update_count == 1 && (beside || first == 13));
        // a picture stands: the game writes its box and its blend, and none of it begins a capture
        frames(4);
        std::uint32_t written = 0;
        for (int f = 0; f < 6; ++f) {
            rn::ReflectionProbe& live = *s.world.get<rn::ReflectionProbe>(e);
            live.box_size = {20.0f + static_cast<float>(f), 20, 20};
            live.box_offset = {0, static_cast<float>(f), 0};
            live.blend_distance = 1.0f + static_cast<float>(f);
            s.world.advance_tick();
            frames(4);
            written += faces;
        }
        JAGE_CHECK(written == 0 && picture().update_count == 1 && !renderer.reflection_probes_come());
        // the ground has come, and something else stands in the picture: the old one is shown whole until the new one is done
        s.world.get<jage::scene::Transform>(s.cube)->position = {-3, 1, 0};
        s.world.advance_tick();
        renderer.set_scene_arrivals({}, {}, {});
        int good = 0;
        bool whole = true;
        for (; good < 600; ++good) {
            frames(1);
            const rn::ReflectionProbeReadback now = picture();
            if (now.update_count != 1) break;
            whole = whole && now.chain == bare.chain;
        }
        const rn::ReflectionProbeReadback filled = picture();
        std::printf("    made good after %d frames, the first picture %s until then\n", good + 1, whole ? "whole" : "not whole");
        JAGE_CHECK(whole && filled.update_count == 2 && (beside || good == 13) && chain_texel(bare, 1, 0, 0)[0] > 0.9f && chain_texel(filled, -1, 0, 0)[0] > 0.9f && chain_texel(filled, 1, 0, 0)[0] < 0.5f);
        // later cells take no third picture
        for (int cell = 0; cell < 3; ++cell) {
            renderer.set_scene_arrivals({}, {}, {ground});
            frames(3);
            const std::uint32_t coming = faces;
            renderer.set_scene_arrivals({}, {}, {});
            frames(20);
            JAGE_CHECK(coming == 0 && faces == 0);
        }
        JAGE_CHECK(picture().update_count == 2);
        // a new capture begun elsewhere while the last one is being made good
        renderer.set_scene_arrivals({}, {}, {ground});
        begin({0, 1, 0});
        (void)until(3);
        renderer.set_scene_arrivals({}, {}, {});
        frames(3);
        // beside the frames a capture begins in the frame after the one that asks for it
        JAGE_CHECK(faces == (beside ? 2u : 3u));
        begin({0, 1, 1});
        const int anew = until(4);
        const rn::ReflectionProbeReadback there = picture();
        (void)renderer.render_reflection_probe(e.id());
        (void)until(5);
        std::printf("    begun anew while a picture is made good: done after %d frames, %s\n", anew + 1, there.chain == picture().chain ? "all of it from the new place" : "not all of it from the new place");
        JAGE_CHECK(anew == 13 && there.chain == picture().chain && there.chain != filled.chain);
        dev->wait_idle();
    }
    jage::jobs::stop();
}

// A probe's faces draw the ground's source and leave the particles' out; a camera into a texture and a mirror draw both, as the frame camera.
JAGE_TEST(probegpu, a_probe_draws_the_sources_of_the_ground_and_no_particles) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 16;
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    CountedSource ground(true), particles(false);
    renderer.add_procedural_source(&ground);
    renderer.add_procedural_source(&particles);
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.stats().probe_faces == 6);
    std::printf("    the ground's source: %u faces, %u cameras; the particles': %u and %u\n", ground.faces, ground.cameras, particles.faces, particles.cameras);
    JAGE_CHECK(ground.faces == 6 && ground.as_a_face && ground.cameras == 1 && particles.faces == 0 && particles.cameras == 1 && ground.recorded == particles.recorded);
    const Entity map = s.world.create<jage::scene::Transform, rn::Camera>();
    s.world.get<jage::scene::Transform>(map)->position = {0, 1, 6};
    s.world.get<rn::Camera>(map)->target_texture.id = renderer.create_render_texture("probe-test/map", 32, 32);
    const Entity mirror = s.world.create<jage::scene::Transform, rn::PlanarReflectionProbe>();
    s.world.get<rn::PlanarReflectionProbe>(mirror)->resolution = 64;
    s.world.advance_tick();
    settings.reflection_probe_blending = true;
    settings.planar_probes = 1;
    ground = CountedSource(true);
    particles = CountedSource(false);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.stats().probe_faces == 0);
    std::printf("    with a camera into a texture and a mirror: %u views of the ground, %u of the particles\n", ground.cameras, particles.cameras);
    JAGE_CHECK(ground.cameras == 3 && particles.cameras == 3 && ground.faces == 0);
    renderer.remove_procedural_source(&ground);
    renderer.remove_procedural_source(&particles);
    dev->wait_idle();
}

// Acceptance (manual 15, "The sun and the moon in a probe"): metal in a wall's shade takes no sun from a probe, at any tier; the camera's
// sky keeps the disc. A disc of 10 degrees, so that the 64 texel faces of the low tier cannot miss it.
JAGE_TEST(probegpu, metal_in_the_shade_takes_no_sun_from_a_probe) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::TestScene ts;
    {
        jage::ecs::World meshes_only;
        JAGE_CHECK(rn::build_test_scene(renderer, meshes_only, ts, error));
    }
    rn::GpuMaterial metal, wall;
    for (int c = 0; c < 3; ++c) { metal.base_color[c] = 0.33f; wall.base_color[c] = 0.3f; }
    metal.metallic = 0.85f; metal.smoothness = 0.43f;
    wall.smoothness = 0.2f;
    renderer.bind_mesh(4301, ts.mesh_cube);
    renderer.bind_mesh(4302, ts.mesh_sphere);
    renderer.bind_material(4303, renderer.materials().add("probe-test/metal", metal, "Lit", false, false));
    renderer.bind_material(4304, renderer.materials().add("probe-test/wall", wall, "Lit", false, false));
    for (const bool disc : {false, true}) {
        rn::SkyboxMaterial sky;
        sky.shader = std::string(rn::kPhysicalSky);
        sky.floats["sun_disc"] = disc ? 1.0f : 0.0f;
        sky.floats["sun_diameter"] = 10;
        renderer.bind_skybox(disc ? 4306u : 4305u, sky);
    }
    // the ball's brightest place, or with `at_sun` the sky where the sun stands
    const auto brightest = [&](const rn::RenderSettings& s, bool disc, bool at_sun) {
        jage::ecs::World w;
        const auto thing = [&](std::uint64_t mesh, std::uint64_t material, sc::Vec3 at, sc::Vec3 size, float yaw) {
            const Entity e = w.create<jage::scene::Transform, rn::MeshRenderer>();
            *w.get<jage::scene::Transform>(e) = {at, rn::quat_from_euler_degrees(0, yaw, 0), size};
            w.get<rn::MeshRenderer>(e)->mesh.id = mesh;
            w.get<rn::MeshRenderer>(e)->material.id = material;
        };
        thing(4301, 4304, {0, -0.1f, 0}, {80, 0.2f, 80}, 0);
        thing(4301, 4304, {3.6f, 3.5f, 1.73f}, {5, 7, 0.4f}, 64.3f);  // between the sun and the ball
        thing(4302, 4303, {0, 1.1f, 0}, {2, 2, 2}, 0);
        const Entity sun = w.create<jage::scene::Transform, rn::Light>();
        w.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-33.85f, 64.33f, 0);
        w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
        w.get<rn::Light>(sun)->intensity = 100000;
        w.get<rn::Environment>(w.create<rn::Environment>())->skybox.id = disc ? 4306 : 4305;
        const Entity cam = w.create<jage::scene::Transform, rn::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {-3, 1.6f, 5};
        w.get<jage::scene::Transform>(cam)->rotation = at_sun ? rn::quat_from_euler_degrees(33.85f, -115.67f, 0) : rn::quat_from_euler_degrees(-4.9f, -30.96f, 0);
        w.get<rn::Camera>(cam)->fov = 30;
        w.get<rn::Camera>(cam)->msaa = 1;
        rn::ReflectionProbe pr;
        pr.type = rn::ReflectionProbeType::Realtime;
        pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
        pr.box_size = {60, 30, 60};
        (void)add_probe(w, {-2.6f, 3, 5}, pr);
        std::vector<float> px;
        for (int f = 0; f < 4; ++f) JAGE_CHECK(renderer.render_to_float(w, s, px, error));
        double top = 0;
        const int reach = at_sun ? 2 : 24;
        if (px.size() == std::size_t{4} * s.width * s.height)
            for (int y = -reach; y <= reach; ++y)
                for (int x = -reach; x <= reach; ++x)
                    if (x * x + y * y <= reach * reach) top = std::max(top, double(px[(std::size_t(int(s.height) / 2 + y) * s.width + std::size_t(int(s.width) / 2 + x)) * 4 + 1]));
        return top;
    };
    for (const char* tier : {"high", "medium", "low"}) {
        rn::RenderSettings s;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::quality_preset(tier), s, issues);
        JAGE_CHECK(issues.empty());
        s.width = 128; s.height = 72; s.msaa = 1; s.post = false; s.auto_exposure = false;
        s.aa_method = rn::AaMethod::None;
        s.reflection_probe_blending = true;
        const double without = brightest(s, false, false), with = brightest(s, true, false), sky = brightest(s, false, true), seen = brightest(s, true, true);
        std::printf("    %s: the ball in the shade %.4f under a sky without the disc, %.4f with it; the camera's sky %.4f and %.4f\n", tier, without, with, sky, seen);
        JAGE_CHECK(without > 0 && std::fabs(with - without) <= 0.01 * without);
        JAGE_CHECK(seen > sky);
    }
}

// Bug: with pipelines made off the frame, a capture took an unfinished pipeline as absent and kept an image without its object.
JAGE_TEST(probegpu, a_capture_waits_for_a_pipeline_the_worker_is_still_making) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 16;
    pr.box_size = {20, 20, 20};
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.reflection_probe_blending = true;
    std::vector<std::uint8_t> img;
    // every other pipeline of the frame made on the frame first
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    // the cube's new pipeline (double-sided) goes to a worker that takes a second per pipeline, as a slow driver would
    rn::GpuMaterial m;
    m.base_color[0] = 1; m.base_color[1] = 0; m.base_color[2] = 0;
    m.flags = rn::kUnlit;
    renderer.bind_material(4102, renderer.materials().add("probe-test/red-two-sided", m, "Unlit", false, true));
    renderer.set_threaded_pipelines(true, 0, 1'000'000'000);
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    const std::uint32_t id = renderer.render_reflection_probe(s.probe.id());
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error) && renderer.reflection_probe_finished(id));
    rn::ReflectionProbeReadback r;
    JAGE_CHECK(renderer.read_reflection_probe(s.probe.id(), r) && r.update_count == 1);
    const std::array<float, 3> towards_cube = chain_texel(r, 1, 0, 0);
    std::printf("    +x %.3f %.3f %.3f, updates %u, made late %llu\n", double(towards_cube[0]), double(towards_cube[1]), double(towards_cube[2]), r.update_count, static_cast<unsigned long long>(renderer.threaded_pipelines_late()));
    JAGE_CHECK(towards_cube[0] > 0.9f && towards_cube[1] < 0.05f);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// A material form no frame drew before (Lit with emission, bound in play): with pipelines off the frame its stages and pipeline are made on the worker, its object waits, the frame makes neither.
JAGE_TEST(probegpu, a_material_form_new_in_play_has_its_stages_and_pipeline_made_off_the_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Baked;
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    // the same scene without the cube, then with it: the pixels the cube covers
    RealtimeScene without;
    JAGE_CHECK(make_realtime(renderer, without, pr, error));
    without.world.destroy(without.cube);
    std::vector<std::uint8_t> empty, img;
    JAGE_CHECK(renderer.render_to_image(without.world, settings, empty, error));
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    const auto covered = [&](const std::vector<std::uint8_t>& a) {
        std::size_t n = 0;
        for (std::size_t i = 0; i + 3 < a.size() && a.size() == empty.size(); i += 4)
            for (std::size_t c = 0; c < 3; ++c) if (std::abs(int(a[i + c]) - int(empty[i + c])) > 8) { ++n; break; }
        return n;
    };
    const std::size_t cube = covered(img);
    rn::GpuMaterial m;
    m.base_color[0] = 0.2f; m.base_color[1] = 0.4f; m.base_color[2] = 0.6f;
    m.emission_color[0] = 1; m.emission_color[3] = 1;
    renderer.bind_material(4102, renderer.materials().add("probe-test/emissive-lit", m, "Lit", false, false));
    renderer.set_threaded_pipelines(true, 0, 200'000'000);
    const std::uint64_t self = jage::platform::current_thread_id();
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    const std::size_t waiting = covered(img);
    std::uint32_t frames = 1;
    std::size_t drawn = waiting;
    const std::int64_t wait_start = jage::platform::monotonic_ns();
    for (const jage::test::HangDeadline deadline(dev->capabilities().software ? 120.0 : 60.0); drawn * 2 < cube && deadline.open();) {
        jage::platform::sleep_ns(10'000'000);
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        drawn = covered(img);
        ++frames;
    }
    const double wait_s = static_cast<double>(jage::platform::monotonic_ns() - wait_start) / 1e9;
    std::size_t on_frame = 0, on_worker = 0;
    for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
        if (o.kind != "shader" && o.kind != "pipeline") continue;
        if (o.thread != self) { ++on_worker; continue; }
        ++on_frame;
        std::printf("    made on the frame: %s %s (%s)\n", o.kind.c_str(), o.name.c_str(), o.cause.c_str());
    }
    jage::rhi::note_objects(false);
    std::printf("    cube pixels %zu, %zu while it is made, %zu after %u frames (%.2f s); %zu objects on the worker, %zu on the frame, %llu variants' stages off the frame, %llu jobs asked\n", cube, waiting, drawn, frames,
                wait_s, on_worker, on_frame, static_cast<unsigned long long>(renderer.threaded_stages_made()), static_cast<unsigned long long>(renderer.threaded_jobs_asked()));
    JAGE_CHECK(cube > 20 && waiting == 0 && drawn * 2 >= cube && frames > 1);
    JAGE_CHECK(renderer.threaded_stages_made() >= 1 && renderer.threaded_pipelines_made() >= 1);
    JAGE_CHECK(renderer.threaded_jobs_asked() >= renderer.threaded_stages_made() + renderer.threaded_pipelines_made());
    JAGE_CHECK(on_frame == 0 && on_worker >= 3);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// The same form listed and replayed by a loader first: its first draw in play still asks the worker, which takes the pipeline made ahead, builds nothing and leaves no job unfinished.
JAGE_TEST(probegpu, a_pipeline_made_ahead_and_taken_on_the_worker_leaves_no_job_unfinished) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Baked;
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    rn::GpuMaterial m;
    m.base_color[0] = 0.2f; m.base_color[1] = 0.4f; m.base_color[2] = 0.6f;
    m.emission_color[0] = 1; m.emission_color[3] = 1;
    std::string error;
    std::vector<std::uint8_t> img;
    std::vector<std::uint8_t> list;
    {
        // a census: the emissive cube drawn on the frame, every pipeline it made recorded
        jage::rhi::record_pipelines(true);
        rn::Renderer census(*dev);
        JAGE_CHECK(census.init(error));
        RealtimeScene s;
        JAGE_CHECK(make_realtime(census, s, pr, error));
        census.bind_material(4102, census.materials().add("probe-test/emissive-lit", m, "Lit", false, false));
        JAGE_CHECK(census.render_to_image(s.world, settings, img, error));
        list = jage::rhi::recorded_pipelines();
        jage::rhi::record_pipelines(false);
    }
    JAGE_CHECK(jage::rhi::replay_pipelines(*dev, list) > 0);
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    const std::size_t ahead = dev->kept_ahead();
    renderer.bind_material(4102, renderer.materials().add("probe-test/emissive-lit", m, "Lit", false, false));
    renderer.set_threaded_pipelines(true, 0, 0);
    const std::uint64_t self = jage::platform::current_thread_id();
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    std::uint32_t frames = 0;
    const jage::test::HangDeadline deadline(dev->capabilities().software ? 120.0 : 60.0);
    do {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        ++frames;
        if (renderer.threaded_jobs_unfinished() != 0) jage::platform::sleep_ns(10'000'000);
    } while ((renderer.threaded_pipelines_made() == 0 || renderer.threaded_jobs_unfinished() != 0) && deadline.open());
    std::size_t built_on_worker = 0;
    for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
        if (o.kind != "pipeline" || o.thread == self) continue;
        ++built_on_worker;
        std::printf("    built on the worker: %s (%s)\n", o.name.c_str(), o.cause.c_str());
    }
    jage::rhi::note_objects(false);
    std::printf("    %zu listed pipelines kept ahead, %zu after; %llu jobs asked, %llu pipelines made on the worker, %zu built there, %llu unfinished after %u frames\n", ahead, dev->kept_ahead(),
                static_cast<unsigned long long>(renderer.threaded_jobs_asked()), static_cast<unsigned long long>(renderer.threaded_pipelines_made()), built_on_worker,
                static_cast<unsigned long long>(renderer.threaded_jobs_unfinished()), frames);
    JAGE_CHECK(renderer.threaded_jobs_asked() >= 1 && renderer.threaded_pipelines_made() >= 1);
    JAGE_CHECK(dev->kept_ahead() < ahead && built_on_worker == 0);
    JAGE_CHECK(renderer.threaded_jobs_unfinished() == 0);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// A material form the census made for an unused material leaves its pipeline list: play asks for it, the worker makes it, no frame waits for it or makes it.
JAGE_TEST(probegpu, a_census_form_its_list_leaves_out_is_made_off_the_frame_in_play) {
    std::unique_ptr<jage::rhi::Device> census_dev = jage::test::try_create_native_device("probe-tests-census", true);
    if (!jage::test::require_graphics_device(census_dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Baked;
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    rn::GpuMaterial m;
    m.base_color[0] = 0.2f; m.base_color[1] = 0.4f; m.base_color[2] = 0.6f;
    m.emission_color[0] = 1; m.emission_color[3] = 1;
    std::string error;
    std::vector<std::uint8_t> img, everything, list;
    {
        jage::rhi::record_pipelines(true);
        rn::Renderer census(*census_dev);
        JAGE_CHECK(census.init(error));
        // the game's content binds no material; the emissive Lit sits in the store as an unused asset would
        jage::ecs::World world;
        const TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        world.get<jage::scene::Transform>(world.create(ct))->position = {0, 1, 6};
        world.advance_tick();
        (void)census.materials().add("probe-test/emissive-lit", m, "Lit", false, false);
        JAGE_CHECK(census.render_to_image(world, settings, img, error));
        JAGE_CHECK(census.census(settings, rn::ShaderCensus{}) > 0);
        everything = jage::rhi::recorded_pipelines();
        list = jage::rhi::recorded_pipelines_without(census.census_unlisted_groups());
        jage::rhi::record_pipelines(false);
    }
    census_dev.reset();
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests-play", true);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    const std::size_t replayed = jage::rhi::replay_pipelines(*dev, list);
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    renderer.bind_material(4102, renderer.materials().add("probe-test/emissive-lit", m, "Lit", false, false));
    renderer.set_threaded_pipelines(true, 0, 0);
    const std::uint64_t self = jage::platform::current_thread_id();
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    std::uint32_t frames = 0;
    std::uint64_t first_frame_made = 0;
    const jage::test::HangDeadline deadline(dev->capabilities().software ? 120.0 : 60.0);
    do {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        if (++frames == 1) first_frame_made = renderer.threaded_pipelines_made();
    } while ((renderer.threaded_pipelines_made() == 0 || renderer.threaded_jobs_unfinished() != 0) && deadline.open());
    std::size_t on_frame = 0, on_worker = 0;
    for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
        if (o.kind != "pipeline") continue;
        if (o.thread != self) { ++on_worker; continue; }
        ++on_frame;
        std::printf("    made on the frame: %s (%s)\n", o.name.c_str(), o.cause.c_str());
    }
    jage::rhi::note_objects(false);
    std::printf("    census recorded %zu pipelines, its list %zu, replayed %zu; %u frames until the form was made, %zu pipelines on the worker, %zu on the frame\n", jage::rhi::pipeline_list_size(everything),
                jage::rhi::pipeline_list_size(list), replayed, frames, on_worker, on_frame);
    JAGE_CHECK(jage::rhi::pipeline_list_size(list) < jage::rhi::pipeline_list_size(everything));
    JAGE_CHECK(first_frame_made == 0 && frames > 1 && renderer.threaded_jobs_unfinished() == 0);
    JAGE_CHECK(on_worker >= 1 && on_frame == 0);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

namespace {
// A census of a camera's world whose content holds `components`: the list it writes, and how many of post's own pipelines it holds.
std::vector<std::uint8_t> post_census(jage::rhi::Device& dev, const rn::RenderSettings& settings, std::initializer_list<const char*> components, std::size_t& post_pipelines, std::size_t& post_listed,
                                      std::size_t& post_listed_undrawn) {
    namespace r = jage::rhi;
    std::string error;
    std::vector<std::uint8_t> img;
    r::record_pipelines(true);
    rn::Renderer census(dev);
    JAGE_CHECK(census.init(error));
    jage::ecs::World world;
    const TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    world.get<jage::scene::Transform>(world.create(ct))->position = {0, 1, 6};
    world.advance_tick();
    JAGE_CHECK(census.render_to_image(world, settings, img, error));
    const std::vector<std::uint8_t> drawn = r::recorded_pipelines();
    rn::ShaderCensus content;
    content.content_known = true;
    for (const char* c : components) content.content_components.insert(c);
    JAGE_CHECK(census.census(settings, content) > 0);
    const std::vector<std::string> unlisted = census.census_unlisted_groups();
    const std::vector<std::uint8_t> written = r::merge_pipeline_lists(r::recorded_pipelines_without(unlisted), r::described_pipelines_without(unlisted));
    const std::string group = rn::post_pipeline_group();
    const std::vector<std::uint8_t> post = r::subtract_pipeline_lists(r::described_pipelines(), r::described_pipelines_without(std::span<const std::string>(&group, 1)));
    post_pipelines = r::pipeline_list_size(post);
    post_listed = post_pipelines - r::pipeline_list_size(r::subtract_pipeline_lists(post, written));
    // what of post the list holds beyond the pipelines the census frame drew (the same descriptions other passes take)
    post_listed_undrawn = r::pipeline_list_size(r::subtract_pipeline_lists(r::subtract_pipeline_lists(post, r::subtract_pipeline_lists(post, written)), drawn));
    std::vector<std::uint8_t> list = r::pipeline_list_with_features(written, census.census_listed_features());
    r::record_pipelines(false);
    return list;
}
void set_cameras(jage::ecs::World& world, bool post, rn::ExposureMode exposure) {
    jage::ecs::Query q(world, jage::ecs::QueryDesc{{jage::ecs::type_id<rn::Camera>()}, {}, {}, {}, false});
    for (jage::ecs::ChunkView& v : q.chunks()) for (rn::Camera& c : v.get<rn::Camera>()) { c.post_processing = post; c.exposure_mode = exposure; }
}
std::size_t pipelines_on_thread(std::uint64_t thread, bool& any_post) {
    std::size_t n = 0;
    for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
        if ((o.kind != "pipeline" && o.kind != "compute pipeline") || o.thread != thread) continue;
        std::printf("    made on the frame: %s (%s)\n", o.name.c_str(), o.cause.c_str());
        if (o.name.starts_with("fullscreen-") || o.name.starts_with("renderer-exposure")) any_post = true;
        ++n;
    }
    return n;
}
}  // namespace

// A game whose content holds a camera lists post-processing's own pipelines and draws post in every shown frame, the first included.
JAGE_TEST(probegpu, a_feature_the_content_holds_is_listed_and_in_the_first_shown_frame) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> census_dev = jage::test::try_create_native_device("probe-tests-census", true);
    if (!jage::test::require_graphics_device(census_dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    std::size_t post_pipelines = 0, post_listed = 0, post_undrawn = 0;
    const std::vector<std::uint8_t> list = post_census(*census_dev, settings, {"Camera"}, post_pipelines, post_listed, post_undrawn);
    census_dev.reset();
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("probe-tests-play", true);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    (void)r::replay_pipelines(*dev, list);
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Baked;
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    set_cameras(s.world, true, rn::ExposureMode::Fixed);
    std::vector<std::uint8_t> img;
    // the start's hidden frames, then the shown ones off the frame
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    const std::uint32_t hidden_post = renderer.stats().post_passes;
    renderer.set_threaded_pipelines(true, 0, 0);
    const std::uint64_t off_frame_before = r::lazy_pipelines_made_off_frame();
    std::uint32_t shown_without = 0;
    for (int f = 0; f < 4; ++f) {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        if (renderer.stats().post_passes == 0) ++shown_without;
    }
    const std::uint64_t off_frame = r::lazy_pipelines_made_off_frame() - off_frame_before;
    std::printf("    post's own pipelines %zu, %zu listed; hidden frame %u post passes, %u of 4 shown frames without post, %llu made off the frame\n", post_pipelines, post_listed,
                hidden_post, shown_without, static_cast<unsigned long long>(off_frame));
    JAGE_CHECK(post_pipelines > 0 && post_listed == post_pipelines && hidden_post > 0);
    JAGE_CHECK(shown_without == 0 && off_frame == 0);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// A game whose content holds no camera lists none of post's own pipelines; post-processing first turned on in play has only the pipelines its
// frame binds made on the lazy pipelines' worker, and none on the frame thread.
JAGE_TEST(probegpu, a_feature_first_turned_on_in_play_has_only_its_used_pipelines_made_off_the_frame) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> census_dev = jage::test::try_create_native_device("probe-tests-census", true);
    if (!jage::test::require_graphics_device(census_dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    std::size_t post_pipelines = 0, post_listed = 0, post_undrawn = 0;
    const std::vector<std::uint8_t> list = post_census(*census_dev, settings, {}, post_pipelines, post_listed, post_undrawn);
    census_dev.reset();
    std::vector<std::string> features;
    JAGE_CHECK(r::pipeline_list_features(list, features));
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("probe-tests-play", true);
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    (void)r::replay_pipelines(*dev, list);
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Baked;
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    set_cameras(s.world, false, rn::ExposureMode::Fixed);
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    renderer.set_threaded_pipelines(true, 0, 0);
    set_cameras(s.world, true, rn::ExposureMode::Fixed);
    const std::uint64_t self = jage::platform::current_thread_id();
    const std::uint64_t off_frame_before = r::lazy_pipelines_made_off_frame();
    r::note_objects(true);
    (void)r::take_noted_objects();
    std::uint32_t frames = 0, first_post_passes = 0;
    const jage::test::HangDeadline deadline(dev->capabilities().software ? 120.0 : 60.0);
    do {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        if (++frames == 1) first_post_passes = renderer.stats().post_passes;
    } while (renderer.stats().post_passes == 0 && deadline.open());
    bool post_on_frame = false;
    (void)pipelines_on_thread(self, post_on_frame);
    r::note_objects(false);
    const std::uint64_t off_frame = r::lazy_pipelines_made_off_frame() - off_frame_before;
    std::printf("    post's own pipelines %zu, %zu listed without a camera, %zu of them not drawn by the census frame; in play post from frame %u, %llu made off the frame, post's on the frame %d\n", post_pipelines, post_listed, post_undrawn, frames,
                static_cast<unsigned long long>(off_frame), post_on_frame ? 1 : 0);
    JAGE_CHECK(post_pipelines > 0 && post_listed < post_pipelines && post_undrawn == 0);
    JAGE_CHECK(std::find(features.begin(), features.end(), rn::post_pipeline_group()) == features.end());
    JAGE_CHECK(first_post_passes == 0 && frames > 1 && renderer.stats().post_passes > 0);
    JAGE_CHECK(off_frame >= 1 && off_frame < post_pipelines && !post_on_frame);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// One of a feature's own pipelines the device refuses keeps only its own pass out: auto exposure falls back to the camera's exposure,
// post-processing goes on in every frame, and one Error names the pipeline.
JAGE_TEST(probegpu, a_refused_pipeline_keeps_only_its_own_pass_out) {
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("probe-tests-play", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    struct Errors {
        jage::core::DiagnosticSink previous = nullptr;
        void* previous_user = nullptr;
        int named = 0;
        Errors() { previous = jage::core::diagnostic_sink(&previous_user); jage::core::set_diagnostic_sink(&Errors::sink, this); }
        ~Errors() { jage::core::set_diagnostic_sink(previous, previous_user); }
        Errors(const Errors&) = delete;
        Errors& operator=(const Errors&) = delete;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            auto* self = static_cast<Errors*>(user);
            if (d.severity == jage::core::Severity::Error && d.message.find("renderer-exposure-reduce") != std::string_view::npos) ++self->named;
            if (self->previous != nullptr) self->previous(d, self->previous_user);
        }
    } errors;
    r::refuse_lazy_pipelines("renderer-exposure-reduce");
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Baked;
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.auto_exposure = true;
    settings.exposure_metering = rn::ExposureMeteringMode::Histogram;
    set_cameras(s.world, true, rn::ExposureMode::Auto);
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    renderer.set_threaded_pipelines(true, 0, 0);
    std::uint32_t with_post = 0, histograms = 0;
    for (int f = 0; f < 6; ++f) {
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        if (renderer.stats().post_passes > 0) ++with_post;
        if (renderer.stats().exposure_histogram) ++histograms;
    }
    r::refuse_lazy_pipelines({});
    std::printf("    refused renderer-exposure-reduce: %u of 6 frames with post, %u with the histogram, %d Errors naming it\n", with_post, histograms, errors.named);
    JAGE_CHECK(with_post == 6 && histograms == 0 && errors.named == 1);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// Generic shadow casters (renderer-shadow, renderer-shadow-packed, clip forms) first drawn in play build off the frame without stalling,
// and the sun shadow cache redraws its skipped tile once the shadow pipeline is ready.
JAGE_TEST(probegpu, generic_shadow_pipeline_new_in_play_builds_off_the_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    ProbeScene s;
    JAGE_CHECK(make_scene(renderer, s, error));
    rn::GpuMaterial floor_m;
    floor_m.smoothness = 0.0f;
    floor_m.base_color[0] = floor_m.base_color[1] = floor_m.base_color[2] = 0.85f;
    renderer.bind_material(4002, renderer.materials().add("probe-test/shadow-floor", floor_m, "Lit", false, false));
    s.world.get<rn::MeshRenderer>(s.plane)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    const TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const Entity sun = s.world.create(lt);
    s.world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-45.0f, 0.0f, 0.0f);
    rn::Light* l = s.world.get<rn::Light>(sun);
    l->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*l, 2.0f);
    l->shadows = true;
    const Entity lamp = s.world.create(lt);
    s.world.get<jage::scene::Transform>(lamp)->position = {0.0f, 4.0f, 2.0f};
    rn::Light* pl = s.world.get<rn::Light>(lamp);
    pl->kind = rn::LightKind::Point;
    pl->range = 12.0f;
    rn::set_reference_intensity(*pl, 8.0f);
    pl->shadows = true;
    const TypeId mt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const Entity caster = s.world.create(mt);
    s.world.get<jage::scene::Transform>(caster)->position = {0.0f, 2.0f, 2.0f};
    s.world.get<jage::scene::Transform>(caster)->scale = {2.0f, 2.0f, 2.0f};
    rn::MeshRenderer* cmr = s.world.get<rn::MeshRenderer>(caster);
    cmr->mesh.id = 4003; cmr->material.id = 4002;
    cmr->shadow_casting_mode = rn::ShadowCastingMode::Off;
    renderer.bind_mesh(4003, s.ts.mesh_cube);
    s.world.advance_tick();
    rn::RenderSettings settings;
    settings.width = kSize; settings.height = kSize; settings.msaa = 1;
    settings.shadows = true;
    settings.depth_normals_prepass = true;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    JAGE_CHECK(renderer.stats().shadow_draws == 0);
    const auto center_luma = [](const std::vector<std::uint8_t>& rgba) {
        const std::array<float, 3> c = pixel(rgba, kSize / 2, kSize / 2);
        return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    };
    const float lit_luma = center_luma(img);
    // enable shadow casting on the cube and bind a fresh Lit variant (emission) so shadow, depth-normals and forward are all cold
    rn::GpuMaterial cold_m;
    cold_m.base_color[0] = 0.8f; cold_m.base_color[1] = 0.6f; cold_m.base_color[2] = 0.4f;
    cold_m.emission_color[0] = 0.5f; cold_m.emission_color[3] = 1.0f;
    renderer.bind_material(4004, renderer.materials().add("probe-test/shadow-cold", cold_m, "Lit", false, false));
    rn::MeshRenderer* cmr2 = s.world.get<rn::MeshRenderer>(caster);
    cmr2->material.id = 4004;
    cmr2->shadow_casting_mode = rn::ShadowCastingMode::On;
    s.world.advance_tick();
    renderer.set_threaded_pipelines(true, 0, 150'000'000);
    const std::uint64_t self = jage::platform::current_thread_id();
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    const std::int64_t t0 = jage::platform::monotonic_ns();
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    const double first_ms = static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e6;
    const float pending_luma = center_luma(img);
    std::size_t on_frame = 0;
    bool dummy = false;
    on_frame += pipelines_on_thread(self, dummy);
    std::uint32_t frames = 1, pending_local_redraws = 0, arrived_local_redraws = 0, pending_frames = 0;
    bool shadow_arrived = false;
    const std::uint32_t local_atlas_before = renderer.stats().local_shadow_atlas;
    for (const jage::test::HangDeadline deadline; (renderer.threaded_pipelines_made() == 0 || renderer.threaded_jobs_unfinished() > 0) && deadline.open();) {
        jage::platform::sleep_ns(10'000'000);
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        on_frame += pipelines_on_thread(self, dummy);
        const rn::RenderStats& st = renderer.stats();
        if (!shadow_arrived && st.shadow_draws > 0) shadow_arrived = true;
        if (!shadow_arrived) {
            ++pending_frames;
            pending_local_redraws += st.local_shadow_views_rendered;
        } else {
            arrived_local_redraws += st.local_shadow_views_rendered;
        }
        ++frames;
    }
    // one more static frame so both sun and local shadow caches redraw once the shadow pipeline lands
    JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
    arrived_local_redraws += renderer.stats().local_shadow_views_rendered;
    on_frame += pipelines_on_thread(self, dummy);
    const float shadowed_luma = center_luma(img);
    jage::rhi::note_objects(false);
    std::printf("    first frame %.2f ms, luma lit %.3f -> pending %.3f -> shadowed %.3f (frame %u), pending frames %u (local redraws %u), arrived local redraws %u, on frame thread %zu, worker made %llu, late %llu\n",
                first_ms, static_cast<double>(lit_luma), static_cast<double>(pending_luma), static_cast<double>(shadowed_luma), frames, pending_frames, pending_local_redraws, arrived_local_redraws, on_frame,
                static_cast<unsigned long long>(renderer.threaded_pipelines_made()),
                static_cast<unsigned long long>(renderer.late_pipelines()));
    JAGE_CHECK(on_frame == 0 && renderer.threaded_pipelines_made() >= 2 && renderer.late_pipelines() == 0);
    JAGE_CHECK(pending_frames > 0 && pending_local_redraws == 0 && arrived_local_redraws == 6 && renderer.stats().local_shadow_atlas == local_atlas_before);
    JAGE_CHECK(lit_luma > 0.15f && pending_luma > lit_luma * 0.8f && shadowed_luma < lit_luma * 0.5f);
    (void)jage::test::timing_bound("probegpu shadow pipeline off-frame first frame", jage::test::Bound::Below, 120.0, "ms", [&] { return first_ms; });
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// Renderer-owned pipelines (environment bake, low-tier sky map, cluster cull, occlusion, GPU cull, depth pyramid, AO, contact shadows, TAA, decals, light shafts) first used in play build off the frame.
JAGE_TEST(probegpu, renderer_passes_new_in_play_build_off_the_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("probe-tests", true);
    if (!jage::test::require_graphics_device(dev, "reflection probes")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::AmbientOcclusionSettings ao_s;
    ao_s.max_form = rn::AmbientOcclusionForm::Full;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao_s));
    rn::DecalSettings dec_s;
    dec_s.technique = rn::DecalSettings::Technique::ScreenSpace;
    renderer.add_feature(std::make_unique<rn::DecalFeature>(dec_s));
    rn::ReflectionProbe pr;
    pr.type = rn::ReflectionProbeType::Baked;
    RealtimeScene s;
    JAGE_CHECK(make_realtime(renderer, s, pr, error));
    rn::GpuMaterial lit_m;
    lit_m.base_color[0] = 0.7f; lit_m.base_color[1] = 0.7f; lit_m.base_color[2] = 0.7f;
    renderer.bind_material(4102, renderer.materials().add("probe-test/passes-lit", lit_m, "Lit", false, false));
    const TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const Entity sun = s.world.create(lt);
    s.world.get<jage::scene::Transform>(sun)->rotation = {0.35f, 0.25f, 0.0f, 0.90f};
    s.world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    s.world.get<rn::Light>(sun)->intensity = 3.0f;
    s.world.get<rn::Light>(sun)->shadows = true;
    for (int i = 0; i < 2; ++i) {
        const Entity pt = s.world.create(lt);
        s.world.get<jage::scene::Transform>(pt)->position = {static_cast<float>(i * 2 - 1), 1.5f, 1.0f};
        rn::Light* pl = s.world.get<rn::Light>(pt);
        pl->kind = rn::LightKind::Point;
        pl->range = 10.0f;
        pl->intensity = 4.0f;
    }
    const TypeId dt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::DecalProjector>()};
    const Entity dec = s.world.create(dt);
    s.world.get<jage::scene::Transform>(dec)->position = {3, 1, 0};
    rn::GpuDecalMaterial dm;
    dm.base_color[0] = 0.2f; dm.base_color[1] = 0.8f; dm.base_color[2] = 0.2f;
    const std::uint32_t dmat = renderer.decal_materials().add("probe-test/decal", dm);
    renderer.bind_decal_material(4109, dmat);
    s.world.get<rn::DecalProjector>(dec)->material.id = 4109;
    const TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
    const Entity env_e = s.world.create(et);
    rn::SkyboxMaterial phys;
    phys.shader = std::string(rn::kPhysicalSky);
    renderer.bind_skybox(4110, phys);
    s.world.get<rn::Environment>(env_e)->skybox.id = 4110;
    s.world.advance_tick();
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.msaa = 1;
    settings.shadows = true;
    settings.depth_normals_prepass = true;
    settings.cull_stage = rn::CullStage::Gpu;
    settings.occlusion = rn::Occlusion::On;
    settings.contact_shadows = rn::ContactShadowsTier::Medium;
    settings.aa_method = rn::AaMethod::Temporal;
    settings.ambient_occlusion = rn::AmbientOcclusionForm::Full;
    settings.water_weather_tier = rn::WaterWeatherTier::Low;
    settings.sky_gpu_tables = true;
    settings.light_shafts = true;
    // turn off-frame pipelines on BEFORE the first frame (simulating cold play before background replay finishes)
    const std::uint64_t errors_before = jage::core::diagnostic_counts().error;
    renderer.set_threaded_pipelines(true, 0, 0);
    const std::uint64_t self = jage::platform::current_thread_id();
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    std::vector<std::uint8_t> img;
    std::size_t on_frame = 0;
    bool dummy = false;
    bool saw_env = false, saw_cluster = false, saw_sky_map = false, saw_cull = false, saw_occ = false, saw_ao = false, saw_contact = false, saw_shadow = false;
    // software adapters (WARP, lavapipe) JIT-compile pipelines lazily in wait_idle(); hardware adapters keep the 60 s hang guard
    const double hang_seconds = dev->capabilities().software ? 240.0 : 60.0;
    const std::int64_t wait_start = jage::platform::monotonic_ns();
    std::uint32_t frames = 0;
    for (const jage::test::HangDeadline deadline(hang_seconds); deadline.open();) {
        ++frames;
        JAGE_CHECK(renderer.render_to_image(s.world, settings, img, error));
        on_frame += pipelines_on_thread(self, dummy);
        const rn::RenderStats& st = renderer.stats();
        if (st.environment_baked) saw_env = true;
        if (st.cluster_cull) saw_cluster = true;
        if (st.sky_map_baked) saw_sky_map = true;
        if (st.gpu_cull) saw_cull = true;
        if (st.occlusion) saw_occ = true;
        if (st.ambient_occlusion != rn::AmbientOcclusionForm::Off) saw_ao = true;
        if (st.contact_shadows != rn::ContactShadowsTier::Off) saw_contact = true;
        if (st.shadow_draws > 0) saw_shadow = true;
        if (saw_env && saw_cluster && saw_sky_map && saw_cull && saw_occ && saw_ao && saw_contact && saw_shadow && st.draws > 0 && renderer.threaded_jobs_unfinished() == 0) break;
        jage::platform::sleep_ns(10'000'000);
    }
    const double wait_s = static_cast<double>(jage::platform::monotonic_ns() - wait_start) / 1e9;
    jage::rhi::note_objects(false);
    std::printf("    on frame thread %zu, env %d, cluster %d, sky_map %d, cull %d, occ %d, ao %d, contact %d, shadow %d, draws %u, late %llu, unfinished %llu (%.2f s, %u frames, software %d)\n",
                on_frame, saw_env ? 1 : 0, saw_cluster ? 1 : 0, saw_sky_map ? 1 : 0, saw_cull ? 1 : 0, saw_occ ? 1 : 0, saw_ao ? 1 : 0, saw_contact ? 1 : 0,
                saw_shadow ? 1 : 0, renderer.stats().draws,
                static_cast<unsigned long long>(renderer.late_pipelines()),
                static_cast<unsigned long long>(renderer.threaded_jobs_unfinished()),
                wait_s, frames, dev->capabilities().software ? 1 : 0);
    const std::uint64_t errors_during = jage::core::diagnostic_counts().error - errors_before;
    JAGE_CHECK(errors_during == 0 && on_frame == 0 && saw_env && saw_cluster && saw_sky_map && saw_cull && saw_occ && saw_ao && saw_contact && saw_shadow && renderer.stats().draws > 0 && renderer.late_pipelines() == 0 && renderer.threaded_jobs_unfinished() == 0);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

namespace {
void put_file(const std::string& file, const std::string& text) {
    JAGE_CHECK(jage::platform::create_directories(std::string(jage::platform::parent_path(file))));
    JAGE_CHECK(jage::platform::write_text(file, text));
}
void add_project_member(const std::string& dir, const std::string& member) {
    std::string text;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(dir, "project.json"), text));
    const std::size_t at = text.find("\"settings\"");
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    text.insert(at, member + ",\n  ");
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(dir, "project.json"), text));
}
}  // namespace

// The census content scan tells which light forms a build needs: the effects anywhere in the content, the sun's shadow, and a scene that has a light and none of the effects.
JAGE_TEST(probes, the_census_content_scan_tells_the_light_effects_its_scenes_and_code_reach) {
    namespace pf = jage::platform;
    const jage::test::TempDir tmp("census-light-scan", false);
    const char* lamp = R"({"components":{"Light":{"kind":"Point"}}})";
    const char* sun = R"({"components":{"Light":{"kind":"Directional"}}})";
    const char* shadowless = R"({"components":{"Light":{"kind":"Directional","shadows":false}}})";
    const char* cookie = R"({"components":{"Light":{"kind":"Spot","cookie":"00000000000000ab"}}})";
    const char* no_cookie = R"({"components":{"Light":{"kind":"Spot","cookie":"0000000000000000"}}})";
    const char* mirror = R"({"components":{"PlanarReflectionProbe":{}}})";
    struct Case { const char* name; std::vector<const char*> cellar, yard; const char* prefab; std::vector<const char*> code; bool effects, sun, plain, penumbra; };
    const Case cases[] = {
        {"lamps", {lamp}, {lamp}, "", {}, false, false, true, false},
        {"a cookie that names nothing", {no_cookie}, {}, "", {}, false, false, true, false},
        {"a sun in one scene", {lamp}, {sun}, "", {}, false, true, true, false},
        {"a sun without a shadow", {lamp}, {shadowless}, "", {}, false, false, true, false},
        {"whose shadow code switches", {lamp}, {shadowless}, "", {"static ref Light Sun() => ref sun;", "Scene.Sun().shadows = night;"}, false, true, true, false},
        {"whose shadow an override switches", {lamp}, {shadowless}, R"({"prefab":{"overrides":{"Light/shadows":true}}})", {}, false, true, true, false},
        {"a cookie in one scene", {lamp}, {lamp, cookie}, "", {}, true, false, true, false},
        {"a cookie in every scene", {cookie}, {lamp, cookie}, "", {}, true, false, false, false},
        {"a mirror beside the lamp", {lamp, mirror}, {}, "", {}, true, false, false, false},
        {"a prefab's cookie", {lamp}, {}, cookie, {}, true, false, true, false},
        {"a prefab's sun", {lamp}, {}, sun, {}, false, true, true, false},
        {"code that adds a mirror", {lamp}, {}, "", {"world.Add<PlanarReflectionProbe>(floor);"}, true, false, true, false},
        {"code of two files that sets a cookie", {lamp}, {}, "", {"static ref Light Torch() => ref torch;", "Hand.Torch().Cookie = pattern;"}, true, false, true, false},
        {"code that sets a profile of its own", {lamp}, {}, "", {"static void Dim(ref Light l) { l.Intensity = 1; }", "player.Profile.Name = name;"}, false, false, true, false},
        {"code that makes a sun", {lamp}, {}, "", {"light.Kind = LightKind.Directional;"}, false, true, true, false},
        {"code that turns tracing on", {lamp}, {}, "", {R"(Quality.Set("reflections.traced", "full");)"}, true, false, true, false},
        {"code that turns the penumbra on", {lamp}, {}, "", {R"(Quality.Set("shadows.penumbra", "high");)"}, false, false, true, true},
        {"code that sets another key", {lamp}, {}, "", {R"(Quality.Set("aa.msaa", 4); Quality.SetTier(name);)"}, false, false, true, false},
        {"code that sets any key", {lamp}, {}, "", {"void Apply(string key, string value) => Quality.Set( key, value);"}, true, false, true, true},
    };
    int at = 0;
    for (const Case& c : cases) {
        const std::string dir = pf::join(tmp.path(), std::to_string(at++));
        std::string error;
        jage::scene::Project project;
        JAGE_CHECK(jage::scene::Project::create(dir, "Lights", error) && project.open(dir, error));
        for (const auto& [scene, objects] : {std::pair{"cellar", &c.cellar}, std::pair{"yard", &c.yard}}) {
            if (objects->empty()) continue;
            JAGE_CHECK(project.add_document(scene, "scene", false, false, &error));
            for (std::size_t i = 0; i < objects->size(); ++i) put_file(pf::join(dir, std::string("scenes/") + scene + "/objects/aaaaa" + static_cast<char>('b' + i) + ".json"), (*objects)[i]);
        }
        if (*c.prefab != 0) put_file(pf::join(dir, "prefabs/part.json"), c.prefab);
        for (std::size_t i = 0; i < c.code.size(); ++i) put_file(pf::join(dir, "source/Part" + std::to_string(i) + ".cs"), c.code[i]);
        rn::ShaderCensus census;
        rn::scan_census_content(project, census);
        std::printf("    %-38s effects %d, sun %d, plain scene %d, penumbra %d %s%s\n", c.name, census.light_effects, census.sun_shadow, census.plain_scene, census.penumbra_switch, census.content_unknown.c_str(), error.c_str());
        JAGE_CHECK(census.content_known && census.light_effects == c.effects && census.sun_shadow == c.sun && census.plain_scene == c.plain && census.penumbra_switch == c.penumbra);
    }
    // code nobody can read can do all of it
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(pf::join(tmp.path(), "0"), error));
    rn::ShaderCensus census;
    const std::vector<std::string> native{"libnative.dylib"};
    rn::scan_census_content(project, census, {}, {}, {}, native);
    JAGE_CHECK(!census.content_known && census.light_effects && census.sun_shadow && !census.plain_scene && census.penumbra_switch);
}

// The census content scan: a package of a dependencies row, a prefab override, a C# facade call, a world's chunks, a singleton, a field
// path and a C++ source all count; a stale file in a build output does not, and native modules or a broken file leave it unknown.
JAGE_TEST(probes, the_census_content_scan_reads_dependencies_overrides_facades_and_leaves_outputs_out) {
    namespace pf = jage::platform;
    const jage::test::TempDir tmp("census-content-scan", false);
    struct Result {
        bool known;
        std::set<std::string, std::less<>> held;
        bool sky, post, dynamic_gi;
    };
    std::vector<std::string> loaded, engine_roots, native;  // the assemblies and modules a run loads and the engine's own code folders, set by a case's fill
    const auto scan = [&](const char* name, const auto& fill) {
        const std::string dir = pf::join(pf::join(tmp.path(), name), "game");
        std::string error;
        JAGE_CHECK(pf::create_directories(pf::join(tmp.path(), name)));
        JAGE_CHECK(jage::scene::Project::create(dir, "Scan", error));
        fill(dir);
        jage::scene::Project project;
        JAGE_CHECK(project.open(dir, error));
        rn::ShaderCensus census;
        rn::scan_census_content(project, census, {}, loaded, engine_roots, native);
        loaded.clear();
        native.clear();
        engine_roots.clear();
        std::string held;
        for (const std::string& c : census.content_components) held += (held.empty() ? "" : ",") + c;
        std::printf("    %-28s known %d holds [%s] %s\n", name, census.content_known ? 1 : 0, held.c_str(), census.content_unknown.c_str());
        return Result{census.content_known, census.content_components, census.camera_sky, census.camera_post, census.dynamic_gi};
    };
    const auto cameras = [&](const char* name, const char* json, const char* source = "") {
        return scan(name, [&](const std::string& dir) {
            put_file(pf::join(dir, "prefabs/view.json"), json);
            if (*source) put_file(pf::join(dir, "source/View.cs"), source);
        });
    };
    const char* solid = R"({"components":{"Camera":{"clear_flags":"SolidColor","post_processing":false,"exposure_mode":"Fixed"},"Volume":{}}})";
    const Result ui = cameras("ui", solid);
    // Bug: an entity called "Camera" counted as a component named in data, so a flat screen's camera shipped the sky's and the post stack's pipelines.
    const Result called = cameras("called-camera", R"({"id":"aaaaab","name":"Camera","components":{"Camera":{"clear_flags":"SolidColor","post_processing":false,"exposure_mode":"Fixed"}}})");
    const Result puddle = cameras("called-water", R"({"id":"aaaaab","name":"Water","components":{"Transform":{}}})");
    const Result defaults = cameras("defaults", R"({"components":{"Camera":{}}})");
    const Result automatic = cameras("auto", R"({"components":{"Camera":{"clear_flags":"SolidColor","exposure_mode":"Auto"}}})");
    const Result mixed = cameras("mixed", R"([{"components":{"Camera":{"clear_flags":"Skybox"}}},{"components":{"Camera":{"clear_flags":"SolidColor","post_processing":true}}}])");
    const Result scripted = cameras("scripted", solid, "static void Enable(ref Camera c) { c.PostProcessing = true; }");
    const Result field = cameras("field", solid, "view.ClearFlags = flags;");
    const Result overridden = cameras("camera-override", R"({"prefab":{"overrides":{"Camera/clear_flags":"Skybox"}}})");
    // Dynamic GI counts where an environment has it on, an override or an animated field reaches it or a source names it (manual 15, "The form without a clipmap").
    const auto lit = [&](const char* name, const char* json, const char* source = "") { return cameras(name, json, source).dynamic_gi; };
    JAGE_CHECK(!ui.dynamic_gi && !lit("gi-off", R"({"singletons":{"Environment":{"dynamic_gi":false}}})") && lit("gi-on", R"({"singletons":{"Environment":{"dynamic_gi":true}}})"));
    JAGE_CHECK(lit("gi-override", R"({"prefab":{"overrides":{"Environment/dynamic_gi":true}}})") && lit("gi-animated", R"({"tracks":[{"type":"property","path":"Environment.dynamic_gi"}]})"));
    JAGE_CHECK(lit("gi-source", solid, "static void Night(ref Environment e) { e.DynamicGi = true; }") && !lit("gi-other-source", solid, "static void Night(ref Environment e) { e.AmbientIntensity = 0; }"));
    JAGE_CHECK(ui.known && ui.held.contains("Camera") && ui.held.contains("Volume") && !ui.sky && !ui.post);
    JAGE_CHECK(called.known && called.held.contains("Camera") && !called.sky && !called.post && puddle.known && !puddle.held.contains("Water"));
    JAGE_CHECK(defaults.known && defaults.sky && !defaults.post);
    JAGE_CHECK(automatic.known && !automatic.sky && automatic.post);
    JAGE_CHECK(mixed.known && mixed.sky && mixed.post);
    JAGE_CHECK(scripted.known && scripted.sky && scripted.post);
    JAGE_CHECK(field.known && field.sky && field.post);
    JAGE_CHECK(overridden.known && overridden.sky && overridden.post);
    const std::string entity = R"({"id": "aaaaab", "name": "Pond", "components": {"Water": {"kind": "Lake"}}})";
    const Result dependencies = scan("dependencies-path-row", [&](const std::string& dir) {
        put_file(pf::join(dir, "../Kit/scenes/kit/objects/aaaaab.json"), entity);
        add_project_member(dir, R"("dependencies": [{"name": "kit", "path": "../Kit"}])");
    });
    const Result overrides = scan("prefab-override", [&](const std::string& dir) {
        put_file(pf::join(dir, "scenes/main/objects/aaaaab.json"), R"({"id": "aaaaab", "name": "Pond", "prefab": {"path": "prefabs/rock", "overrides": {"Water/kind": "Lake", "ParticleEmitter/rate": 5}}, "components": {}})");
    });
    const Result facade = scan("csharp-particles-facade", [&](const std::string& dir) {
        put_file(pf::join(dir, "source/Fx.cs"), "using Jage;\npublic static class Fx { public static void Go(World w, Entity e) { var main = Particles.Main(w, e); main.Loop = true; } }\n");
    });
    const Result stale = scan("stale-build-output", [&](const std::string& dir) {
        put_file(pf::join(dir, "builds/android/stale/objects/aaaaab.json"), entity);
        put_file(pf::join(dir, "out/android/runtime.json"), "{}");
        put_file(pf::join(dir, "out/android/scenes/objects/aaaaab.json"), entity);
    });
    const Result modules = scan("native-modules", [&](const std::string& dir) {
        std::string text;
        JAGE_CHECK(pf::read_text(pf::join(dir, "project.json"), text));
        const std::size_t at = text.find("\"settings\": {");
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) text.insert(at + 13, R"( "player": { "modules": ["modules/libgame.dylib"] },)");
        JAGE_CHECK(pf::write_text(pf::join(dir, "project.json"), text));
    });
    // a world document: its chunks are entity files the scan reads, whatever a chunk is called; one that does not parse leaves the content unknown
    const auto world = [&](const char* name, const char* chunk, const std::string& object) {
        return scan(name, [&](const std::string& dir) {
            std::string text;
            JAGE_CHECK(pf::read_text(pf::join(dir, "project.json"), text));
            const std::size_t at = text.find("\"documents\": [");
            JAGE_CHECK(at != std::string::npos);
            if (at != std::string::npos) text.insert(at + 14, R"({"name": "world", "kind": "world", "path": "scenes/world", "boot": false, "persistent": false}, )");
            JAGE_CHECK(pf::write_text(pf::join(dir, "project.json"), text));
            put_file(pf::join(dir, "scenes/world/scene.json"), R"({"format": "jage-scene", "version": 4, "name": "world", "kind": "world", "singletons": {}, "objects": []})");
            put_file(pf::join(dir, std::string("scenes/world/chunks/") + chunk + "/chunk.json"), R"({"format": "jage-scene", "version": 4, "kind": "chunk", "singletons": {}, "objects": ["aaaaab"]})");
            put_file(pf::join(dir, std::string("scenes/world/chunks/") + chunk + "/objects/aaaaab.json"), object);
        });
    };
    const Result dry_world = world("world-without-water", "000_000", R"({"id": "aaaaab", "name": "Rock", "components": {"Transform": {}}})");
    const Result wet_world = world("world-with-water", "000_000", entity);
    const Result cache_chunk = world("world-chunk-named-cache", "cache", entity);
    const Result broken_world = world("world-broken-chunk", "000_000", "{ \"id\": ");
    const Result singleton = scan("singleton", [&](const std::string& dir) { put_file(pf::join(dir, "scenes/extra/scene.json"), R"({"singletons": {"Ocean": {}}, "objects": []})"); });
    const Result field_path = scan("sequence-field-path", [&](const std::string& dir) { put_file(pf::join(dir, "assets/tide.sequence.json"), R"({"tracks": [{"type": "property", "path": "WakeEmitter.width"}]})"); });
    const Result native_source = scan("cpp-source", [&](const std::string& dir) { put_file(pf::join(dir, "source/pond.cpp"), "void add(World& w, Entity e) { w.add<Water>(e); }\n"); });
    // the project's own assembly is what its compile list names: a source outside the root or in a folder the walk leaves out is read,
    // a library that is not the engine's makes the content unknown, and so does an assembly without a list
    const auto compiled = [&](const char* name, const char* source, const char* library, bool emit = true) {
        return scan(name, [&](const std::string& dir) {
            const std::string engine = pf::join(dir, "../engine/csharp/bin");
            put_file(pf::join(dir, "source/Scan.csproj"), "<Project />\n");
            put_file(pf::join(engine, "Jage.Runtime.dll"), "engine\n");
            put_file(pf::join(dir, source), "public static class Sea { public static void Fill(World w, Entity e) { w.Add<Ocean>(e); } }\n");
            std::string list = "project " + pf::join(dir, "source/Scan.csproj") + "\nwriter jage-compile-inputs-1\n" + (emit ? "emit true\n" : "emit false\n") + "compile " + pf::join(dir, source) + "\nreference " + pf::join(engine, "Jage.Runtime.dll") + "|\n";
            if (*library) {
                put_file(pf::join(dir, library), "library\n");
                list += "reference " + pf::join(dir, library) + "|\n";
            }
            put_file(pf::join(dir, "cache/code/compile/Scan.inputs"), list);
            loaded = {pf::join(dir, "cache/code/csharp/out/Scan.dll")};
            engine_roots = {engine};
        });
    };
    const Result outside_source = compiled("source-outside-the-root", "../shared/Sea.cs", "");
    const Result left_out_folder = compiled("source-in-a-builds-folder", "source/builds/Sea.cs", "");
    const Result library = compiled("prebuilt-library", "source/Sea.cs", "libs/Extra.dll");
    const Result no_emit = compiled("no-generator-output", "source/Sea.cs", "", false);
    // below the project folder a folder called cache or builds is content, as the asset database reads it
    const Result deep_cache = scan("cache-folder-below-assets", [&](const std::string& dir) { put_file(pf::join(dir, "assets/cache/builds/objects/aaaaab.json"), entity); });
    const Result no_list = scan("own-assembly-without-list", [&](const std::string& dir) { loaded = {pf::join(dir, "cache/code/csharp/out/Scan.dll")}; });
    const Result foreign_code = scan("foreign-assembly", [&](const std::string& dir) { loaded = {pf::join(dir, "../elsewhere/Game.dll")}; });
    const Result own_module = scan("own-native-module", [&](const std::string& dir) { native = {pf::join(dir, "cache/code/native/libgame.dylib")}; });
    const Result named_in_data = scan("type-name-in-data", [&](const std::string& dir) { put_file(pf::join(dir, "assets/spawn.json"), R"({"rows": [{"adds": "WaterExcluder"}]})"); });
    const Result stage = scan("world-stage", [&](const std::string& dir) { put_file(pf::join(dir, "water/stage.txt"), "horizon\n"); });
    JAGE_CHECK(outside_source.known && outside_source.held.contains("Ocean"));
    JAGE_CHECK(left_out_folder.known && left_out_folder.held.contains("Ocean"));
    JAGE_CHECK(!library.known && !no_list.known && !foreign_code.known && !own_module.known && !no_emit.known);
    JAGE_CHECK(deep_cache.known && deep_cache.held.contains("Water"));
    JAGE_CHECK(named_in_data.known && named_in_data.held.contains("WaterExcluder"));
    JAGE_CHECK(!stage.known);
    JAGE_CHECK(dry_world.known && !dry_world.held.contains("Water"));
    JAGE_CHECK(wet_world.known && wet_world.held.contains("Water"));
    JAGE_CHECK(cache_chunk.known && cache_chunk.held.contains("Water"));
    JAGE_CHECK(!broken_world.known);
    JAGE_CHECK(singleton.known && singleton.held.contains("Ocean"));
    JAGE_CHECK(field_path.known && field_path.held.contains("WakeEmitter"));
    JAGE_CHECK(native_source.known && native_source.held.contains("Water"));
    JAGE_CHECK(dependencies.known && dependencies.held.contains("Water"));
    JAGE_CHECK(overrides.known && overrides.held.contains("Water") && overrides.held.contains("ParticleEmitter"));
    JAGE_CHECK(facade.known && facade.held.contains("ParticleEmitter"));
    JAGE_CHECK(stale.known && !stale.held.contains("Water"));
    JAGE_CHECK(!modules.known);
}

// Bug: a shipping build's census listed the components of the development scenes and the prefabs it leaves out, a package's among them.
JAGE_TEST(probes, the_census_content_scan_passes_over_what_the_build_leaves_out) {
    namespace pf = jage::platform;
    const jage::test::TempDir tmp("census-left-out", false);
    const std::string dir = pf::join(tmp.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "LeftOut", error));
    put_file(pf::join(tmp.path(), "Kit/package.json"), R"({"name":"kit","version":"1.0","assets":"assets","licence":"MIT"})");
    put_file(pf::join(tmp.path(), "Kit/assets/rain.json"), R"({"components": {"ParticleEmitter": {}}})");
    put_file(pf::join(dir, "scenes/greybox/objects/aaaaab.json"), R"({"id": "aaaaab", "name": "Pond", "components": {"Water": {"kind": "Lake"}}})");
    put_file(pf::join(dir, "assets/dev/fog.json"), R"({"components": {"Volume": {}}})");
    put_file(pf::join(dir, "assets/dev-kept.json"), R"({"components": {"Camera": {}}})");
    add_project_member(dir, R"("packages": [{"name": "kit", "version": "1.0", "path": "../Kit"}])");
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    rn::ShaderCensus whole, shipped;
    rn::scan_census_content(project, whole);
    rn::scan_census_content(project, shipped, jage::scene::LeftOutFiles{{"assets/dev/fog.json", "assets/kit/rain.json", "scenes/greybox/"}});
    std::printf("    whole %zu components, left out %zu %s\n", whole.content_components.size(), shipped.content_components.size(), whole.content_unknown.c_str());
    for (const char* c : {"Water", "ParticleEmitter", "Volume"}) JAGE_CHECK(whole.content_components.contains(c) && !shipped.content_components.contains(c));
    JAGE_CHECK(whole.content_known && shipped.content_known && shipped.content_components.contains("Camera"));
}

// Every engine C# facade that adds a census component through a module reference is in the scan's facade table.
JAGE_TEST(probes, every_runtime_facade_that_adds_a_census_component_is_in_the_scan_table) {
    namespace pf = jage::platform;
    const std::string folder = pf::join(JAGE_SOURCE_ROOT, "csharp/Jage.Runtime");
    std::vector<pf::FileInfo> files;
    JAGE_CHECK(pf::list_directory(folder, files));
    std::size_t checked = 0;
    for (const pf::FileInfo& f : files) {
        if (!f.name.ends_with(".cs")) continue;
        std::string text;
        JAGE_CHECK(pf::read_text(pf::join(folder, f.name), text));
        for (const std::string& c : rn::shader_census_components()) {
            if (text.find("ModuleRef<" + c + ">") == std::string::npos) continue;
            bool covered = false;
            for (const rn::CensusFacade& fc : rn::census_facades())
                if ((text.find("class " + std::string(fc.facade)) != std::string::npos || text.find("Module " + std::string(fc.facade) + "(World ") != std::string::npos) && std::find(fc.components.begin(), fc.components.end(), c) != fc.components.end()) covered = true;
            if (!covered) std::printf("    %s adds %s through a facade the scan's table lacks\n", f.name.c_str(), c.c_str());
            JAGE_CHECK(covered);
            ++checked;
        }
    }
    std::printf("    %zu facade components checked\n", checked);
    JAGE_CHECK(checked > 0);
}

// `jage probe bake`: faces land in assets/main/ReflectionProbe-0.exr, rebaking writes the same bytes
JAGE_TEST(probecli, bake_writes_deterministic_assets) {
    if (!jage::test::require_native_backend("reflection probes")) return;
    const jage::test::TempDir dir_tmp_1("probe-bake", false);
    const std::string& dir = dir_tmp_1.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ProbeBake", error));
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
    rn::link_renderer_components();
    jage::scene::Entity& e = doc.create("Probe", {});
    jage::core::json::Value tr, probe;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "position": [0, 1, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] })", tr, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "type": "Baked", "resolution": 16, "hdr": true })", probe, perr));
    e.components["Transform"] = tr;
    e.components["ReflectionProbe"] = probe;
    JAGE_CHECK(doc.save());
    p::ProcessResult res;
    const std::string_view bake[] = {"probe", "bake", dir, "main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res));
    const std::string file = p::join(dir, "assets/main/ReflectionProbe-0.exr");
    std::vector<std::uint8_t> once, twice;
    JAGE_CHECK(p::read_file(file, once) && res.stdout_text.find("1 probes baked, 1 referenced") != std::string::npos);
    jage::assets::Image img;
    JAGE_CHECK(jage::assets::decode_image(once, img, error) && img.width == 96 && img.height == 16);
    jage::scene::Document after;
    JAGE_CHECK(after.load(scene_dir(project, "main"), issues));
    const jage::scene::Entity* pe = after.find_name("Probe");
    JAGE_CHECK(pe != nullptr && pe->components.at("ReflectionProbe").find("baked_texture") != nullptr && !pe->components.at("ReflectionProbe").find("baked_texture")->as_string().empty());
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res) && p::read_file(file, twice) && twice == once);
    const std::string png = p::join(dir, "frame.png");
    const std::string_view render[] = {"render", dir, "main", "--out", png, "--size", "64x36"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, render, res) && res.stdout_text.find("missing") == std::string::npos);
    if (res.stdout_text.find("missing") != std::string::npos) std::printf("    %s\n", res.stdout_text.c_str());
    (void)p::remove_directory(dir);
}
