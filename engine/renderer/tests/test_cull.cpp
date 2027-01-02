#include "jage/renderer/hlod_scene.hpp"
// The cull stage (manual 15, "Cull stage"): the GPU stage's lists, arguments, counts and images against the CPU stage's, at 1 and 8 workers.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <compare>
#include <iterator>
#include <map>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <memory>
#include <cstring>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/jage_store_range.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/start.hpp"
#include "jage/test/test.hpp"
#include "jage/test/tolerance.hpp"
#include "jage/test/timing.hpp"
#include "jage/assets/image.hpp"
#include "depth_reader.hpp"
#include "velocity_reader.hpp"
#include "../src/cull_stage.hpp"
#include "../src/shader_internal.hpp"

namespace rn = jage::renderer;

namespace {
std::uint64_t fnv(const std::vector<std::uint32_t>& words, std::uint64_t h = 0xcbf29ce484222325ull) {
    for (const std::uint32_t w : words) for (int b = 0; b < 4; ++b) { h ^= (w >> (b * 8)) & 0xFFu; h *= 0x100000001b3ull; }
    return h;
}
void workers(unsigned n) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(n);
}
// The entries that differ between two runs' lists, a missing or extra one counted once
std::size_t mismatches(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
    std::size_t n = a.size() > b.size() ? (a.size() - b.size()) / 2 : (b.size() - a.size()) / 2;
    for (std::size_t i = 0; i + 1 < std::min(a.size(), b.size()); i += 2) {
        if (a[i] == b[i] && a[i + 1] == b[i + 1]) continue;
        if (n++ < 8) std::printf("    word %zu: cpu %08x %08x, gpu %08x %08x\n", i, a[i], a[i + 1], b[i], b[i + 1]);
    }
    return n;
}
struct Run { std::vector<std::uint32_t> lists; std::vector<std::uint8_t> image; rn::RenderStats stats; bool gpu = false; };
// The counts the decisions make, alike on both stages once the device finished the frame
bool same_counts(const rn::RenderStats& a, const rn::RenderStats& b) {
    std::vector<std::uint64_t> ha(a.lod_histogram.begin(), a.lod_histogram.end()), hb(b.lod_histogram.begin(), b.lod_histogram.end());
    while (!ha.empty() && ha.back() == 0) ha.pop_back();
    while (!hb.empty() && hb.back() == 0) hb.pop_back();
    const bool same = a.visible == b.visible && ha == hb && a.lod_fading == b.lod_fading && a.drawn_instances == b.drawn_instances && a.box_culled == b.box_culled &&
                      a.hlod_culled_sources == b.hlod_culled_sources && a.impostors == b.impostors && a.triangles == b.triangles && a.vertices == b.vertices &&
                      a.shadow_casters == b.shadow_casters && a.shadow_casters_culled == b.shadow_casters_culled && a.shadow_triangles == b.shadow_triangles &&
                      a.impostor_draws == b.impostor_draws && a.hlod_proxy_draws == b.hlod_proxy_draws && a.hlod_proxy_triangles == b.hlod_proxy_triangles &&
                      a.impostor_shadow_draws == b.impostor_shadow_draws && a.hlod_shadow_draws == b.hlod_shadow_draws && a.shadow_depth_draws == b.shadow_depth_draws;
    if (!same) std::printf("    counts: visible %llu/%llu fading %llu/%llu drawn %llu/%llu box %llu/%llu cells %llu/%llu impostors %llu/%llu casters %llu/%llu receivers %llu/%llu\n",
                           static_cast<unsigned long long>(a.visible), static_cast<unsigned long long>(b.visible), static_cast<unsigned long long>(a.lod_fading), static_cast<unsigned long long>(b.lod_fading),
                           static_cast<unsigned long long>(a.drawn_instances), static_cast<unsigned long long>(b.drawn_instances), static_cast<unsigned long long>(a.box_culled), static_cast<unsigned long long>(b.box_culled),
                           static_cast<unsigned long long>(a.hlod_culled_sources), static_cast<unsigned long long>(b.hlod_culled_sources), static_cast<unsigned long long>(a.impostors), static_cast<unsigned long long>(b.impostors),
                           static_cast<unsigned long long>(a.shadow_casters), static_cast<unsigned long long>(b.shadow_casters), static_cast<unsigned long long>(a.shadow_casters_culled), static_cast<unsigned long long>(b.shadow_casters_culled));
    return same;
}
bool render(rn::Renderer& r, jage::ecs::World& world, rn::RenderSettings settings, rn::CullStage stage, Run& out, std::string& error) {
    settings.cull_stage = stage;
    settings.sun_shadow_cache = false;  // every run draws every sun level, so its counts and lists compare with another run's
    if (!r.render_to_image(world, settings, out.image, error)) return false;
    out.gpu = r.stats().gpu_cull;
    out.stats = r.stats();
    return r.cull_lists(out.lists, error);
}
// The mesh store's level tables: counts, screen fractions and bounds, the inputs of every level pick
std::uint64_t mesh_tables(const rn::MeshStore& m) {
    std::vector<std::uint32_t> w;
    auto bits = [](float f) { std::uint32_t u = 0; std::memcpy(&u, &f, 4); return u; };
    for (std::uint32_t i = 1; i <= m.count(); ++i) {
        const rn::GpuMesh* g = m.mesh(i);
        w.insert(w.end(), {i, bits(g->bounds_center.x), bits(g->bounds_center.y), bits(g->bounds_center.z), bits(g->bounds_radius)});
        for (const rn::GpuLod& l : g->lods) w.insert(w.end(), {l.index_count, l.vertex_count, bits(l.screen_fraction)});
    }
    return fnv(w);
}
// The level tables without the bounds: counts and screen fractions, which strict assets derives alike on every machine
std::uint64_t level_tables(const rn::MeshStore& m) {
    std::vector<std::uint32_t> w;
    for (std::uint32_t i = 1; i <= m.count(); ++i)
        for (const rn::GpuLod& l : m.mesh(i)->lods) w.insert(w.end(), {i, l.index_count, l.vertex_count, std::bit_cast<std::uint32_t>(l.screen_fraction)});
    return fnv(w);
}
// Pixels whose bytes differ between two images
std::size_t pixels_apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size()) return a.size() / 4 + 1;
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < a.size(); i += 4) if (std::memcmp(&a[i], &b[i], 4) != 0) ++n;
    return n;
}
// A list's entries as view, key, slot word and fade word, sorted; false for a list that does not parse
struct ListEntry {
    std::uint32_t view = 0, key = 0, slot = 0, fade = 0;
    auto operator<=>(const ListEntry&) const = default;
};
bool entries_of(const std::vector<std::uint32_t>& list, std::vector<ListEntry>& out) {
    out.clear();
    for (std::size_t i = 0; i < list.size();) {
        if (list.size() - i < 4) return false;
        const std::uint32_t view = list[i], key = list[i + 1], count = list[i + 2];
        i += 4;
        if ((list.size() - i) / 2 < count) return false;
        for (std::uint32_t k = 0; k < count; ++k, i += 2) out.push_back({view, key, list[i], list[i + 1]});
    }
    std::sort(out.begin(), out.end());
    return true;
}
// The conservative-bounds rule: an entry in one list only is a boundary case in double, and at most 0.1 percent of the entries differ
bool lists_within(const char* what, const rn::Renderer& r, const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
    std::vector<ListEntry> ea, eb, apart;
    if (!entries_of(a, ea) || !entries_of(b, eb)) {
        std::printf("    %s: a list that does not parse (%zu and %zu words)\n", what, a.size(), b.size());
        return false;
    }
    std::set_symmetric_difference(ea.begin(), ea.end(), eb.begin(), eb.end(), std::back_inserter(apart));
    std::size_t boundary = 0, inside = 0;
    for (const ListEntry& e : apart) {
        const rn::Renderer::CullMargins m = r.cull_margins(e.view, e.slot & rn::kVisibleIndex);
        if (m.known && (m.plane <= 1e-4 || m.lod <= 1e-5)) { ++boundary; continue; }
        if (inside++ < 8)
            std::printf("    %s: view %u key %u slot %u fade %08x in one list only, plane margin %.3g, LOD margin %.3g\n", what, e.view, e.key, e.slot & rn::kVisibleIndex, e.fade, m.plane, m.lod);
    }
    const std::size_t total = std::max(ea.size(), eb.size());
    if (!apart.empty()) std::printf("    %s: %zu of %zu entries in one list only, %zu of them boundary cases\n", what, apart.size(), total, boundary);
    return inside == 0 && apart.size() * 1000 <= total;
}
// One scene under both stages at 1 and 8 workers and without draw runs: each stage exact, the GPU within the CPU's bounds; the CPU's lists
std::vector<std::uint32_t> check_stages(const char* name, rn::Renderer& r, jage::ecs::World& world, const rn::RenderSettings& given, bool forms_runs = true) {
    std::string error;
    rn::RenderSettings settings = given;
    settings.local_shadow_cache = false;  // every run culls every spot and point view, so the lists compare across runs and machines
    settings.sun_shadow_cache = false;    // and every sun level over the camera's view in every frame
    Run runs[5];
    const unsigned counts[2] = {1, 8};
    std::vector<std::uint8_t> warm;
    JAGE_CHECK(r.render_to_image(world, settings, warm, error));  // every run below has the camera's history
    for (std::uint32_t f = 1; f < r.still_frames(); ++f) JAGE_CHECK(r.render_to_image(world, settings, warm, error));  // and its converged contact shadows
    for (int w = 0; w < 2; ++w) {
        workers(counts[w]);
        JAGE_CHECK(render(r, world, settings, rn::CullStage::Cpu, runs[w * 2], error));
        JAGE_CHECK(render(r, world, settings, rn::CullStage::Gpu, runs[w * 2 + 1], error));
    }
    rn::RenderSettings single = settings;
    single.draw_count = false;
    JAGE_CHECK(render(r, world, single, rn::CullStage::Gpu, runs[4], error));
    workers(0);
    // the stages before the lists: the world (transforms, renderers, camera), the level tables
    std::printf("    %-12s world %016llx meshes %016llx\n", name, static_cast<unsigned long long>(jage::ecs::world_hash(world)), static_cast<unsigned long long>(mesh_tables(r.meshes())));
    std::printf("    %-12s cpu/1 %016llx gpu/1 %016llx cpu/8 %016llx gpu/8 %016llx, %zu words, %u runs of %u keys\n", name, static_cast<unsigned long long>(fnv(runs[0].lists)), static_cast<unsigned long long>(fnv(runs[1].lists)),
                static_cast<unsigned long long>(fnv(runs[2].lists)), static_cast<unsigned long long>(fnv(runs[3].lists)), runs[0].lists.size(), runs[1].stats.draw_runs, runs[1].stats.run_keys);
    JAGE_CHECK(!runs[0].gpu && runs[1].gpu && !runs[2].gpu && runs[3].gpu && runs[4].gpu);
    JAGE_CHECK(!runs[0].lists.empty());
    JAGE_CHECK(runs[0].stats.draw_runs == 0 && runs[4].stats.draw_runs == 0);
    if (forms_runs && r.device().capabilities().draw_count) JAGE_CHECK(runs[1].stats.draw_runs > 0 && runs[3].stats.draw_runs > 0 && runs[1].stats.run_commands >= runs[1].stats.draw_runs);
    const auto alike = [name](const Run& a, const Run& b, int k) {
        JAGE_CHECK(mismatches(a.lists, b.lists) == 0);
        JAGE_CHECK(same_counts(a.stats, b.stats));
        const std::size_t apart = pixels_apart(a.image, b.image);
        if (apart != 0) std::printf("    %s run %d: %zu pixels apart\n", name, k, apart);
        JAGE_CHECK(apart == 0);
    };
    alike(runs[0], runs[2], 2);  // the CPU stage at 1 and 8 workers
    alike(runs[1], runs[3], 3);  // the GPU stage at 1 and 8 workers
    alike(runs[1], runs[4], 4);  // the GPU stage with and without draw runs
    JAGE_CHECK(lists_within(name, r, runs[1].lists, runs[0].lists));
    if (runs[0].lists == runs[1].lists) alike(runs[0], runs[1], 1);
    else std::printf("    %s: the stages' lists differ in boundary cases, so their counts and images are not compared\n", name);
    return runs[0].lists;
}
std::string cull_reference(const char* stem) { return std::string(JAGE_RENDERER_REFS) + "/cull/" + stem + ".u32"; }
// The same with the CPU stage's lists within the conservative-bounds rule of ref/cull/<stem>.u32 on every machine
std::vector<std::uint32_t> check_scene(const char* name, rn::Renderer& r, jage::ecs::World& world, const rn::RenderSettings& settings, const char* stem = nullptr) {
    rn::RenderSettings camera = settings;
    camera.shadow_lod_threshold = 0;  // the references hold the camera's mesh levels in every shadow view
    std::vector<std::uint32_t> lists = check_stages(name, r, world, camera), reference;
    if (jage::test::read_u32_reference(cull_reference(stem != nullptr ? stem : name), lists, reference)) JAGE_CHECK(lists_within(name, r, lists, reference));
    rn::RenderSettings own = settings;
    own.shadow_lod_threshold = 1;
    own.shadow_lod_groups = true;
    (void)check_stages((std::string(name) + " own").c_str(), r, world, own);
    return lists;
}
// The test scene on a device that runs the GPU stage
struct Bench {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    std::unique_ptr<rn::Renderer> r;
    jage::ecs::World world;
    rn::TestScene ts;
    rn::RenderSettings settings = [] { rn::RenderSettings s = rn::test_scene_settings(); s.sun_shadow_cache = false; return s; }();  // every frame draws every sun level
    bool ready(bool needs_gpu = true) {
        if (!jage::test::require_graphics_device(dev, "GPU culling")) return false;
        if (needs_gpu && !rn::gpu_cull_capable(dev->capabilities())) { std::printf("    the device has no GPU cull stage: skipped\n"); return false; }
        std::string error;
        r = std::make_unique<rn::Renderer>(*dev);
        JAGE_CHECK(r->init(error));
        JAGE_CHECK(rn::build_test_scene(*r, world, ts, error));
        return true;
    }
    jage::ecs::Entity add(const jage::schema::Vec3& at, std::uint32_t mesh, std::uint32_t material, std::uint64_t id) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        world.get<jage::scene::Transform>(e)->position = at;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = id; mr->material.id = id + 1; mr->layers = 1;
        r->bind_mesh(id, mesh);
        r->bind_material(id + 1, material);
        return e;
    }
};
}  // namespace

JAGE_TEST(cullgpu, only_changed_camera_chunks_and_parts_that_share_their_pick_run_again) {
    namespace cull = rn::cull;
    const jage::jobs::ScopedStart pool(4);
    using Stage = std::remove_reference_t<decltype(rn::StoreRangeTest::cull(std::declval<rn::Renderer&>()))>;
    Stage c;
    constexpr std::uint32_t n = 2048;
    c.frame.resize(cull::kFHeader);
    c.frame[cull::kFSlots] = n;
    c.frame[cull::kFFlags] = cull::kFrustum;
    c.frame[cull::kFLayers] = 1;
    c.frame[cull::kFPlanes] = std::bit_cast<std::uint32_t>(1.0f);
    c.frame[cull::kFTan2] = std::bit_cast<std::uint32_t>(1.0f);
    c.camera_words = n * 2 / 32;
    c.frame[cull::kFCamWords] = c.camera_words;
    c.tables = {2, std::bit_cast<std::uint32_t>(1.0f), std::bit_cast<std::uint32_t>(0.5f)};
    c.records.resize(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        c.decide.push_back(i);
        auto& r = c.records[i];
        r.flags = cull::kLive | cull::kCamera | cull::kPickable | cull::kPartZero | cull::kDrawn;
        r.layers = 1;
        r.part0 = i;
        r.cell = r.group = r.room = cull::kNone;
        r.reach2 = 1;
        r.hi[0] = 1;
        r.levels = 2;
        r.camera_table = static_cast<std::uint32_t>(c.tables.size());
        const auto pos = (i % 512) * 4 + i / 512;  // all four chunks set bits of the same words
        c.tables.insert(c.tables.end(), {pos, pos, cull::kNone, pos + n, pos + n, cull::kNone});
    }
    c.frame[cull::kFTableWords] = static_cast<std::uint32_t>(c.tables.size());
    c.records[513].part0 = 0;
    c.records[513].flags &= ~static_cast<std::uint32_t>(cull::kPartZero);
    for (const auto& r : c.records) c.part_owner.push_back(r.part0);
    const auto check = [&](const char* step, std::uint32_t expected) {
        rn::RenderStats now, full;
        c.decide_camera(now);
        Stage fresh;
        fresh.records = c.records;
        fresh.part_owner = c.part_owner;
        fresh.decide = c.decide;
        fresh.frame = c.frame;
        fresh.tables = c.tables;
        fresh.camera_words = c.camera_words;
        fresh.decide_camera(full);
        std::printf("    %s decided %u of %u, visible %u, fading %u\n", step, c.decisions.decided, fresh.decisions.decided, now.visible, now.lod_fading);
        JAGE_CHECK(c.decisions.decided == expected && fresh.decisions.decided == c.decide.size());
        JAGE_CHECK(same_counts(now, full) && now.portal_instances_culled == full.portal_instances_culled);
        JAGE_CHECK(c.decisions.bits == fresh.decisions.bits);
        for (std::size_t p = 0; p < fresh.camera_fades.size(); ++p)
            if ((fresh.decisions.bits[p / 32] & (1u << (p % 32))) != 0)
                JAGE_CHECK(std::bit_cast<std::uint32_t>(c.camera_fades[p]) == std::bit_cast<std::uint32_t>(fresh.camera_fades[p]));
    };
    check("first", n);
    check("still", 0);
    c.records[1024].hi[0] = -1;
    c.touch(1024);
    check("one box", 512);
    c.records[0].centre[2] = 4;
    c.touch(0);
    check("shared pick", 1024);
    c.frame[cull::kFLevelEye + 2] = std::bit_cast<std::uint32_t>(4.0f);
    check("camera step", n);
    c.records[1025].cell = 0;
    c.touch(1025);
    c.frame[cull::kFCells] = 1;
    c.frame[cull::kFCellsAt] = cull::kFHeader;
    c.frame.insert(c.frame.end(), {cull::kCellFading, std::bit_cast<std::uint32_t>(0.25f)});
    check("cell fade", n);
    c.frame.back() = std::bit_cast<std::uint32_t>(0.75f);
    check("next fade", n);
    check("held fade", 0);
    c.decide.erase(c.decide.begin());
    c.decisions.remap = true;
    check("root outside range", n - 1);
    c.records[0].centre[2] = 0;
    c.touch(0);
    check("root changed", 512);
}

JAGE_TEST(cullgpu, kept_camera_lists_match_full_decisions_through_motion_streaming_and_a_fade) {
    Bench b;
    if (!b.ready(false)) return;
    b.settings.shadows = b.settings.post = false;
    b.settings.occlusion = rn::Occlusion::Off;
    b.settings.lod_cross_fade = true;
    b.settings.lod_cross_fade_duration = 1;
    for (const auto e : b.ts.entities) if (auto* mr = b.world.get<rn::MeshRenderer>(e)) mr->lod_fade_animate = true;
    for (unsigned i = 0; i < 1600; ++i) (void)b.add({1000, 0, 0}, b.ts.mesh_cube, b.ts.materials[0], 80100);
    b.world.advance_tick();
    std::string error;
    const auto draw = [&](Run& run) { return render(*b.r, b.world, b.settings, rn::CullStage::Cpu, run, error); };
    Run warm;
    if (!draw(warm) || !draw(warm)) { JAGE_CHECK(false); return; }
    auto& c = rn::StoreRangeTest::cull(*b.r);
    const auto compare = [&](const char* step) {
        Run now, full;
        if (!draw(now)) { JAGE_CHECK(false); return 0u; }
        const auto decided = c.decisions.decided;
        c.decisions.previous.clear();
        if (!draw(full)) { JAGE_CHECK(false); return 0u; }
        std::printf("    %s decided %u of %zu, visible %u, fading %u\n", step, decided, c.decide.size(), now.stats.visible, now.stats.lod_fading);
        JAGE_CHECK(c.decisions.decided == c.decide.size());
        JAGE_CHECK(now.lists == full.lists && same_counts(now.stats, full.stats) && now.image == full.image);
        return decided;
    };
    JAGE_CHECK(compare("still") == 0);
    b.world.get<jage::scene::Transform>(b.ts.camera)->position.x += 0.125f;
    b.world.advance_tick();
    JAGE_CHECK(compare("step") == c.decide.size());
    const auto added = b.add({0, 1, 2}, b.ts.mesh_cube, b.ts.materials[0], 80100);
    b.world.advance_tick();
    JAGE_CHECK(compare("arrive") > 0);
    b.world.get<jage::scene::Transform>(added)->position.x = 1000;
    b.world.advance_tick();
    const auto boxes = compare("moved box");
    JAGE_CHECK(boxes > 0 && boxes < c.decide.size());
    b.world.destroy(added);
    b.world.advance_tick();
    JAGE_CHECK(compare("leave") > 0);
    b.settings.mesh_lod_threshold *= 8;
    b.settings.time_seconds = 0.1;
    JAGE_CHECK(compare("change level") > 0);
    b.settings.time_seconds = 0.4;
    JAGE_CHECK(compare("advancing fade") > 0 && b.r->stats().lod_fading > 0);
}

JAGE_TEST(cullgpu, a_region_reuses_a_fitting_gap_behind_many_smaller_ones) {
    rn::CullSegment segment;
    const auto first = segment.take(160);
    for (std::uint32_t i = 0; i < 140; i += 2) segment.give(first + i, 1);
    segment.give(first + 141, 12);
    const auto large = segment.take(9);
    const auto small = segment.take(3);
    std::printf("    gaps: took %u and %u, %u words, %u free\n", large, small, segment.words, segment.holes);
    JAGE_CHECK(large == 141 && small == 150 && segment.words == 160 && segment.holes == 70);
    segment.give(large, 9);
    segment.give(small, 3);
    segment.give(first + 153, 7);
    JAGE_CHECK(segment.words == 141 && segment.holes == 70);
}

JAGE_TEST(cullgpu, streamed_places_keep_the_tables_and_the_order_of_a_fresh_build) {
    jage::rhi::DeviceDesc desc;
    desc.backend = jage::rhi::Backend::Null;
    desc.prefer_native = false;
    auto device = jage::rhi::create_device(desc);
    JAGE_CHECK(device != nullptr);
    if (!device) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*device);
    rn::RenderSettings settings;
    settings.cull_stage = rn::CullStage::Cpu;
    settings.frustum_culling = false;
    settings.shadows = true;
    jage::assets::MeshBlob mesh;
    mesh.lods.push_back({rn::make_cube(1), 0, 1});
    renderer.bind_mesh(1, renderer.meshes().add("single", mesh));
    mesh.lods.push_back({rn::make_cube(1), 0, 0.3f});
    renderer.bind_mesh(2, renderer.meshes().add("pair", mesh));
    const auto solid = renderer.materials().add("solid", {}, "Lit", false, false);
    rn::GpuMaterial clear;
    clear.flags = rn::kTransparent;
    const auto glass = renderer.materials().add("glass", clear, "Lit", true, false);
    const std::array<std::uint32_t, rn::cull::kViewWords> view{};
    std::vector<rn::ExtractedInstance> rows;
    auto frame = [&] { rn::StoreRangeTest::cull_rows(renderer, settings, rows, view); };
    const auto place = [&](std::uint32_t count, std::uint32_t levels) {
        rows.resize(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            auto& e = rows[i];
            e.entity = jage::ecs::Entity::from_id(i + 1);
            e.mesh_key = e.renderer_mesh = i < 192 ? 1u : levels;
            e.material = i < 24 ? glass : solid;
            e.world = rn::Mat4::translation(0, 0, -3);
        }
    };
    place(1800, 2);
    frame();
    const auto& c = rn::StoreRangeTest::cull(renderer);
    const auto storage = [&] {
        auto total = c.tables.capacity();
        for (const auto& bin : c.table_free) total += bin.capacity();
        for (const auto* segment : {&c.camera, &c.shadow}) {
            total += segment->owners.capacity() + segment->word_key.capacity();
            for (const auto& g : segment->regions) total += g.free1.capacity() + g.free2.capacity();
        }
        return total;
    };
    const auto initial = storage();
    const auto builds = c.rebuilds;
    JAGE_CHECK(builds == 1 && c.placed == rows.size() && c.shadow.words != 0);
    std::uint32_t most = 0, moved = 0;
    const auto step = [&](std::uint32_t changed, std::uint32_t reordered = 0) {
        const auto was = c.placed, before = c.rebuilds;
        frame();
        if (c.rebuilds != before) std::printf("    %s: %zu rows, %u changed, %u placed, %u rebuilds\n", c.rebuild_reason, rows.size(), changed, c.placed - was, c.rebuilds);
        JAGE_CHECK(c.rebuilds == before && c.placed - was <= changed);
        most = std::max(most, c.placed - was);
        moved = std::max(moved, c.moved);
        JAGE_CHECK(c.moved <= 8 * (changed + reordered));
    };
    place(1800, 1);
    step(1608);
    for (std::uint32_t n = 0; n < 8; ++n) {
        const auto levels = 1u + n % 2;
        const auto size = 1510u + n * 37;
        const auto was = static_cast<std::uint32_t>(rows.size());
        place(size, levels);
        step(n == 0 ? was - size : size - was);
        for (const auto left : {size - 241, size - 507, size - 791, 524u, 192u}) {
            const auto gone = static_cast<std::uint32_t>(rows.size()) - left;
            rows.resize(left);
            step(gone);
        }
        step(0);
    }
    place(1800, 2);
    step(1608);
    for (std::size_t i = 1; i < 17; i += 2) rows[i].material = solid;
    step(8, 168);  // the solid rows after the inserted ones
    for (std::size_t i = 1; i < 17; i += 2) rows[i].material = glass;
    step(8);
    std::swap(rows[0], rows[23]);
    step(2);
    step(0);
    using Entries = std::vector<std::array<std::uint32_t, 2>>;
    const auto lists = [&] {
        std::map<std::array<std::uint32_t, 3>, Entries> result;
        const auto& entries = renderer.visible();
        std::size_t end = 0, transparent = 0;
        for (const auto& b : renderer.buckets()) {
            if (b.transparent && b.material == glass) transparent += b.instance_count;
            auto& list = result[{b.material, b.mesh, b.lod}];
            for (std::uint32_t i = 0; i < b.instance_count; ++i) list.push_back(entries[b.first_instance + i]);
            end += b.instance_count;
        }
        JAGE_CHECK(end == rows.size() && entries.size() > end && transparent == 24);
        result[{}].assign(entries.begin() + static_cast<std::ptrdiff_t>(end), entries.end());
        return result;
    };
    const auto words = [&] { return c.tables.size() + c.camera.owners.size() + c.shadow.owners.size() + c.camera.word_key.size() + c.shadow.word_key.size(); };
    const auto kept = lists();
    const auto held = words();
    const auto extra = c.rebuilds - builds;
    const auto capacity = storage();
    rn::StoreRangeTest::reset_cull(renderer);
    frame();
    const auto fresh = lists();
    std::printf("    changing places: %u extra builds, %zu words vs %zu fresh, ordered lists equal %d\n", extra, held, words(), static_cast<int>(kept == fresh));
    std::printf("    peak placed %u, capacity including free lists %zu words vs %zu initial\n", most, capacity, initial);
    JAGE_CHECK(extra == 0 && c.rebuilds == builds + 1 && kept == fresh);
    JAGE_CHECK(held <= words() * 2 && capacity <= initial * 3);
    settings.shadows = false;
    frame();
    JAGE_CHECK(c.rebuilds == builds + extra + 2 && std::string_view(c.rebuild_reason) == "cull-rebuild-settings");
    for (std::size_t i = 0; i < 320; ++i) {
        rows[i].material = glass;
        rows[i].order_in_layer = static_cast<std::int16_t>(i + 1);
    }
    step(320);
    step(0);
    std::printf("    peak owner moves %u, %zu sort groups, still frame %u moves\n", moved, c.sort_group_ids.size(), c.moved);
    JAGE_CHECK(c.sort_group_ids.size() <= c.kind_ids.size() + 1);
}

JAGE_TEST(cullgpu, view_work_keeps_levels_and_sun_reasons_and_ranks_meshes_across_passes) {
    rn::ViewWork w;
    w.plants.add(true, true, true, false);
    w.plants.add(true, false, false, true);
    w.plants.add(true, true, false, false);
    w.plants.add(false, false, false, false);
    w.trees.add(false, true, false, false);
    auto& ring = w.sun[{0, 2}];
    ring.drawn = true;
    ring.layers = 6;
    ring.reasons = rn::ViewWork::Wind | rn::ViewWork::Camera;
    w.sun[{0, 3}].drawn = false;
    w.draw("forward", "plants", 2, "fan", {24, 8, 1}, nullptr);
    w.draw("sun-0-2", "plants", 2, "fan", {36, 12, 1, 9}, &ring);
    for (unsigned i = 1; i <= 21; ++i) w.draw("forward", "other", 0, std::to_string(i), {i * 2, 1, 1}, nullptr);
    w.draw("forward", "other", 1, "empty", {}, nullptr);
    const auto row = w.json(17);
    const auto& top = row.find("top_meshes")->as_array();
    JAGE_CHECK(row.find("opaque_overdraw") == nullptr && row.find("frame")->as_int() == 17);
    JAGE_CHECK(top.size() == 20 && top.front().find("name")->as_string() == "fan" && top.back().find("triangles")->as_int() == 6);
    JAGE_CHECK(top.front().find("instances")->as_int() == 20 && top.front().find("triangles")->as_int() == 60);
    JAGE_CHECK(top.front().find("passes")->as_array().size() == 2 && top.front().find("passes")->as_array()[0].find("level")->as_int() == 2);
    const auto& sun = row.find("sun")->as_array();
    JAGE_CHECK(sun.size() == 2 && sun[0].find("outside_share")->as_double() == 0.25 && sun[0].find("outside_triangles")->as_int() == 9);
    JAGE_CHECK(sun[0].find("reasons")->as_array().size() == 2 && sun[0].find("layer_mask")->as_int() == 6);
    JAGE_CHECK(!sun[1].find("drawn")->as_bool() && sun[1].find("triangles")->as_int() == 0 && sun[1].find("outside_share")->as_double() == 0);
    const auto& plants = *row.find("plants");
    JAGE_CHECK(plants.find("within_first_share")->as_double() == 0.75 && plants.find("budget_demoted")->as_int() == 1);
    JAGE_CHECK(plants.find("first")->as_int() == 2 && plants.find("no_coarser")->as_int() == 1 && plants.find("size_rule")->as_int() == 1);
    JAGE_CHECK(row.find("trees")->find("held")->as_int() == 1);
}

JAGE_TEST(cullgpu, two_opaque_cubes_cover_half_a_frame_and_one_fails_the_alpha_test) {
    Bench b;
    if (!b.ready(false)) return;
    auto& s = b.settings;
    s.width = s.height = 64;
    s.shadows = s.post = s.depth_normals_prepass = false;
    s.msaa = 1;
    s.occlusion = rn::Occlusion::Off;
    auto& c = *b.world.get<rn::Camera>(b.ts.camera);
    c.orthographic = true;
    c.ortho_size = 1;
    c.layers = 8;
    c.msaa = 1;
    auto& eye = *b.world.get<jage::scene::Transform>(b.ts.camera);
    eye.position = {0, 0, 5};
    eye.rotation = {0, 0, 0, 1};
    rn::GpuMaterial clip;
    clip.flags = rn::kAlphaClip;
    clip.base_color[3] = 0;
    clip.sampler = b.r->textures().sampler();
    const auto cut = b.r->materials().add("empty-cutout", clip, "Lit", false, false);
    for (unsigned i = 0; i < 2; ++i) {
        const auto e = b.add({0, 0, static_cast<float>(i) * 2}, b.ts.mesh_cube, i ? cut : b.ts.materials[0], 80140 + 2 * i);
        b.world.get<rn::MeshRenderer>(e)->layers = 8;
    }
    std::string error;
    std::vector<std::uint8_t> plain, image;
    JAGE_CHECK(b.r->render_to_image(b.world, s, plain, error));
    JAGE_CHECK(b.r->take_view_work(1).is_null());
    s.view_work = true;
    for (const auto stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(b.dev->capabilities())) continue;
        s.cull_stage = stage;
        s.opaque_overdraw = b.dev->capabilities().independent_blend;
        JAGE_CHECK(b.r->render_to_image(b.world, s, image, error) && image == plain);
        const auto row = b.r->take_view_work(2);
        JAGE_CHECK(!row.is_null() && row.find("error") == nullptr && b.r->take_view_work(2).is_null());
        if (!row.find("passes")) return;
        const auto& passes = row.find("passes")->as_array();
        JAGE_CHECK(passes.size() == 1 && passes.front().find("source")->as_string() == "other");
        JAGE_CHECK(!passes.empty() && passes.front().find("draws")->as_int() == 2 && passes.front().find("triangles")->as_int() == 24);
        JAGE_CHECK(row.find("occlusion")->find("occlusion_culled")->as_int() == 0);
        if (!s.opaque_overdraw) continue;
        const auto* coverage = row.find("opaque_overdraw");
        JAGE_CHECK(coverage && coverage->find("ready")->as_bool());
        if (!coverage || !coverage->find("ready")->as_bool()) return;
        JAGE_CHECK(coverage->find("fragments_per_pixel")->as_double() == 0.5);
        JAGE_CHECK(coverage->find("other")->find("alpha_discarded")->as_int() == 1024);
        JAGE_CHECK(coverage->find("plants")->find("fragments")->as_int() == 0 && coverage->find("terrain")->find("fragments")->as_int() == 0);
    }
}

JAGE_TEST(cullgpu, one_price_for_the_frame_protects_large_objects_and_never_oscillates_at_rest) {
    rn::TriangleDemand frame;
    JAGE_CHECK(rn::solve_triangles(frame, 1, 0, 1, 1).drawn == 0);
    frame.fixed(42);
    const auto tree = [](unsigned at) {
        rn::TriangleDemand d;
        d.levels([=](unsigned i) { return i < at ? 0u : i < at + 16 ? 1u : 2u; },
                 [](unsigned l) { return l == 0 ? 100u : l == 1 ? 110u : 10u; });
        return d;
    };
    frame.include(tree(64));
    frame.include(tree(16));
    frame.include(tree(16));
    JAGE_CHECK(rn::solve_triangles(frame, 0, 20, 1, 1).drawn == 342);
    unsigned step = 0;
    for (unsigned i = 0; i < 600; ++i) {
        const auto choice = rn::solve_triangles(frame, 341, step, 1, 1);
        JAGE_CHECK(choice.asked == 342 && choice.step == std::min(i + 1, 32u));
        if (i >= 31) JAGE_CHECK(choice.drawn == 162 && choice.error() == 2);
        step = choice.step;
    }
    const auto cut = rn::solve_triangles(frame, 80, 0, 1, rn::kLastError);
    JAGE_CHECK(cut.drawn == 72 && cut.step == 80);
    JAGE_CHECK(rn::solve_triangles(frame, 1, 0, 1, rn::kLastError).drawn == 72);
    JAGE_CHECK(rn::solve_triangles(frame, 342, 32, 1, 1).step == 31);
    frame.fixed(1ull << 34);
    JAGE_CHECK(rn::solve_triangles(frame, 1, 0, 1, rn::kLastError).drawn == (1ull << 34) + 72);
}

JAGE_TEST(cullgpu, a_cut_can_absorb_a_small_rise_without_changing_levels_twice) {
    rn::TriangleDemand demand;
    demand.add(0, 1, 1001);
    demand.add(1, 2, 984);
    demand.add(2, rn::kLastError + 1, 965);
    const auto entry = rn::solve_triangles(demand, 1000, 0, 1, rn::kLastError, true);
    JAGE_CHECK(entry.step == 2 && entry.drawn == 965);
    rn::TriangleMotion motion;
    const auto step = motion.advance(0, entry.step, 0, true);
    const auto still = rn::solve_triangles(demand, 1000, step, 1, 1);
    JAGE_CHECK(still.step == 1 && motion.advance(step, still.step, 0.1) == step);
    auto peak = demand;
    peak.fixed(18);
    const auto turn = rn::solve_triangles(peak, 1000, step, 1, 1);
    JAGE_CHECK(turn.step == step && turn.drawn == 983);
    JAGE_CHECK(motion.advance(step, still.step, 0.5) == 1);
    JAGE_CHECK(rn::solve_triangles(demand, 1001, 0, 1, rn::kLastError, true).step == 0);
    JAGE_CHECK(rn::solve_triangles(demand, 990, 0, 1, rn::kLastError, true).step == 1);
    demand.add(0, 2, 100);
    JAGE_CHECK(rn::solve_triangles(demand, 1100, 0, 1, rn::kLastError, true).step == 1);
}

JAGE_TEST(cullgpu, a_change_of_direction_holds_for_half_a_second_except_on_a_cut) {
    rn::TriangleMotion motion;
    JAGE_CHECK(motion.advance(0, 1, 0) == 1);
    JAGE_CHECK(motion.advance(1, 2, 0.25) == 2);
    JAGE_CHECK(motion.advance(2, 1, 0.74) == 2);
    JAGE_CHECK(motion.advance(2, 1, 0.75) == 1);
    JAGE_CHECK(motion.advance(1, 2, 1) == 1);
    JAGE_CHECK(motion.advance(1, 10, 1, true) == 10);
}

JAGE_TEST(cullgpu, the_walk_into_a_wood_and_back_limits_each_step_and_holds_the_dead_band) {
    unsigned previous = 0, changes = 0, reversals = 0;
    for (unsigned f = 0; f < 480; ++f) {
        rn::TriangleDemand wood;
        const float distance = static_cast<float>(std::min(f, 480 - f)) / 180 + (f % 2 == 0 ? 0.004f : -0.004f);
        for (unsigned j = 0; j < 192; ++j) {
            const float size = (1 + distance) * 10 / static_cast<float>(j + 8);
            wood.levels([&](unsigned i) {
                const float h = size / rn::level_error(i);
                return h >= 0.2f ? 0u : h >= 0.1f ? 1u : h >= 0.05f ? 2u : 3u;
            }, [](unsigned l) { return std::array{120u, 48u, 20u, 2u}[l]; });
        }
        const auto pick = rn::solve_triangles(wood, 8000, previous, 1, 1);
        changes += pick.step != previous ? 1u : 0u;
        reversals += (f < 240 && pick.step < previous) || (f > 240 && pick.step > previous) ? 1u : 0u;
        JAGE_CHECK(pick.step <= previous + 1 && previous <= pick.step + 1);
        previous = pick.step;
    }
    JAGE_CHECK(changes > 0 && reversals == 0);
}

JAGE_TEST(cullgpu, the_shadow_texel_span_takes_the_shared_error_once_and_respects_the_bias) {
    namespace cull = rn::cull;
    const auto word = [](float x) { return std::bit_cast<std::uint32_t>(x); };
    std::uint32_t f[cull::kFHeader]{}, v[cull::kViewWords]{};
    const std::uint32_t tables[] = {2, word(1), word(0.5f)};
    cull::Record record{};
    record.group = cull::kNone;
    record.reach2 = 1;
    cull::ShadowOut out;
    out.own = true;
    out.picked = &record;
    out.count = 1;
    out.levels = 2;
    v[cull::kVLines2] = word(1);
    const auto level = [&](float squared) {
        f[cull::kFError2] = word(squared);
        return cull::view_level(f, tables, nullptr, v, record, out);
    };
    JAGE_CHECK(level(1) == cull::kViewCamera && level(4) == cull::kViewCamera && level(5) == 2);
    record.flags |= cull::kKeepLevel;
    JAGE_CHECK(level(5) == cull::kViewCamera);
}

JAGE_TEST(cullgpu, a_shared_triangle_limit_prices_camera_and_shadow_draws_on_both_stages) {
    Bench b;
    if (!b.ready()) return;
    b.settings.local_shadow_cache = false;
    b.settings.lod_cross_fade = false;
    std::string error;
    Run plain, high, limited, gpu;
    b.settings.view_work = true;
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, plain, error));
    const auto work = b.r->take_view_work(1);
    JAGE_CHECK(work.find("sun") && !work.find("sun")->as_array().empty());
    if (work.find("sun")) for (const auto& ring : work.find("sun")->as_array()) {
        JAGE_CHECK(ring.find("drawn")->as_bool() && ring.find("reason_mask")->as_uint() == rn::ViewWork::Uncached);
        JAGE_CHECK(ring.find("triangles")->as_uint() >= ring.find("outside_triangles")->as_uint());
    }
    b.settings.view_work = false;
    const auto full = plain.stats.triangles + plain.stats.shadow_triangles;
    JAGE_CHECK(plain.stats.triangles > 0 && plain.stats.shadow_triangles > 0 && full < 2147483647);
    b.settings.triangle_budget = 2147483647;
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, high, error));
    JAGE_CHECK(high.stats.triangle_error == 1 && high.image == plain.image && high.lists == plain.lists);
    b.settings.triangle_budget = static_cast<std::uint32_t>(full - 1);
    for (unsigned i = 0; i < 3; ++i) JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, limited, error));
    JAGE_CHECK(limited.stats.camera_triangles_asked == plain.stats.triangles && limited.stats.shadow_triangles_asked == plain.stats.shadow_triangles);
    JAGE_CHECK(limited.stats.triangle_error > 1 && limited.stats.triangle_excess == 0);
    JAGE_CHECK(limited.stats.triangles + limited.stats.shadow_triangles <= b.settings.triangle_budget);
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, gpu, error));
    JAGE_CHECK(gpu.gpu && gpu.image == limited.image && gpu.lists == limited.lists);
    JAGE_CHECK(gpu.stats.camera_triangles_drawn == limited.stats.triangles && gpu.stats.shadow_triangles_drawn == limited.stats.shadow_triangles);
    b.settings.triangle_budget = 1;
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, limited, error));
    JAGE_CHECK(limited.stats.triangle_excess == limited.stats.triangles + limited.stats.shadow_triangles - 1);
}

namespace {
jage::ecs::Entity budget_sphere(Bench& b) {
    b.settings.shadows = false;
    b.settings.lod_cross_fade = false;
    b.settings.mesh_lod_threshold = 0.02f;
    b.world.get<rn::Camera>(b.ts.camera)->layers = 2;
    auto& eye = *b.world.get<jage::scene::Transform>(b.ts.camera);
    eye.position = {0, 0, 6};
    eye.rotation = {};
    const auto sphere = b.add({0, 0, 0}, b.ts.mesh_sphere, b.ts.materials[0], 7800);
    b.world.get<rn::MeshRenderer>(sphere)->layers = 2;
    return sphere;
}
}  // namespace

JAGE_TEST(cullgpu, a_mesh_can_spend_less_inside_the_same_group_level) {
    Bench b;
    if (!b.ready()) return;
    const auto sphere = budget_sphere(b);
    JAGE_CHECK(b.world.add(sphere, jage::ecs::type_id<rn::LodGroup>()) && b.world.add(sphere, jage::ecs::type_id<rn::LodMember>()));
    b.world.get<rn::LodGroup>(sphere)->levels.push_back({0.01f, 0});
    *b.world.get<rn::LodMember>(sphere) = rn::LodMember{jage::schema::EntityRef{sphere.id()}, 0};
    b.world.advance_tick();
    std::string error;
    Run plain, cpu, gpu;
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, plain, error));
    const auto full = plain.stats.triangles;
    JAGE_CHECK(plain.stats.visible == 1 && full > 1);
    b.settings.triangle_budget = static_cast<std::uint32_t>(full / 2);
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, cpu, error));
    JAGE_CHECK(cpu.stats.camera_triangles_asked == full && cpu.stats.triangle_error > 1);
    JAGE_CHECK(cpu.stats.triangles > 0 && cpu.stats.triangles <= b.settings.triangle_budget);
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, gpu, error));
    JAGE_CHECK(gpu.gpu && gpu.stats.camera_triangles_asked == full && gpu.stats.camera_triangles_drawn == cpu.stats.triangles);
    JAGE_CHECK(gpu.lists == cpu.lists && gpu.image == cpu.image);
}

JAGE_TEST(cullgpu, a_reference_sample_keeps_its_own_totals_and_spends_nothing_in_the_next_frame) {
    Bench b;
    if (!b.ready(false)) return;
    (void)budget_sphere(b);
    b.world.advance_tick();
    std::string error;
    const auto draw = [&](bool reference) {
        b.settings.reference_offset = reference;
        Run run;
        JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, run, error));
        return run.stats;
    };
    const auto full = draw(false).triangles;
    JAGE_CHECK(full > 1);
    for (const auto limit : {full + 1, full / 2}) {
        b.settings.triangle_budget = static_cast<std::uint32_t>(limit);
        const auto first = draw(false);
        const auto sample = draw(true);
        const auto next = draw(false);
        JAGE_CHECK((first.triangle_error > 1) == (limit < full));
        JAGE_CHECK(sample.triangle_error == first.triangle_error && next.triangle_error == first.triangle_error);
        JAGE_CHECK(sample.camera_triangles_asked == full && next.camera_triangles_asked == full);
        JAGE_CHECK(sample.camera_triangles_drawn == first.triangles && next.camera_triangles_drawn == first.triangles);
    }
}

JAGE_TEST(cullgpu, a_cached_spot_redraws_when_only_its_pick_of_a_caster_changes) {
    Bench b;
    if (!b.ready(false)) return;
    (void)budget_sphere(b);
    b.settings.shadows = true;
    b.settings.local_shadow_cache = true;
    b.settings.shadow_lod_threshold = 0.3f;
    b.world.get<rn::Light>(b.ts.sun)->shadows = false;
    b.world.get<rn::Light>(b.ts.lamp)->shadows = false;
    auto& spot = *b.world.get<rn::Light>(b.ts.spot);
    spot.range = 6;
    spot.spot_angle = 60;
    auto& pose = *b.world.get<jage::scene::Transform>(b.ts.spot);
    pose.position = {0, 0, 3};
    pose.rotation = {};
    // The distant sphere changes the error outside the spot. The near one stays at the camera's finest level.
    const auto far = b.add({3, 0, -12}, b.ts.mesh_sphere, b.ts.materials[0], 7802);
    b.world.get<rn::MeshRenderer>(far)->layers = 2;
    b.world.advance_tick();
    std::string error;
    const auto draw = [&](Run& run) { return render(*b.r, b.world, b.settings, rn::CullStage::Cpu, run, error); };
    Run plain, warm, changed, forced;
    JAGE_CHECK(draw(plain) && draw(warm));
    JAGE_CHECK(plain.stats.shadow_triangles > 0 && plain.stats.triangles == 2 * plain.stats.shadow_triangles);
    JAGE_CHECK(warm.stats.local_shadow_views_cached == 1 && warm.stats.shadow_triangles == 0);
    b.settings.triangle_budget = static_cast<std::uint32_t>(plain.stats.triangles - 1);
    JAGE_CHECK(draw(changed));
    JAGE_CHECK(changed.stats.triangle_error > 1 && changed.stats.local_shadow_views_rendered == 1);
    JAGE_CHECK(changed.stats.shadow_triangles > 0 && changed.stats.shadow_triangles < plain.stats.shadow_triangles);
    JAGE_CHECK(changed.stats.triangles == plain.stats.shadow_triangles + changed.stats.shadow_triangles);
    b.settings.local_shadow_cache = false;
    JAGE_CHECK(draw(forced));
    JAGE_CHECK(forced.stats.shadow_triangles == changed.stats.shadow_triangles && forced.image == changed.image);
}

JAGE_TEST(cullgpu, a_second_player_spends_the_same_budget_and_an_editor_view_has_its_own) {
    Bench b;
    if (!b.ready(false)) return;
    b.settings.shadows = false;
    b.settings.cull_stage = rn::CullStage::Cpu;
    b.settings.lod_cross_fade = false;
    b.world.get<rn::Camera>(b.ts.camera)->viewport = {0, 0, 0.5f, 1};
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const auto right = b.world.create(types);
    *b.world.get<jage::scene::Transform>(right) = *b.world.get<jage::scene::Transform>(b.ts.camera);
    auto* rc = b.world.get<rn::Camera>(right);
    *rc = *b.world.get<rn::Camera>(b.ts.camera);
    rc->viewport = {0.5f, 0, 0.5f, 1};
    rc->priority = -1;
    b.world.advance_tick();
    std::string error;
    std::vector<std::uint8_t> image;
    const auto draw = [&]() { return b.r->render_to_image(b.world, b.settings, image, error); };
    JAGE_CHECK(draw());
    const auto both = b.r->stats().camera_triangles_drawn;
    JAGE_CHECK(b.r->stats().cameras == 2 && both > b.r->stats().triangles);
    b.settings.triangle_budget = static_cast<std::uint32_t>(both - 1);
    JAGE_CHECK(draw() && draw() && b.r->stats().camera_triangles_drawn < both && b.r->stats().triangle_error > 1);
    const auto error_scale = b.r->stats().triangle_error;
    rn::ExtractedCamera editor;
    editor.valid = true;
    editor.camera.layers = 0;
    editor.world = rn::Mat4::translation(0, 1, 5);
    b.settings.view = &editor;
    JAGE_CHECK(draw() && b.r->stats().triangle_error == 1);
    b.settings.view = nullptr;
    JAGE_CHECK(draw() && b.r->stats().triangle_error == error_scale);
}

// An impostor draws below its screen_fraction whatever automatic level the mesh has there; its fade comes from that level.
JAGE_TEST(cullgpu, an_impostor_takes_over_at_its_fraction_above_the_meshs_last_switch) {
    namespace cull = rn::cull;
    const auto word = [](float f) { return std::bit_cast<std::uint32_t>(f); };
    const std::uint32_t tables[] = {4, word(1.0f), word(0.027f), word(0.011f), word(0.007f)};
    std::uint32_t frame[cull::kFHeader] = {};
    frame[cull::kFFlags] = cull::kOrtho | cull::kCrossFade | cull::kImpostorCrossFade;
    frame[cull::kFOrtho2] = word(1.0f);
    frame[cull::kFTableWords] = 5;
    frame[cull::kFImpostorScale] = word(1.0f);
    cull::Record r{};
    r.flags = cull::kPickable | cull::kImpostor | cull::kPartZero;
    r.cell = cull::kNone;
    r.impostor_fraction = 0.3f;
    r.fade_width = 0.5f;
    const auto at = [&](float size) { r.reach2 = size * size; return cull::pick_of(frame, tables, r); };
    const cull::Pick far_off = at(0.2f), band = at(0.35f), near_by = at(0.9f), tiny = at(0.001f);
    std::printf("    size 0.2: level %u, 0.35: %u fading to %u, 0.9: %u, 0.001: %u\n", far_off.lod, band.lod, band.other, near_by.lod, tiny.lod);
    JAGE_CHECK(far_off.lod == 4 && band.lod == 0 && band.other == 4 && near_by.lod == 0 && near_by.other == cull::kNone && tiny.lod == 4);
    frame[cull::kFError2] = word(16);
    JAGE_CHECK(at(0.9f).lod == 4);
    r.flags |= cull::kKeepLevel;
    JAGE_CHECK(at(0.9f).lod == 0);
    r.flags &= ~static_cast<std::uint32_t>(cull::kKeepLevel);
    frame[cull::kFError2] = word(1);
    r.impostor_fraction = 0.009f;  // below the second switch: the mesh keeps its levels down to there
    JAGE_CHECK(at(0.02f).lod == 1 && at(0.01f).lod == 2 && at(0.008f).lod == 4);
    r.flags &= ~static_cast<std::uint32_t>(cull::kImpostor);
    JAGE_CHECK(at(0.008f).lod == 2 && at(0.001f).lod == 3 && at(0.012f).lod == 1 && at(0.012f).other == 2);
}

// Bug: every draw that waited for its program had each of its instances looked at in every frame, on the frame's thread.
JAGE_TEST(cullgpu, a_frame_looks_at_few_instances_for_the_sizes_of_its_waiting_draws_and_the_turns_find_each_largest) {
    namespace cull = rn::cull;
    constexpr std::uint32_t kDraws = 300, kEach = 100;
    std::vector<std::uint32_t> frame(cull::kFHeader, 0);
    std::vector<cull::Record> records(std::size_t{kDraws} * kEach);
    std::uint32_t seed = 1;
    const auto away = [&] { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 16) * (1.0f / 256.0f) - 128.0f; };
    for (cull::Record& r : records) for (int a = 0; a < 3; ++a) { r.lo[a] = away(); r.hi[a] = r.lo[a] + 0.5f; }
    const std::array<float, 6> box{-128, -128, -128, 129, 129, 129};
    cull::ViewSizes sizes;
    const auto of = [&](std::uint32_t d) {
        return sizes.of({d, kEach, box.data()}, frame.data(), records, [&](std::uint32_t i) { return d * kEach + i; }, [](std::uint32_t, std::uint32_t) { return true; });
    };
    const auto exact = [&](std::uint32_t d) {
        float most = 0;
        for (std::uint32_t i = d * kEach; i < (d + 1) * kEach; ++i) most = std::max(most, cull::view_size(frame.data(), records[i].lo, records[i].hi));
        return most;
    };
    for (const float eye : {0.0f, 60.0f}) {
        frame[cull::kFEye] = std::bit_cast<std::uint32_t>(eye);
        std::uint32_t frames = 0, most_looks = 0, wrong = kDraws;
        for (; wrong != 0 && frames < 200; ++frames) {
            sizes.begin(1, kDraws);
            wrong = 0;
            for (std::uint32_t d = 0; d < kDraws; ++d) wrong += of(d) != exact(d) ? 1u : 0u;
            most_looks = std::max(most_looks, sizes.looks);
        }
        std::printf("    %u draws of %u, the eye at %.0f: at most %u looks a frame, every size exact in frame %u\n", kDraws, kEach, static_cast<double>(eye), most_looks, frames);
        JAGE_CHECK(wrong == 0 && most_looks <= cull::ViewSizes::kLooks + kEach + cull::ViewSizes::kPicks * cull::ViewSizes::kPickLooks);
    }
}

// Bug: with many draws waiting, one that came near or into view kept its former size until its turn, seconds later.
JAGE_TEST(cullgpu, what_comes_near_or_into_view_has_its_size_in_the_same_frame) {
    namespace cull = rn::cull;
    constexpr std::uint32_t kDraws = 300, kEach = 100, kLast = 64;
    std::vector<std::uint32_t> frame(cull::kFHeader, 0);
    std::vector<cull::Record> records(std::size_t{kDraws} * kEach + kLast);
    std::uint32_t seed = 1;
    const auto within = [&](float reach) { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 16) * (reach / 32768.0f) - reach; };
    // many draws all around the start, and as the last one a heap far away
    for (std::size_t i = 0; i < records.size(); ++i) for (int a = 0; a < 3; ++a) {
        const bool heap = i >= std::size_t{kDraws} * kEach;
        records[i].lo[a] = within(heap ? 4.0f : 128.0f) + (heap && a == 0 ? 2000.0f : 0.0f);
        records[i].hi[a] = records[i].lo[a] + 1.0f;
    }
    const std::array<float, 6> around{-128, -128, -128, 129, 129, 129}, heap_box{1996, -4, -4, 2005, 5, 5};
    cull::ViewSizes sizes;
    const auto all = [](std::uint32_t, std::uint32_t) { return true; };
    // one frame with the eye at x: the heap's size, asked last, or out of view
    const auto heap_at = [&](float x, bool in_view, bool impostor) {
        frame[cull::kFEye] = std::bit_cast<std::uint32_t>(x);
        sizes.begin(1, kDraws + 1);
        for (std::uint32_t d = 0; d < kDraws; ++d) (void)sizes.of({d, kEach, around.data()}, frame.data(), records, [&](std::uint32_t i) { return d * kEach + i; }, all);
        return in_view ? sizes.of({kDraws, kLast, heap_box.data(), true, impostor}, frame.data(), records, [&](std::uint32_t i) { return kDraws * kEach + i; }, all) : 0.0f;
    };
    const auto largest = [&](float x) {
        frame[cull::kFEye] = std::bit_cast<std::uint32_t>(x);
        float most = 0;
        for (std::size_t i = std::size_t{kDraws} * kEach; i < records.size(); ++i) most = std::max(most, cull::view_size(frame.data(), records[i].lo, records[i].hi));
        return most;
    };
    float far_off = 1;
    for (int f = 0; f < 60; ++f) far_off = heap_at(0.0f, true, false);
    JAGE_CHECK(far_off == largest(0.0f));
    const float near_by = heap_at(1990.0f, true, false), left_behind = heap_at(0.0f, true, false);
    std::printf("    the heap from afar %.7f, the eye before it %.4f (its largest %.4f), far again %.7f\n", static_cast<double>(far_off), static_cast<double>(near_by), static_cast<double>(largest(1990.0f)), static_cast<double>(left_behind));
    // a first turn looks at some of its instances, so the size is near the largest one's
    JAGE_CHECK(near_by > largest(1990.0f) / 10 && left_behind < near_by / 100);
    for (int f = 0; f < 60; ++f) (void)heap_at(1990.0f, false, false);
    JAGE_CHECK(heap_at(1990.0f, true, false) > largest(1990.0f) / 10);
    // an impostor that no frame has looked at yet is not the first
    sizes = {};
    JAGE_CHECK(heap_at(1990.0f, true, true) == 0.0f);
}

// Bug: on the GPU stage an object beside the eye made its impostor's program one of the first, which nobody sees there.
JAGE_TEST(cullgpu, an_objects_size_counts_for_the_level_it_is_drawn_at) {
    namespace cull = rn::cull;
    const auto word = [](float f) { return std::bit_cast<std::uint32_t>(f); };
    // slot 0 stands near and slot 1 far; the mesh's key holds positions 0 and 1, the impostor's 32 and 33
    std::vector<std::uint32_t> tables{1, word(1.0f)};
    std::vector<cull::Record> records(2);
    for (std::uint32_t s = 0; s < 2; ++s) {
        cull::Record& r = records[s];
        r = {};
        r.centre[2] = s == 0 ? -4.0f : -40.0f;
        for (int a = 0; a < 3; ++a) { r.lo[a] = r.centre[a] - 1; r.hi[a] = r.centre[a] + 1; }
        r.flags = cull::kLive | cull::kCamera | cull::kPickable | cull::kImpostor | cull::kPartZero;
        r.layers = 1; r.reach2 = 1; r.impostor_fraction = 0.1f; r.part0 = s; r.levels = 2;
        r.group = r.cell = cull::kNone; r.room = cull::kRoomNone;
        r.camera_table = static_cast<std::uint32_t>(tables.size());
        tables.insert(tables.end(), {s, s, cull::kNone, (32 + s) | cull::kPosImpostor, (32 + s) | cull::kPosImpostor, cull::kNone});
    }
    std::vector<std::uint32_t> frame(cull::kFHeader, 0);
    frame[cull::kFLayers] = 1; frame[cull::kFSlots] = 2; frame[cull::kFTan2] = frame[cull::kFImpostorScale] = word(1.0f);
    frame[cull::kFTableWords] = static_cast<std::uint32_t>(tables.size());
    const std::array<float, 6> box{-1, -1, -41, 1, 1, -3};
    cull::ViewSizes sizes;
    sizes.begin(1, 2);
    const auto of = [&](std::uint32_t key) {
        return sizes.of({key, 2, box.data(), key == 1, key == 1}, frame.data(), records, [](std::uint32_t i) { return i; },
                        [&](std::uint32_t i, std::uint32_t slot) { return cull::drawn_at(frame.data(), tables.data(), records.data(), slot, key * 32 + i); });
    };
    const float mesh = of(0), impostor = of(1), near_by = cull::view_size(frame.data(), records[0].lo, records[0].hi), far_off = cull::view_size(frame.data(), records[1].lo, records[1].hi);
    std::printf("    the mesh's draw %.5f, the impostor's %.5f; the near object %.5f, the far one %.5f\n", static_cast<double>(mesh), static_cast<double>(impostor), static_cast<double>(near_by), static_cast<double>(far_off));
    JAGE_CHECK(mesh == near_by && impostor == far_off && far_off < near_by);
}

// Both stages pick by the view's lines and leave the quality level's bias out; an impostor keeps its share of the view.
JAGE_TEST(cullgpu, the_views_lines_move_the_levels_and_the_groups_bias_does_not_on_both_stages) {
    Bench b;
    if (!b.ready()) return;
    for (const jage::ecs::Entity e : b.ts.entities)
        if (auto* t = b.world.get<jage::scene::Transform>(e); t != nullptr && b.world.get<rn::MeshRenderer>(e) != nullptr) t->rotation = rn::quat_from_euler_degrees(0, 45, 0);
    b.world.advance_tick();
    b.settings.mesh_lod_threshold *= 8;
    const std::vector<std::uint32_t> coarse = check_stages("lines", *b.r, b.world, b.settings);
    b.settings.lod_bias = 2;
    JAGE_CHECK(check_stages("groups-bias", *b.r, b.world, b.settings) == coarse);
    b.settings.display_width = b.settings.width * 8; b.settings.display_height = b.settings.height * 8;
    JAGE_CHECK(check_stages("display-lines", *b.r, b.world, b.settings) != coarse);
    rn::RenderSettings s;
    for (const std::uint32_t lines : {1080u, 2160u}) { s.height = lines; JAGE_CHECK(rn::impostor_lod_scale(s) == rn::mesh_lod_scale(s)); }
    s.height = 1080; s.mesh_lod_threshold = 2;
    JAGE_CHECK(rn::mesh_lod_scale(s) == 0.5f && rn::impostor_lod_scale(s) == 1.0f);  // twice as near, as the mesh levels
    s.low_forms = true; s.height = 540; s.mesh_lod_threshold = 1;
    JAGE_CHECK(rn::mesh_lod_scale(s) == 0.5f && rn::impostor_lod_scale(s) == 1.0f);
}

JAGE_TEST(cullgpu, a_failed_graph_names_its_asset_and_recomputes_shadow_casters_for_lit) {
    Bench b;
    if (!b.ready()) return;
    b.settings.local_shadow_cache = false;  // every frame draws every lamp's tile, whichever frame the failure comes in
    if (!jage::jobs::started()) jage::jobs::start();
    std::string error;
    Run before, after;
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, before, error));
    rn::GpuMaterial rec;
    rec.flags = rn::kUnlit | rn::kAlphaClip;
    const std::string shader = "ShaderGraph:jage-broken";
    b.r->materials().set_graph_shader(shader, {"jage-absent.slang", 0, "trees.shadergraph.json"});
    b.add({0, 1, 1}, b.ts.mesh_cube, b.r->materials().add("jage-broken", rec, shader, false, false), 8100);
    b.r->set_threaded_pipelines(true, 0);
    void* previous = nullptr;
    const auto sink = jage::core::diagnostic_sink(&previous);
    std::atomic<bool> labelled{false};
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Error && d.message.find("trees.shadergraph.json") != std::string::npos && d.message.find("lit.slang") != std::string::npos)
            static_cast<std::atomic<bool>*>(u)->store(true);
    }, &labelled);
    const jage::test::HangDeadline deadline(60.0);
    do {
        JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, after, error));
    } while (b.r->threaded_jobs_unfinished() != 0 && deadline.open());
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, after, error));
    b.r->set_threaded_pipelines(false);
    jage::core::set_diagnostic_sink(sink, previous);
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, after, error));
    std::printf("    late graph: label %d, casters %llu to %llu\n", labelled.load() ? 1 : 0, static_cast<unsigned long long>(before.stats.shadow_casters), static_cast<unsigned long long>(after.stats.shadow_casters));
    JAGE_CHECK(labelled.load() && before.stats.shadow_casters > 0 && after.stats.shadow_casters == before.stats.shadow_casters);
    jage::jobs::stop();
}

JAGE_TEST(cullgpu, every_scene_lists_and_draws_alike_on_both_stages_at_one_and_eight_workers) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    if (!jage::test::require_graphics_device(dev, "GPU culling")) return;
    if (!jage::renderer::gpu_cull_capable(dev->capabilities())) { std::printf("    the device has no GPU cull stage: skipped\n"); return; }
    std::string error;
    {
        rn::Renderer r(*dev);
        JAGE_CHECK(r.init(error));
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(r, world, ts, error));
        rn::RenderSettings settings;
        settings.width = 320; settings.height = 180;
        const std::vector<std::uint32_t> full = check_scene("test-scene", r, world, settings);
        // the stage picks by a fraction of the view, which a render scale leaves as it is
        settings.render_scale = 0.75f;
        JAGE_CHECK(check_scene("test-scene/.75", r, world, settings, "test-scene") == full);
    }
    // the lists within the conservative-bounds rule of their reference on every machine and backend
    // and their level tables exact on every machine, since a moved screen fraction moves picks far from any boundary
    struct Spec { const char* name; std::uint32_t instances; float extent; rn::HlodLayout layout; rn::HlodCamera camera; bool proxies; std::uint64_t levels; };
    const Spec specs[] = {
        {"hlod-600", 600, 512, rn::HlodLayout::Scatter, rn::HlodCamera::Overview, true, 0xa940b6c31842233cull},
        {"hs20-off", 20000, 4096, rn::HlodLayout::Scatter, rn::HlodCamera::Overview, false, 0x676cb53e2e1041abull},
        {"hs20-on", 20000, 4096, rn::HlodLayout::Scatter, rn::HlodCamera::Overview, true, 0xd65162be8b4bc841ull},
        {"city-off", 20000, 4096, rn::HlodLayout::City, rn::HlodCamera::Street, false, 0x676cb53e2e1041abull},
        {"open-off", 20000, 4096, rn::HlodLayout::Scatter, rn::HlodCamera::Open, false, 0x676cb53e2e1041abull},
        {"turn-on", 20000, 4096, rn::HlodLayout::Scatter, rn::HlodCamera::Turn, true, 0xd65162be8b4bc841ull},
    };
    for (const Spec& sp : specs) {
        if (jage::test::sanitized() && sp.proxies && sp.instances > 1000) continue;
        rn::Renderer r(*dev);
        JAGE_CHECK(r.init(error));
        jage::ecs::World world;
        rn::HlodSceneSpec spec;
        spec.instances = sp.instances; spec.extent = sp.extent; spec.layout = sp.layout; spec.camera = sp.camera; spec.bake = sp.proxies;
        rn::RenderSettings settings = rn::hlod_scene_settings(320, 180);
        settings.hlod = sp.proxies;
        rn::HlodScene hs;
        JAGE_CHECK(rn::build_hlod_scene(r, world, spec, settings, hs, error));
        (void)check_scene(sp.name, r, world, settings);
        const std::uint64_t levels = level_tables(r.meshes());
        if (levels != sp.levels) std::printf("    %s: level tables %016llx, pinned %016llx\n", sp.name, static_cast<unsigned long long>(levels), static_cast<unsigned long long>(sp.levels));
        JAGE_CHECK(levels == sp.levels);
    }
}

JAGE_TEST(cullgpu, a_draw_across_storage_windows_keeps_every_record) {
    Bench b;
    if (!b.ready(false)) return;
    const bool native_gpu = rn::gpu_cull_capable(b.dev->capabilities());
    JAGE_CHECK(native_gpu || b.dev->capabilities().backend == jage::rhi::Backend::Gles);
    const auto comparison = native_gpu ? rn::CullStage::Gpu : rn::CullStage::Cpu;
    rn::Renderer& r = *b.r;
    rn::RenderSettings s = b.settings;
    s.width = 320; s.height = 192; s.post = false; s.msaa = 1; s.depth_normals_prepass = true;
    s.shadow_lod_threshold = 1;
    s.local_shadow_cache = false;  // Compare all caster lists, including the spot and point views.
    auto& camera = *b.world.get<jage::scene::Transform>(b.ts.camera);
    camera.position = {0, 8, 20};
    camera.rotation = {0, 0, 0, 1};
    for (int y = 0; y < 16; ++y) for (int x = 0; x < 28; ++x) {
        const auto e = b.add({static_cast<float>(x) - 13.5f, static_cast<float>(y) + 0.5f, 0}, b.ts.mesh_cube, b.ts.materials[0], 80100);
        b.world.get<jage::scene::Transform>(e)->scale = {0.72f, 0.72f, 0.72f};
    }
    const auto texture = r.create_texture("jage-window-sprite", 2, 2);
    const jage::schema::Color orange[] = {{1, 0.4f, 0, 1}, {1, 0.4f, 0, 1}, {1, 0.4f, 0, 1}, {1, 0.4f, 0, 1}};
    JAGE_CHECK(texture != 0 && r.runtime_texture(texture)->set_pixels(orange) && r.apply_texture(texture));
    const std::uint16_t border[4]{};
    const auto sprite = r.create_sprite(rn::Renderer::texture_reference(texture), {0, 0, 2, 2}, {0.5f, 0.5f}, 4, border);
    JAGE_CHECK(sprite != 0);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::SpriteRenderer>()};
    for (int i = 0; i < 128; ++i) {
        const auto e = b.world.create(types);
        b.world.get<jage::scene::Transform>(e)->position = {static_cast<float>(i % 16) - 7.5f, 5 + static_cast<float>(i / 16), 1};
        b.world.get<rn::SpriteRenderer>(e)->sprite.id = sprite;
    }
    b.world.advance_tick();
    std::string error;
    Run fit, fit_gpu, cpu, gpu;
    const auto pair = [&](Run& first, Run& second) {
        if (!render(r, b.world, s, rn::CullStage::Cpu, first, error)) return false;
        if (!native_gpu) workers(1);
        const bool ok = render(r, b.world, s, comparison, second, error);
        if (!native_gpu) workers(0);
        return ok;
    };
    if (!render(r, b.world, s, rn::CullStage::Cpu, fit, error) || !pair(fit, fit_gpu)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(fit_gpu.gpu == native_gpu && fit_gpu.image == fit.image && fit_gpu.lists == fit.lists && same_counts(fit.stats, fit_gpu.stats));
    constexpr std::uint64_t reach = 64 * 1024;
    JAGE_CHECK(fit.stats.visible >= 448 && fit.stats.store_records * sizeof(rn::GpuInstance) > reach);
    rn::StoreRangeTest::limit(r, reach);
    if (!pair(cpu, gpu)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(gpu.gpu == native_gpu && cpu.lists == gpu.lists && !cpu.lists.empty());
    std::printf("    split: visible %llu, sprites %u, sprite draws %u to %u, unreachable %u/%u\n",
                static_cast<unsigned long long>(cpu.stats.visible), cpu.stats.sprites, fit.stats.sprite_draws, cpu.stats.sprite_draws, cpu.stats.store_unreachable, gpu.stats.store_unreachable);
    JAGE_CHECK(cpu.stats.sprites >= 128 && cpu.stats.sprite_draws > fit.stats.sprite_draws);
    const auto layout = r.store_layout();
    JAGE_CHECK(layout.buffer_bytes > reach && layout.list_offset + layout.list_bytes <= reach);
    bool another_window = false;
    for (const auto* draws : {&r.buckets(), &r.shadow_buckets()}) for (const auto& draw : *draws) {
        if (draw.procedural || draw.store_count == 0) continue;
        JAGE_CHECK(draw.store_offset % 256 == 0 && (draw.store_list + draw.store_count) * 8ull <= reach);
        another_window = another_window || draw.store_offset != 0;
    }
    JAGE_CHECK(another_window);
    for (const Run* run : {&cpu, &gpu}) {
        JAGE_CHECK(run->stats.store_unreachable == 0 && run->stats.buckets > (run->gpu ? fit_gpu.stats.buckets : fit.stats.buckets));
        JAGE_CHECK(run->stats.visible == fit.stats.visible && run->stats.drawn_instances == fit.stats.drawn_instances && run->stats.triangles == fit.stats.triangles);
        JAGE_CHECK(run->stats.shadow_casters == fit.stats.shadow_casters && run->stats.shadow_triangles == fit.stats.shadow_triangles);
        JAGE_CHECK(!fit.image.empty() && run->image == fit.image);
    }
    s.local_shadow_cache = true;
    Run cached_cpu, cached_gpu;
    for (int i = 0; i < 3; ++i) JAGE_CHECK(render(r, b.world, s, rn::CullStage::Cpu, cached_cpu, error));
    JAGE_CHECK(render(r, b.world, s, comparison, cached_gpu, error));
    JAGE_CHECK((!native_gpu || cached_cpu.stats.local_shadow_views_cached != 0) && cached_gpu.gpu == native_gpu);
    JAGE_CHECK(cached_cpu.lists == cached_gpu.lists && cached_cpu.image == cached_gpu.image);
    JAGE_CHECK(same_counts(cached_cpu.stats, cached_gpu.stats));
    s.local_shadow_cache = false;
    rn::StoreRangeTest::limit(r, 0xFFFFFFFFull);
    Run back;
    JAGE_CHECK(render(r, b.world, s, rn::CullStage::Cpu, back, error));
    JAGE_CHECK(back.lists == fit.lists && back.image == fit.image);
}

JAGE_TEST(cullgpu, windowed_indirect_draws_keep_resident_records_across_views) {
    Bench b;
    if (!b.ready(false)) return;
    auto& r = *b.r;
    auto& settings = b.settings;
    settings.width = 160; settings.height = 96; settings.post = false; settings.msaa = 1;
    settings.cull_stage = rn::CullStage::Cpu;
    namespace sg = jage::shadergraph;
    const auto g = sg::new_graph("jage-windows/lit", sg::TargetMaterial::Lit);
    auto material = sg::default_material(g, "jage-windows/lit", "lit");
    material.set("textures", jage::core::json::Value(jage::core::json::Object{}));
    std::vector<std::string> issues;
    const auto index = rn::add_graph_material(r.materials(), r.textures(), "jage-windows/lit", g, "jage-windows/lit", material, {}, sg::GenerateOptions{}, issues);
    JAGE_CHECK(issues.empty() && index != 0xFFFFFFFFu);
    r.bind_mesh(80200, b.ts.mesh_cube);
    r.bind_material(80201, index);
    rn::DrawParams draw;
    draw.mesh = 80200; draw.material = 80201; draw.shadow_casting_mode = rn::ShadowCastingMode::Off;
    const auto buffer = r.create_draw_buffer("jage-window-data", 1, 16);
    const rn::IndirectCommand command{0, 1, 0, 0, 0};
    std::vector<std::uint8_t> pixels;
    std::string error;
    const auto frame = [&](unsigned count) {
        for (unsigned i = 0; i < count; ++i)
            if (!r.draw_mesh_indirect(draw, buffer, {&command, 1}, rn::Mat4::translation(static_cast<float>(i), 2, 1))) return false;
        return r.render_to_image(b.world, settings, pixels, error);
    };
    if (!frame(2) || !frame(2)) { JAGE_CHECK(false); return; }
    const auto fit = pixels;
    rn::StoreRangeTest::limit(r, 64 * 1024);
    auto& main_camera = *b.world.get<rn::Camera>(b.ts.camera);
    const auto layers = main_camera.layers;
    main_camera.layers = 0;
    b.world.advance_tick();
    if (!frame(0) || !frame(0)) { JAGE_CHECK(false); return; }
    const auto hidden = r.stats().visible;
    main_camera.layers = layers;
    b.world.advance_tick();
    const auto check_frame = [&](unsigned count, unsigned cameras) {
        if (!frame(count)) { JAGE_CHECK(false); return; }
        const auto& st = r.stats();
        std::printf("    %u cameras, %u indirect, %u transient, %llu persistent bytes, rebuilt %d\n", st.cameras, st.indirect_draws,
                    st.store_frame_records, static_cast<unsigned long long>(st.store_bytes), st.store_remade);
        JAGE_CHECK(st.cameras == cameras && st.indirect_draws == count && st.store_frame_records == count && st.store_unreachable == 0);
        JAGE_CHECK(st.store_records > 0 && st.store_bytes == 0 && !st.store_remade);
    };
    check_frame(0, 1);
    JAGE_CHECK(r.stats().visible > hidden);
    check_frame(1, 1);
    check_frame(2, 1);
    JAGE_CHECK(pixels == fit);
    check_frame(0, 1);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const auto right = b.world.create(types);
    *b.world.get<jage::scene::Transform>(right) = *b.world.get<jage::scene::Transform>(b.ts.camera);
    auto& camera = *b.world.get<rn::Camera>(right);
    camera.priority = -1; camera.viewport = {0.5f, 0, 0.5f, 1};
    b.world.get<rn::Camera>(b.ts.camera)->viewport = {0, 0, 0.5f, 1};
    b.world.advance_tick();
    JAGE_CHECK(frame(1) && frame(1));
    check_frame(2, 2);
    check_frame(1, 2);
    JAGE_CHECK(r.destroy_draw_buffer(buffer));
}

JAGE_TEST(cullgpu, cached_local_shadow_counts_include_only_submitted_tiles_in_one_binding) {
    Bench b;
    if (!b.ready()) return;
    std::string error;
    Run all, cpu, gpu;
    b.settings.local_shadow_cache = false;
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, all, error));
    b.settings.local_shadow_cache = true;
    for (int i = 0; i < 3; ++i) JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, cpu, error));
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, gpu, error));
    JAGE_CHECK(b.r->store_layout().record_offset != 0 && gpu.gpu && gpu.stats.gpu_shadow_cull);
    JAGE_CHECK(cpu.stats.local_shadow_views_cached > 0 && cpu.stats.local_shadow_views_cached == gpu.stats.local_shadow_views_cached);
    JAGE_CHECK(cpu.stats.shadow_casters < all.stats.shadow_casters && cpu.stats.shadow_triangles < all.stats.shadow_triangles);
    JAGE_CHECK(cpu.stats.shadow_depth_draws < all.stats.shadow_depth_draws);
    JAGE_CHECK(cpu.lists == gpu.lists && cpu.image == gpu.image && same_counts(cpu.stats, gpu.stats));
}

namespace {
void measure_windows(rn::Renderer& renderer, jage::ecs::World& world, const rn::HlodScene& scene, rn::RenderSettings settings) {
    namespace r = jage::rhi;
    namespace rg = jage::rendergraph;
    auto& device = renderer.device();
    r::TextureDesc td;
    td.width = settings.width;
    td.height = settings.height;
    td.format = renderer.scene_hdr_active(settings) ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    const auto target = device.create_texture(td);
    rg::Graph graph(device);
    graph.set_frame_timer(true);
    bool first = true;
    for (const auto stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) for (const std::uint64_t reach : {0xFFFFFFFFull, 128ull << 20}) {
        rn::StoreRangeTest::limit(renderer, reach);
        settings.cull_stage = stage;
        std::vector<std::uint64_t> cpu, gpu;
        std::uint64_t first_sample = 0;
        for (int i = 0; i < 24; ++i) {
            world.advance_tick();
            for (std::size_t n = 0; n < std::min<std::size_t>(64, scene.props.size()); ++n)
                world.get<jage::scene::Transform>(scene.props[n])->position.y += i % 2 == 0 ? 0.25f : -0.25f;
            device.begin_frame();
            const auto begin = std::chrono::steady_clock::now();
            graph.begin();
            const auto id = graph.import_texture(target, first ? r::ResourceState::Common : r::ResourceState::CopySource, "jage-store-cost");
            first = false;
            renderer.render(world, graph, id, settings);
            graph.export_resource(id, r::ResourceState::CopySource);
            JAGE_CHECK(graph.compile());
            graph.execute();
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count();
            device.end_frame();
            if (i < 9) continue;
            cpu.push_back(static_cast<std::uint64_t>(ns));
            const auto& data = graph.frame_data();
            if (i == 9) first_sample = data.frame;
            if (data.gpu_frame_ns && data.gpu_frame >= first_sample) gpu.push_back(data.gpu_frame_ns);
            JAGE_CHECK(renderer.stats().store_unreachable == 0 && !renderer.stats().store_remade);
        }
        device.wait_idle();
        for (const auto& t : graph.drain_frame_times()) if (t.frame >= first_sample) gpu.push_back(t.ns);
        const auto median = [](std::vector<std::uint64_t>& times) {
            std::sort(times.begin(), times.end());
            return times.empty() ? 0.0 : static_cast<double>(times[times.size() / 2]) / 1e6;
        };
        const auto& st = renderer.stats();
        std::printf("    %s reach %llu: median CPU %.3f ms, GPU %.3f ms (%zu samples), %u rebinds, %u list copies, %llu record bytes, %llu list bytes, %llu allocated\n",
                    st.gpu_cull ? "GPU" : "CPU", static_cast<unsigned long long>(renderer.store_reach()), median(cpu), median(gpu), gpu.size(),
                    rn::StoreRangeTest::rebinds(renderer), rn::StoreRangeTest::copies(renderer), static_cast<unsigned long long>(st.store_bytes),
                    static_cast<unsigned long long>(st.visible_bytes), static_cast<unsigned long long>(renderer.store_layout().buffer_bytes));
        JAGE_CHECK(st.gpu_cull == (stage == rn::CullStage::Gpu) && st.store_bytes > 0);
    }
    device.destroy(target);
}
}  // namespace

JAGE_TEST(cullgpu, a_million_random_instances_list_alike_on_the_cpu_and_the_gpu) {
    const auto start = std::chrono::steady_clock::now();
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    if (!jage::test::require_graphics_device(dev, "GPU culling")) return;
    const bool native_gpu = rn::gpu_cull_capable(dev->capabilities());
    JAGE_CHECK(native_gpu || dev->capabilities().backend == jage::rhi::Backend::Gles);
    if (!jage::jobs::started()) jage::jobs::start();
    std::string error;
    // a million (the acceptance) where nothing sets JAGE_CULL_TEST_INSTANCES; the push gate runs a tenth, a sanitizer a tenth of either
    std::uint32_t instances = 1000000;
    if (const char* env = std::getenv("JAGE_CULL_TEST_INSTANCES"); env != nullptr && std::atoi(env) > 0) instances = static_cast<std::uint32_t>(std::atoi(env));
    if (jage::test::sanitized()) instances /= 10;
    const float poses[1][5] = {{5000, 600, 5000, -30, 225}};
    rn::RenderSettings settings = rn::hlod_scene_settings(160, 90);
    settings.hlod = false;
    rn::Renderer r(*dev);
    JAGE_CHECK(r.init(error));
    rn::StoreRangeTest::limit(r, 128ull << 20);
    jage::ecs::World world;
    rn::HlodScene hs;
    rn::HlodSceneSpec spec;
    spec.instances = instances; spec.extent = 40000.0f * std::sqrt(static_cast<float>(instances) / 1000000.0f); spec.seed = 7; spec.bake = false;
    JAGE_CHECK(rn::build_hlod_scene(r, world, spec, settings, hs, error));
    std::size_t total = 0, entries = 0;
    for (const auto& p : poses) {
        jage::scene::Transform* cam = world.get<jage::scene::Transform>(hs.camera);
        cam->position = {p[0], p[1], p[2]};
        cam->rotation = rn::quat_from_euler_degrees(p[3], p[4], 0);
        world.advance_tick();
        std::vector<std::uint8_t> warm;
        JAGE_CHECK(r.render_to_image(world, settings, warm, error));
        Run cpu, gpu_run;
        JAGE_CHECK(render(r, world, settings, rn::CullStage::Cpu, cpu, error));
        if (!native_gpu) workers(1);
        JAGE_CHECK(render(r, world, settings, native_gpu ? rn::CullStage::Gpu : rn::CullStage::Cpu, gpu_run, error));
        if (!native_gpu) workers(0);
        JAGE_CHECK(gpu_run.gpu == native_gpu);
        if (instances == 1000000) JAGE_CHECK(r.store_layout().buffer_bytes > r.store_reach() && r.store_layout().record_offset == 0);
        JAGE_CHECK(cpu.stats.store_unreachable == 0 && gpu_run.stats.store_unreachable == 0);
        std::printf("    reach %llu, store %llu bytes, GPU camera %d, GPU shadows %d, unreachable %u/%u\n",
                    static_cast<unsigned long long>(r.store_reach()), static_cast<unsigned long long>(r.store_layout().buffer_bytes),
                    gpu_run.gpu, gpu_run.stats.gpu_shadow_cull, cpu.stats.store_unreachable, gpu_run.stats.store_unreachable);
        total += mismatches(cpu.lists, gpu_run.lists);
        entries += cpu.lists.size();
        JAGE_CHECK(pixels_apart(cpu.image, gpu_run.image) == 0);
        JAGE_CHECK(same_counts(cpu.stats, gpu_run.stats));
    }
    std::printf("    %u instances: %zu list words, %zu mismatches, tables made in %.1f ms\n", instances, entries, total, r.stats().cull_rebuild_ms);
    JAGE_CHECK(total == 0 && entries > 0);
    std::printf("    million case %.4f minutes\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() / 60.0);
    if (const char* bench = std::getenv("JAGE_STORE_BENCH"); bench && std::string_view(bench) == "1" && instances == 1000000 && native_gpu && dev->capabilities().max_storage_range >= 0xFFFFFFFFull)
        measure_windows(r, world, hs, settings);
}

namespace {
struct Arrival {
    Bench b;
    jage::ecs::Entity group{}, fine{}, coarse{};
    static constexpr std::uint64_t kFine = 5000;
    bool open() {
        if (!b.ready(false)) return false;
        for (std::size_t i = 1; i < b.ts.entities.size(); ++i) b.world.get<rn::MeshRenderer>(b.ts.entities[i])->layers = 0;
        b.world.get<rn::Camera>(b.ts.camera)->msaa = 1;
        b.settings.msaa = 1;
        b.settings.local_shadow_cache = false;
        b.settings.depth_normals_prepass = true;
        const jage::schema::Vec3 at{0, 1.25f, 2.5f};
        group = b.world.create<jage::scene::Transform, rn::LodGroup>();
        b.world.get<jage::scene::Transform>(group)->position = at;
        auto& g = *b.world.get<rn::LodGroup>(group);
        g.size = 2;
        g.cross_fade = true;
        g.levels.push_back({0.1f, 0});
        g.levels.push_back({0.001f, 0});
        fine = b.add(at, 0, b.ts.materials[0], kFine);
        coarse = b.add(at, b.ts.mesh_cube, b.ts.materials[0], kFine + 2);
        for (const auto entity : {fine, coarse}) {
            b.world.get<jage::scene::Transform>(entity)->scale = {2, 2, 2};
            JAGE_CHECK(b.world.add(entity, jage::ecs::type_id<rn::LodMember>()));
            *b.world.get<rn::LodMember>(entity) = {{group.id()}, entity.id() == fine.id() ? 0u : 1u};
        }
        b.world.advance_tick();
        return true;
    }
    bool frame(rn::CullStage stage, Run& out) {
        b.world.advance_tick();
        std::string error;
        if (!render(*b.r, b.world, b.settings, stage, out, error)) {
            std::printf("    arrival: %s\n", error.c_str());
            JAGE_CHECK(false);
            return false;
        }
        return true;
    }
    unsigned views(const Run& run, jage::ecs::Entity entity) {
        std::vector<ListEntry> entries;
        JAGE_CHECK(entries_of(run.lists, entries));
        unsigned mask = 0;
        for (const auto& e : entries) if (b.r->store_entity(e.slot & rn::kVisibleIndex) == entity.id()) {
            if (e.view == 0) mask |= 1;
            else if (e.view <= b.r->shadow_views().size() && b.r->shadow_views()[e.view - 1].kind == 0) mask |= 2;
            else mask |= 4;
        }
        return mask;
    }
};
}  // namespace

JAGE_TEST(cullgpu, changing_values_keep_the_opaque_level_in_depth_and_motion_frames) {
    for (const auto targets : {rn::ForwardTargets::Depth, rn::ForwardTargets::Motion}) {
        Arrival scene;
        if (!scene.open()) return;
        auto& b = scene.b;
        if (!b.dev->capabilities().hdr_targets) return;
        b.settings.aa_method = rn::AaMethod::None;
        b.settings.scene_hdr = true;
        b.settings.forward_targets = targets;
        b.world.get<jage::scene::Transform>(scene.fine)->scale.x = -2;
        if (targets == rn::ForwardTargets::Motion) {
            const auto id = b.r->create_mesh("packed");
            auto* mesh = b.r->dynamic_mesh(id);
            if (!mesh) { JAGE_CHECK(false); return; }
            JAGE_CHECK(mesh->set_vertex_stream(rn::packed_box_layout(), 24, rn::packed_box_vertices()));
            JAGE_CHECK(mesh->set_indices(rn::box_indices(0)));
            b.world.get<rn::MeshRenderer>(scene.fine)->mesh.id = id;
        } else b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
        rn::GpuMaterial rec;
        const auto add = [&] { return b.r->materials().add("arrival/tint", rec, "Lit", false, false); };
        const auto material = add();
        b.r->bind_material(Arrival::kFine + 1, material);
        b.r->bind_material(Arrival::kFine + 3, material);
        Run run;
        if (!scene.frame(rn::CullStage::Cpu, run)) return;
        JAGE_CHECK(run.stats.motion_depth && run.stats.velocity == (targets == rn::ForwardTargets::Motion));
        if (targets == rn::ForwardTargets::Motion)
            JAGE_CHECK(std::ranges::any_of(b.r->buckets(), [&](const auto& bucket) { return bucket.material == material && bucket.layout != 0; }));
        JAGE_CHECK((scene.views(run, scene.fine) & 3u) == 3);
        if (!jage::jobs::started()) jage::jobs::start();
        b.r->set_threaded_pipelines(true, 0, 0);
        for (unsigned frame = 0; frame < 5; ++frame) {
            rec.base_color[0] = static_cast<float>(frame + 1) / 8;
            JAGE_CHECK(add() == material);
            if (!scene.frame(rn::CullStage::Cpu, run)) break;
            JAGE_CHECK(run.stats.lod_groups_checked != 0 && run.stats.lod_fallback_searches == 0);
            JAGE_CHECK((scene.views(run, scene.fine) & 3u) == 3 && scene.views(run, scene.coarse) == 0);
        }
        b.r->set_threaded_pipelines(false);
    }
}

JAGE_TEST(cullgpu, a_split_screen_reports_the_frame_cameras_level) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    b.world.get<rn::Camera>(b.ts.camera)->viewport = {0, 0, 0.5f, 1};
    const auto other = b.world.create<jage::scene::Transform, rn::Camera>();
    b.world.get<jage::scene::Transform>(other)->position = {0, 1, 50};
    auto* camera = b.world.get<rn::Camera>(other);
    camera->priority = -1;
    camera->viewport = {0.5f, 0, 0.5f, 1};
    Run run;
    for (const bool complete : {false, true}) {
        if (complete) b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
        if (!scene.frame(rn::CullStage::Cpu, run)) return;
        const auto pick = b.r->lod_choice(scene.group.id());
        JAGE_CHECK(run.stats.cameras == 2 && pick.wanted == 0 && pick.drawn == (complete ? 0u : 1u));
        JAGE_CHECK((scene.views(run, complete ? scene.fine : scene.coarse) & 1u) != 0);
    }
}

JAGE_TEST(cullgpu, a_probe_does_not_consume_the_frame_cameras_program_check) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    const auto probe = b.world.create<jage::scene::Transform, rn::ReflectionProbe>();
    auto* p = b.world.get<rn::ReflectionProbe>(probe);
    p->resolution = 16;
    p->culling_mask = 0;
    b.settings.cull_stage = rn::CullStage::Cpu;
    b.settings.forward_targets = rn::ForwardTargets::Motion;
    Run run;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    if (!jage::jobs::started()) jage::jobs::start();
    b.r->set_threaded_pipelines(true, 0, 0);
    b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
    b.r->bind_material(Arrival::kFine + 1, b.ts.materials[3]);
    b.world.advance_tick();
    std::string error;
    jage::assets::Image strip;
    JAGE_CHECK(b.r->capture_reflection_probe(b.world, b.settings, probe.id(), strip, error));
    if (scene.frame(rn::CullStage::Cpu, run)) {
        JAGE_CHECK(run.stats.lod_groups_checked != 0 && b.r->lod_choice(scene.group.id()).drawn == 1);
        JAGE_CHECK((scene.views(run, scene.coarse) & 3u) == 3 && scene.views(run, scene.fine) == 0);
    }
    b.r->set_threaded_pipelines(false);
}

JAGE_TEST(cullgpu, an_authored_empty_level_hides_and_fades_without_fallback) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    b.world.destroy(scene.fine);
    Run run;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(run.stats.lod_fallback_searches == 0 && b.r->lod_choice(scene.group.id()).drawn == 0);
    JAGE_CHECK(scene.views(run, scene.coarse) == 0);
    auto* group = b.world.get<rn::LodGroup>(scene.group);
    group->levels[0].fade_width = 1;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(run.stats.lod_fallback_searches == 0 && run.stats.lod_fading != 0);
    JAGE_CHECK((scene.views(run, scene.coarse) & 1u) != 0);
}

JAGE_TEST(cullgpu, a_renderer_without_a_mesh_is_no_part_of_the_level) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    b.world.get<rn::MeshRenderer>(scene.fine)->mesh.id = 0;
    Run run;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->lod_choice(scene.group.id()).drawn == 0 && scene.views(run, scene.coarse) == 0);
}

JAGE_TEST(cullgpu, an_empty_runtime_submesh_does_not_hide_the_other_parts) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    const auto id = b.r->create_mesh("sparse");
    auto* mesh = b.r->dynamic_mesh(id);
    const jage::schema::Vec3 vertices[] = {{-1, -1, 0}, {1, -1, 0}, {0, 1, 0}};
    const std::uint32_t indices[] = {0, 1, 2};
    if (!mesh) { JAGE_CHECK(false); return; }
    mesh->set_submesh_count(2);
    JAGE_CHECK(mesh->set_positions(vertices) && mesh->set_indices(indices) && mesh->set_indices(indices, 1));
    b.world.get<rn::MeshRenderer>(scene.fine)->mesh.id = id;
    const auto part = b.add({0, 1, 2}, 0, b.ts.materials[0], 5100);
    b.world.get<rn::MeshRenderer>(part)->mesh.id = rn::Renderer::submesh_id(id, 1);
    JAGE_CHECK(b.world.add(part, jage::ecs::type_id<rn::LodMember>()));
    *b.world.get<rn::LodMember>(part) = {{scene.group.id()}, 0};
    Run run;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->bound_mesh(rn::Renderer::submesh_id(id, 1)) != 0);
    JAGE_CHECK(mesh->set_indices({}, 1));
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->bound_mesh(rn::Renderer::submesh_id(id, 1)) == 0);
    JAGE_CHECK((scene.views(run, scene.fine) & 1u) != 0 && scene.views(run, scene.coarse) == 0);
}

JAGE_TEST(cullgpu, a_texture_without_a_store_key_is_not_a_removed_texture) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    const std::uint8_t pixel[] = {192, 192, 192, 255};
    jage::rhi::TextureDesc desc;
    desc.width = desc.height = 1;
    desc.format = jage::rhi::Format::RGBA8Srgb;
    desc.usage = jage::rhi::TextureUsage::Sampled | jage::rhi::TextureUsage::Bindless | jage::rhi::TextureUsage::CopyDest;
    desc.upload_state = jage::rhi::ResourceState::ShaderRead;
    const auto baked = b.dev->create_texture(desc, pixel);
    if (!baked.valid()) { JAGE_CHECK(false); return; }
    rn::GpuMaterial rec;
    rec.sampler = b.r->textures().sampler();
    rec.base_map = b.dev->bindless_index(baked);
    JAGE_CHECK(rec.base_map != 0 && b.r->textures().key_of(rec.base_map).empty());
    const auto material = b.r->materials().add("arrival/baked", rec, "Lit", false, false);
    JAGE_CHECK(!b.r->materials().texture_sources(material).empty());
    b.r->bind_material(Arrival::kFine + 1, material);
    b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
    Run run;
    if (scene.frame(rn::CullStage::Cpu, run))
        JAGE_CHECK((scene.views(run, scene.fine) & 1u) != 0 && scene.views(run, scene.coarse) == 0);
    b.r.reset();
    b.dev->destroy(baked);
}

JAGE_TEST(cullgpu, a_missing_part_names_its_asset_once_across_rechecks) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    unsigned warnings = 0;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* data) {
        if (d.severity == jage::core::Severity::Warning && d.message.find("mesh asset 5000") != std::string_view::npos)
            ++*static_cast<unsigned*>(data);
    }, &warnings);
    Run run;
    for (unsigned i = 0; i < 3; ++i) {
        b.r->bind_material(Arrival::kFine + 1, b.ts.materials[i % 2]);
        if (!scene.frame(rn::CullStage::Cpu, run)) break;
        JAGE_CHECK(run.stats.lod_groups_checked != 0);
    }
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(warnings == 1);
}

JAGE_TEST(cullgpu, a_missing_near_mesh_draws_its_coarse_member_in_the_camera_and_sun) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    b.settings.shadow_lod_threshold = 1;
    b.settings.shadow_lod_groups = true;
    Run run;
    for (const auto stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(b.dev->capabilities())) continue;
        b.r->bind_mesh(Arrival::kFine, 0);
        if (!scene.frame(stage, run)) return;
        JAGE_CHECK((scene.views(run, scene.coarse) & 3u) == 3 && scene.views(run, scene.fine) == 0);
        b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
        b.settings.shadow_lod_threshold = 0;
        if (!scene.frame(stage, run)) return;
        JAGE_CHECK((scene.views(run, scene.fine) & 3u) == 3 && scene.views(run, scene.coarse) == 0);
        b.settings.shadow_lod_threshold = 1;
    }
}

JAGE_TEST(cullgpu, finer_levels_join_the_same_mesh_and_keep_the_whole_box) {
    Bench b;
    if (!b.ready(false)) return;
    auto& store = b.r->meshes();
    jage::assets::MeshBlob blob;
    blob.lods.push_back({rn::make_cube(2), 0, 1});
    blob.lods.push_back({rn::make_cube(1.5f), 0, 0.3f});
    blob.lods.push_back({rn::make_cube(1), 0, 0.1f});
    auto data = rn::MeshStore::prepare(blob);
    const std::span<const rn::MeshStore::PreparedLod> levels(data);
    const auto id = store.add_prepared("arrival/box", levels.last(1));
    const auto* mesh = store.mesh(id);
    JAGE_CHECK(mesh && mesh->bounds_min.x == -1 && mesh->bounds_max.x == 1);
    if (!mesh) return;
    const auto coarse = mesh->lods.front();
    const auto radius = mesh->bounds_radius;
    const auto before = store.serial();
    data[0].vertices.front().px = 3;
    JAGE_CHECK(!store.add_levels(id, levels.first(2)) && store.serial() == before && mesh->lods.size() == 1);
    data[0].vertices.front().px = 1;
    JAGE_CHECK(store.add_levels(id, levels.first(1)) && store.serial() == before + 1);
    if (mesh->lods.size() != 2) { JAGE_CHECK(false); return; }
    JAGE_CHECK(mesh->lods[1].screen_fraction == 0.3f && mesh->lods[1].vertex_offset == coarse.vertex_offset);
    JAGE_CHECK(!store.add_levels(id, levels.first(1)));
    JAGE_CHECK(store.add_levels(id, levels.subspan(1, 1)));
    JAGE_CHECK(store.find("arrival/box") == id && mesh->bounds_radius == radius && mesh->lods.size() == 3);
    JAGE_CHECK(mesh->lods.back().screen_fraction == 0.1f && mesh->lods.back().index_offset == coarse.index_offset);
    JAGE_CHECK(mesh->geometry && mesh->geometry->positions.front() == 1);
}

JAGE_TEST(cullgpu, a_wider_coarse_level_keeps_the_same_box_in_every_upload_order) {
    Bench b;
    if (!b.ready(false)) return;
    auto& store = b.r->meshes();
    jage::assets::MeshBlob blob;
    blob.lods.push_back({rn::make_cube(2), 0, 1});
    blob.lods.push_back({rn::make_cube(4), 0, 0.3f});
    const auto data = rn::MeshStore::prepare(blob);
    const std::span<const rn::MeshStore::PreparedLod> levels(data);
    const auto full = store.add_prepared("box/whole", levels);
    const auto small = store.add_prepared("box/coarse", levels.last(1));
    const auto large = store.add_prepared("box/fine", levels.first(1));
    const auto same = [&](std::uint32_t id) {
        const auto* mesh = store.mesh(id);
        const auto* reference = store.mesh(full);
        if (!mesh || !reference) return false;
        float lo[4], hi[4];
        rn::world_bounds(rn::Mat4::translation(0, 0, 0), *mesh, lo, hi);
        return mesh->bounds_radius == reference->bounds_radius && mesh->bounds_min.x == -1 && mesh->bounds_max.x == 1 &&
               lo[0] == -2 && hi[0] == 2 && lo[1] == -2 && hi[1] == 2 && lo[2] == -2 && hi[2] == 2;
    };
    JAGE_CHECK(same(full) && same(small) && same(large));
    JAGE_CHECK(store.add_levels(small, levels.first(1)) && store.add_levels(large, levels.last(1)));
    JAGE_CHECK(same(small) && same(large) && store.mesh(small)->lods.size() == 2 && store.mesh(large)->lods.size() == 2);
}

JAGE_TEST(cullgpu, joined_parts_follow_level_numbers_after_either_part_grows) {
    Bench b;
    if (!b.ready(false)) return;
    auto& store = b.r->meshes();
    const auto levels = [](float scale) {
        jage::assets::MeshBlob blob;
        for (const float f : {1.0f, 0.75f, 0.5f, 0.25f}) blob.lods.push_back({rn::make_cube(2), 0, f * scale});
        return rn::MeshStore::prepare(blob);
    };
    const auto a = levels(1), bdata = levels(0.5f);
    const rn::MeshStore::PreparedLod sparse[] = {a[0], a[2], a[3]};
    const rn::MeshStore::PreparedLod ends[] = {bdata[0], bdata[3]};
    const auto first = store.add_prepared("parts/first", sparse);
    const auto second = store.add_prepared("parts/second", ends);
    const std::uint32_t parts[] = {first, second};
    store.join_levels(parts);
    const auto* mesh = store.mesh(first);
    if (!mesh || !second) { JAGE_CHECK(false); return; }
    const auto near = [](float x, float y) { return std::abs(x - y) < 0.00001f; };
    JAGE_CHECK(near(mesh->lods[1].screen_fraction, 0.375f));
    JAGE_CHECK(store.add_levels(second, std::span(bdata).subspan(1, 2)));
    JAGE_CHECK(near(mesh->lods[1].screen_fraction, 0.25f) && near(mesh->lods[2].screen_fraction, 0.125f));
    JAGE_CHECK(store.add_levels(first, std::span(a).subspan(1, 1)));
    JAGE_CHECK(mesh->lods.size() == 4 && near(mesh->lods[1].screen_fraction, 0.375f) && near(mesh->lods[2].screen_fraction, 0.25f));
    store.release(second);
    JAGE_CHECK(near(mesh->lods[1].screen_fraction, 0.75f));
}

JAGE_TEST(cullgpu, the_other_parts_draw_the_authored_level_of_the_first) {
    Bench b;
    if (!b.ready(false)) return;
    auto& store = b.r->meshes();
    jage::assets::MeshBlob blob;
    for (const float f : {1.0f, 0.1f, 0.01f, 0.001f}) blob.lods.push_back({rn::make_cube(2), 0, f});
    const auto data = rn::MeshStore::prepare(blob);
    const std::span<const rn::MeshStore::PreparedLod> levels(data);
    const auto first = store.add_prepared("parts/coarse", levels.last(2));
    const auto other = store.add_prepared("parts/whole", levels);
    const auto entity = b.add({0, 1, 2}, first, b.ts.materials[0], 5100);
    const std::uint32_t parts[] = {first, other};
    b.r->bind_mesh_parts(5100, parts);
    auto* mr = b.world.get<rn::MeshRenderer>(entity);
    mr->materials.push_back(mr->material);
    mr->materials.push_back(mr->material);
    b.world.advance_tick();
    Run run;
    std::string error;
    for (const auto wanted : {2u, 1u, 0u}) {
        if (wanted < 2) JAGE_CHECK(store.add_levels(first, levels.subspan(wanted, 1)));
        if (!render(*b.r, b.world, b.settings, rn::CullStage::Cpu, run, error)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(b.r->lod_choice(entity.id()).drawn == wanted);
        JAGE_CHECK(std::ranges::any_of(b.r->buckets(), [&](const auto& bucket) { return bucket.mesh == other && bucket.lod == wanted; }));
    }
}

JAGE_TEST(cullgpu, rejected_levels_name_the_mesh_and_the_reason) {
    Bench b;
    if (!b.ready(false)) return;
    auto& store = b.r->meshes();
    jage::assets::MeshBlob blob;
    blob.lods.push_back({rn::make_cube(2), 0, 1});
    blob.lods.push_back({rn::make_cube(1), 0, 0.3f});
    auto data = rn::MeshStore::prepare(blob);
    const std::span<const rn::MeshStore::PreparedLod> levels(data);
    const auto handle = store.add_prepared("refused/append", levels.last(1));
    data.front().vertices.front().px = 4;
    unsigned seen = 0;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* data_out) {
        if (d.message.find("outside") == std::string_view::npos) return;
        auto& mask = *static_cast<unsigned*>(data_out);
        if (d.message.find("refused/start") != std::string_view::npos) mask |= 1;
        if (d.message.find("refused/append") != std::string_view::npos) mask |= 2;
    }, &seen);
    const auto start = store.add_prepared("refused/start", levels.first(1));
    const auto appended = store.add_levels(handle, levels.first(1));
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(handle && !start && !appended && seen == 3 && store.mesh(handle)->lods.size() == 1);
}

JAGE_TEST(cullgpu, a_complete_group_keeps_its_camera_cost) {
    if (!std::getenv("JAGE_LOD_BENCH")) return;
    Bench b;
    if (!b.ready(false)) return;
    constexpr unsigned groups = 4096;
    for (unsigned i = 0; i < groups; ++i) {
        const auto e = b.add({0, 1, -8}, b.ts.mesh_cube, b.ts.materials[0], 5000 + 2 * i);
        JAGE_CHECK(b.world.add(e, jage::ecs::type_id<rn::LodGroup>()) && b.world.add(e, jage::ecs::type_id<rn::LodMember>()));
        auto& g = *b.world.get<rn::LodGroup>(e);
        g.size = 0.1f;
        g.levels.push_back({0, 0});
        *b.world.get<rn::LodMember>(e) = {{e.id()}, 0};
        b.world.get<rn::MeshRenderer>(e)->layers = 0;
    }
    b.world.advance_tick();
    b.settings.shadows = false;
    b.settings.cull_stage = rn::CullStage::Cpu;
    std::vector<std::uint8_t> image;
    std::string error;
    std::vector<std::int64_t> samples;
    for (int i = 0; i < 36; ++i) {
        if (!b.r->render_to_image(b.world, b.settings, image, error)) { JAGE_CHECK(false); return; }
        if (i >= 5) samples.push_back(jage::core::latest_value("range-cells", false));
    }
    std::sort(samples.begin(), samples.end());
    JAGE_CHECK(samples.front() > 0);
    JAGE_CHECK(b.r->stats().lod_group_picks == groups && b.r->stats().lod_fallback_searches == 0);
    std::printf("    %u complete groups, range-cells in ns (p25, median, p75) %lld %lld %lld\n", groups,
                static_cast<long long>(samples[7]), static_cast<long long>(samples[15]), static_cast<long long>(samples[23]));
}

JAGE_TEST(cullgpu, the_camera_and_sun_follow_a_mesh_that_gains_its_near_level) {
    Bench b;
    if (!b.ready(false)) return;
    jage::assets::MeshBlob blob;
    blob.lods.push_back({rn::make_cube(2), 0, 1});
    blob.lods.push_back({rn::make_cube(1), 0, 0.01f});
    const auto data = rn::MeshStore::prepare(blob);
    const std::span<const rn::MeshStore::PreparedLod> levels(data);
    auto& store = b.r->meshes();
    const auto mesh = store.add_prepared("arrival/near", levels.last(1));
    JAGE_CHECK(mesh != 0);
    const auto entity = b.add({0, 1.25f, 2.5f}, mesh, b.ts.materials[0], 5000);
    b.world.advance_tick();
    std::string error;
    Run run;
    for (const auto expected : {1u, 0u}) {
        if (expected == 0) JAGE_CHECK(store.add_levels(mesh, levels.first(1)));
        for (const auto stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
            if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(b.dev->capabilities())) continue;
            JAGE_CHECK(render(*b.r, b.world, b.settings, stage, run, error));
            const auto choice = b.r->lod_choice(entity.id());
            JAGE_CHECK(choice.wanted == 0 && choice.drawn == expected && b.r->bound_mesh(5000) == mesh);
        }
    }
}

JAGE_TEST(cullgpu, a_near_group_keeps_its_coarse_level_until_the_fine_one_arrives) {
    constexpr std::uint32_t width = 320, height = 180, columns = 5;
    jage::assets::Image sheet;
    sheet.width = width * columns;
    sheet.height = height * 2;
    sheet.pixels.resize(sheet.width * sheet.height * 4);
    for (const bool fade : {false, true}) {
        Arrival scene;
        if (!scene.open()) return;
        auto& b = scene.b;
        b.settings.lod_arrival_fade = fade;
        b.settings.lod_cross_fade_duration = 0.5f;
        auto depth = std::make_unique<DepthReader>(*b.dev, rn::RenderPassEvent::AfterRenderingPrePasses);
        auto velocity = std::make_unique<rn::test::VelocityReader>(*b.dev);
        auto* z = depth.get();
        auto* motion = velocity.get();
        b.r->add_feature(std::move(depth));
        b.r->add_feature(std::move(velocity));
        Run run;
        std::vector<std::uint8_t> coarse;
        std::vector<float> coarse_depth, fine_depth, coarse_motion, fine_motion;
        for (unsigned frame = 0; frame <= 15; ++frame) {
            b.settings.time_seconds = static_cast<double>(frame) / 8;
            if (!fade && frame >= 8 && frame <= 12) {
                for (const auto member : {scene.fine, scene.coarse})
                    b.world.get<jage::scene::Transform>(member)->position.x = frame % 2 == 0 ? 0.1f : 0.0f;
            }
            if (frame == 10) b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
            if (!scene.frame(rn::CullStage::Cpu, run)) return;
            const auto group = b.r->lod_choice(scene.group.id());
            const auto member = b.r->lod_choice(scene.coarse.id());
            JAGE_CHECK(group.wanted == 0 && group.drawn == (frame < 10 ? 1u : 0u));
            JAGE_CHECK(member.wanted == group.wanted && member.drawn == group.drawn);
            JAGE_CHECK(run.stats.lod_group_picks == 1 && run.stats.lod_fallback_searches == (frame < 10 ? 1u : 0u));
            const bool fading = fade && frame >= 10 && frame < 14;
            JAGE_CHECK(((scene.views(run, scene.coarse) & 3u) == 3) == (frame < 10 || fading));
            JAGE_CHECK(((scene.views(run, scene.fine) & 3u) == 3) == (frame >= 10));
            JAGE_CHECK((run.stats.lod_fading != 0) == fading);
            if (frame == 8 && !fade) coarse_motion = motion->pixels();
            if (frame == 9) { coarse = run.image; coarse_depth = z->depth(); }
            if (frame == 10 && !fade) {
                fine_depth = z->depth();
                fine_motion = motion->pixels();
                JAGE_CHECK(z->saw_depth && motion->saw_velocity && fine_motion.size() == width * height * 2);
                JAGE_CHECK(coarse != run.image && coarse_depth != fine_depth && fine_depth.size() == width * height);
            }
            if (frame == 12 && !fade) {
                JAGE_CHECK(std::ranges::any_of(fine_motion, [](float v) { return std::fabs(v) > 1; }));
                JAGE_CHECK(coarse_motion != fine_motion && z->depth() == fine_depth && motion->pixels() == fine_motion);
            }
            if (frame >= 9 && frame <= 14 && frame != 13 && run.image.size() == width * height * 4) {
                const auto col = std::min(frame - 9, columns - 1);
                for (std::uint32_t y = 0; y < height; ++y)
                    std::memcpy(sheet.pixels.data() + ((y + (fade ? height : 0u)) * sheet.width + col * width) * 4,
                                run.image.data() + y * width * 4, width * 4);
            }
        }
        JAGE_CHECK(run.stats.cull_compared == 0);
    }
    if (const char* path = std::getenv("JAGE_LOD_PICTURE"); path && *path)
        JAGE_CHECK(jage::platform::write_file(path, jage::assets::encode_png(sheet)));
}

JAGE_TEST(cullgpu, a_partial_group_skips_a_missing_material_and_uses_the_nearest_whole_level) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    auto* g = b.world.get<rn::LodGroup>(scene.group);
    g->levels[0].screen_height = 0.95f;
    g->levels[1].screen_height = 0.1f;
    g->levels.push_back({0.01f, 0});
    b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
    const auto far = b.add({0, 1, 2}, b.ts.mesh_cube, b.ts.materials[0], 5004);
    const auto second = b.add({0, 1, 2}, b.ts.mesh_cube, b.ts.materials[1], 5006);
    for (const auto entity : {far, second}) {
        JAGE_CHECK(b.world.add(entity, jage::ecs::type_id<rn::LodMember>()));
        *b.world.get<rn::LodMember>(entity) = {{scene.group.id()}, entity.id() == far.id() ? 2u : 1u};
    }
    b.world.get<rn::MeshRenderer>(second)->material.id = 5101;
    b.settings.debug_view = rn::kLodDebugView;
    Run run;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    const auto selection = b.r->lod_choice(scene.group.id());
    JAGE_CHECK(selection.wanted == 1 && selection.drawn == 2 && scene.views(run, scene.coarse) == 0);
    const auto striped = run.image;
    b.r->bind_mesh(5004, 0);
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->lod_choice(scene.group.id()).drawn == 0 && striped != run.image);
    b.r->bind_mesh(Arrival::kFine, 0);
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->lod_choice(scene.group.id()).drawn == rn::cull::kNone);
    b.r->bind_material(5101, b.ts.materials[1]);
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->lod_choice(scene.group.id()).drawn == 1 && (scene.views(run, scene.coarse) & 1u) != 0);
}

JAGE_TEST(cullgpu, a_group_that_leaves_in_the_frame_of_a_table_reset_keeps_no_timed_fade) {
    jage::rhi::DeviceDesc desc;
    desc.backend = jage::rhi::Backend::Null;
    desc.prefer_native = false;
    const auto device = jage::rhi::create_device(desc);
    JAGE_CHECK(device != nullptr);
    if (!device) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*device);
    rn::RenderSettings settings;
    settings.cull_stage = rn::CullStage::Cpu;
    const std::array<std::uint32_t, rn::cull::kViewWords> view{};
    rn::StoreRangeTest::cull_rows(renderer, settings, {}, view);
    jage::ecs::World world;
    std::array<jage::ecs::Entity, 4> groups;
    for (auto& e : groups) {
        e = world.create<jage::scene::Transform, rn::LodGroup>();
        auto& group = *world.get<rn::LodGroup>(e);
        group.levels.push_back({0.1f, 0});
        group.cross_fade = group.animate_cross_fade = true;
    }
    const auto fades = [&] { world.advance_tick(); return rn::StoreRangeTest::follow_groups(renderer, world, settings); };
    const auto all = fades();
    world.destroy(groups[0]);
    const auto left = fades();
    world.destroy(groups[1]);
    rn::StoreRangeTest::reset_cull(renderer);
    const auto reset = fades();
    rn::StoreRangeTest::reset_cull(renderer);
    const auto again = fades();
    std::printf("    timed fades: %zu of 4 groups, %zu after one left, %zu after one left in a reset, %zu after a reset alone\n", all, left, reset, again);
    JAGE_CHECK(all == 4 && left == 3 && reset == 2 && again == 2);
}

JAGE_TEST(cullgpu, unrelated_streaming_leaves_the_group_checks_at_rest) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    const std::uint8_t pixel[4] = {128, 128, 128, 255};
    auto& textures = b.r->textures();
    JAGE_CHECK(textures.add_rgba8("other/map", 1, 1, pixel, true) != 0);
    Run run;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(run.stats.lod_groups_checked == 1 && b.r->lod_choice(scene.group.id()).drawn == 1);
    JAGE_CHECK(textures.remove("other/map"));
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(run.stats.lod_groups_checked == 0 && b.r->lod_choice(scene.group.id()).drawn == 1);
    const auto extra = b.add({0, 1, 1}, b.ts.mesh_cube, b.ts.materials[0], 5100);
    JAGE_CHECK(b.world.add(extra, jage::ecs::type_id<rn::LodGroup>()) && b.world.add(extra, jage::ecs::type_id<rn::LodMember>()));
    b.world.get<rn::LodGroup>(extra)->levels.push_back({0, 0});
    *b.world.get<rn::LodMember>(extra) = {{extra.id()}, 0};
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(run.stats.lod_groups_checked == 1 && run.stats.lod_group_picks == 2);
}

JAGE_TEST(cullgpu, a_level_needs_the_texture_its_material_reads) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    auto& textures = b.r->textures();
    const std::uint8_t texel[4] = {128, 128, 128, 255};
    rn::GpuMaterial rec;
    rec.sampler = textures.sampler();
    rec.base_map = textures.add_rgba8("arrival/map", 1, 1, texel, true);
    JAGE_CHECK(rec.base_map != 0);
    const auto material = b.r->materials().add("arrival/material", rec, "Lit", false, false);
    b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
    b.r->bind_material(Arrival::kFine + 1, material);
    Run run;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->lod_choice(scene.group.id()).drawn == 0);
    JAGE_CHECK(textures.remove("arrival/map"));
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->lod_choice(scene.group.id()).drawn == 1 && scene.views(run, scene.fine) == 0);
    b.r->bind_material(Arrival::kFine + 1, b.ts.materials[0]);
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->lod_choice(scene.group.id()).drawn == 0);
}

JAGE_TEST(cullgpu, an_awaited_member_holds_its_level_until_a_failed_read_ends_the_wait) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
    constexpr std::uint64_t id = 0x5e1ea5e000005102ull;
    b.world.get<rn::MeshRenderer>(scene.fine)->material.id = id;
    b.r->set_await_assets(true);
    b.r->set_asset_awaiter([](std::span<const std::uint64_t>) {});
    Run run;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->awaits_asset(id) && b.r->lod_choice(scene.group.id()).drawn == 1);
    JAGE_CHECK(b.r->lod_choice(scene.fine.id()).drawn == 1);
    b.r->finish_awaited_asset(id, false);
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(!b.r->awaits_asset(id) && b.r->lod_choice(scene.group.id()).drawn == 0);
    JAGE_CHECK((scene.views(run, scene.fine) & 1u) != 0 && scene.views(run, scene.coarse) == 0);
}

JAGE_TEST(cullgpu, a_failed_mesh_ends_the_level_wait_without_replacing_its_failure_display) {
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    constexpr std::uint64_t id = 0x5e1ea5e000005104ull;
    b.world.get<rn::MeshRenderer>(scene.fine)->mesh.id = id;
    b.r->set_await_assets(true);
    b.r->set_asset_awaiter([](std::span<const std::uint64_t>) {});
    Run run;
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(b.r->awaits_asset(id) && b.r->lod_choice(scene.group.id()).drawn == 1);
    b.r->finish_awaited_asset(id, false);
    if (!scene.frame(rn::CullStage::Cpu, run)) return;
    JAGE_CHECK(!b.r->awaits_asset(id) && b.r->lod_choice(scene.group.id()).drawn == 0);
    JAGE_CHECK(scene.views(run, scene.fine) == 0 && scene.views(run, scene.coarse) == 0);
}

JAGE_TEST(cullgpu, a_finer_member_keeps_the_coarse_one_while_its_program_is_in_the_worker) {
    for (const bool stand_ins : {false, true}) {
        Arrival scene;
        if (!scene.open()) return;
        auto& b = scene.b;
        Run run;
        JAGE_CHECK(b.r->make_stand_in_surfaces());
        if (!scene.frame(rn::CullStage::Cpu, run)) return;
        if (!jage::jobs::started()) jage::jobs::start();
        b.r->set_stand_in_surfaces(stand_ins);
        b.r->set_threaded_pipelines(true, 0, 0);
        b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
        b.r->bind_material(Arrival::kFine + 1, b.ts.materials[3]);
        bool held = false, arrived = false;
        for (const jage::test::HangDeadline deadline; deadline.open();) {
            if (!scene.frame(rn::CullStage::Cpu, run)) break;
            if (b.r->lod_choice(scene.group.id()).drawn == 0) {
                arrived = (scene.views(run, scene.fine) & 1u) != 0;
                break;
            }
            JAGE_CHECK((scene.views(run, scene.coarse) & 1u) != 0 && scene.views(run, scene.fine) == 0);
            held = true;
        }
        b.r->set_threaded_pipelines(false);
        JAGE_CHECK(held && arrived);
    }
}

// No level of a group has its program yet: it draws in a plain surface as a single object does, and in its own once that is made.
JAGE_TEST(cullgpu, a_group_without_any_program_stands_in_a_plain_surface) {
    for (const bool stand_ins : {true, false}) {
        Arrival scene;
        if (!scene.open()) return;
        auto& b = scene.b;
        JAGE_CHECK(b.r->make_stand_in_surfaces());
        if (!jage::jobs::started()) jage::jobs::start();
        b.r->set_stand_in_surfaces(stand_ins);
        b.r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        // an object of the same form came before the group: the plain pipeline is there, the material's own waits for a step
        Run run;
        b.r->bind_mesh(Arrival::kFine + 2, 0);
        const auto before = b.add({0, 1.25f, 2.5f}, b.ts.mesh_sphere, b.ts.materials[0], 5004);
        bool stands = !stand_ins;
        for (const jage::test::HangDeadline deadline; deadline.open() && !stands;) {
            if (!scene.frame(rn::CullStage::Cpu, run)) return;
            stands = run.stats.stand_in_draws != 0 && run.stats.stand_in_waiting == 0;
        }
        JAGE_CHECK(stands);
        b.world.destroy(before);
        b.r->bind_mesh(Arrival::kFine + 2, b.ts.mesh_cube);
        b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
        int hidden = 0, plain = 0;
        bool own = false, first_plain = false;
        for (const jage::test::HangDeadline deadline; deadline.open() && !own;) {
            if (!scene.frame(rn::CullStage::Cpu, run)) break;
            const bool drawn = ((scene.views(run, scene.fine) | scene.views(run, scene.coarse)) & 1u) != 0;
            if (hidden + plain == 0) {
                JAGE_CHECK(b.r->threaded_jobs_unfinished() != 0);
                first_plain = drawn && b.r->lod_choice(scene.group.id()).drawn == 0 && run.stats.stand_in_draws != 0 && run.stats.stand_in_waiting == 0 &&
                              std::ranges::any_of(b.r->buckets(), [&](const rn::Bucket& bucket) {
                                  return bucket.mesh == b.ts.mesh_sphere && bucket.stands_for != 0xFFFFFFFFu && !bucket.undrawn;
                              });
            }
            own = drawn && b.r->stats().stand_in_draws == 0;
            hidden += drawn ? 0 : 1;
            plain += drawn && !own ? 1 : 0;
            if (!own) (void)b.r->step_threaded_pipelines();
        }
        std::printf("    %s: %d frames without the group, %d in a plain surface, first plain %d, waits %llu\n", stand_ins ? "with stand-ins" : "without", hidden, plain,
                    first_plain ? 1 : 0, static_cast<unsigned long long>(b.r->threaded_waits()));
        JAGE_CHECK(first_plain == stand_ins && (hidden == 0) == stand_ins);
        JAGE_CHECK(b.r->threaded_waits() == 0);
        JAGE_CHECK(own && b.r->lod_choice(scene.group.id()).drawn == 0 && (plain != 0) == stand_ins);
        b.r->set_threaded_pipelines(false);
    }
}

// A start makes no pipeline for surfaces nothing draws. A group that finds none asks for one, and it comes while the material's own is still held.
JAGE_TEST(cullgpu, a_start_makes_no_plain_pipeline_and_a_group_asks_for_the_one_it_lacks) {
    namespace r = jage::rhi;
    Arrival scene;
    if (!scene.open()) return;
    auto& b = scene.b;
    b.world.get<rn::MeshRenderer>(b.ts.entities[0])->layers = 0;
    b.r->bind_mesh(Arrival::kFine + 2, 0);
    const std::uint64_t self = jage::platform::current_thread_id();
    std::size_t all = 0, on_frame = 0, beside = 0;
    const auto count = [&] {
        for (const r::NotedObject& o : r::take_noted_objects()) {
            if (o.kind != "pipeline") continue;
            ++all;
            if (o.name == "renderer-stand-in") ++(o.thread == self ? on_frame : beside);
        }
    };
    r::note_objects(true);
    (void)r::take_noted_objects();
    JAGE_CHECK(b.r->make_stand_in_surfaces());
    count();
    const std::size_t at_start = all;
    if (!jage::jobs::started()) jage::jobs::start();
    b.r->set_stand_in_surfaces(true);
    b.r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    Run run;
    for (int i = 0; i < 3; ++i) JAGE_CHECK(scene.frame(rn::CullStage::Cpu, run));
    count();
    const std::size_t without_content = on_frame + beside;
    b.r->bind_mesh(Arrival::kFine, b.ts.mesh_sphere);
    int frames = 0;
    bool drawn = false;
    for (const jage::test::HangDeadline deadline; deadline.open() && !drawn;) {
        if (!scene.frame(rn::CullStage::Cpu, run)) break;
        ++frames;
        drawn = (scene.views(run, scene.fine) & 1u) != 0;
    }
    count();
    r::note_objects(false);
    std::printf("    %zu pipelines at the start, %zu plain ones without content, %zu on the frame and %zu beside it for a group that stands plain after %d frames, waits %llu\n", at_start, without_content,
                on_frame, beside, frames, static_cast<unsigned long long>(b.r->threaded_waits()));
    JAGE_CHECK(at_start == 0 && without_content == 0);
    JAGE_CHECK(drawn && run.stats.stand_in_draws != 0 && b.r->threaded_jobs_unfinished() != 0 && b.r->threaded_waits() == 0);
    JAGE_CHECK(on_frame == 0 && beside == 1);
    b.r->set_threaded_pipelines(false);
}

JAGE_TEST(cullgpu, lod_group_members_cross_fade_alike_on_both_stages) {
    Bench b;
    if (!b.ready()) return;
    // a group whose middle level's whole band fades into the next: every member decides through the group's words
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::LodGroup>()};
    const jage::ecs::Entity group = b.world.create(types);
    b.world.get<jage::scene::Transform>(group)->position = {0, 1, 1};
    rn::LodGroup* g = b.world.get<rn::LodGroup>(group);
    g->size = 1; g->cross_fade = true;
    g->levels.push_back({0.9f, 1}); g->levels.push_back({0.01f, 1}); g->levels.push_back({0.001f, 0});
    for (std::uint32_t l = 0; l < 3; ++l) {
        const jage::ecs::Entity m = b.add({0, 1, 1}, l == 1 ? b.ts.mesh_sphere : b.ts.mesh_cube, b.ts.materials[l], 5000 + l * 2);
        JAGE_CHECK(b.world.add(m, jage::ecs::type_id<rn::LodMember>()));
        *b.world.get<rn::LodMember>(m) = rn::LodMember{jage::schema::EntityRef{group.id()}, l};
    }
    b.world.advance_tick();
    (void)check_scene("lod-group", *b.r, b.world, b.settings);
    std::vector<std::uint8_t> img;
    std::string error;
    b.settings.cull_stage = rn::CullStage::Cpu;
    JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error) && b.r->stats().lod_fading >= 2);
    JAGE_CHECK(b.r->stats().lod_group_picks == 1 && b.r->stats().lod_fallback_searches == 0);
    const auto complete = img;
    b.settings.lod_arrival_fade = true;
    JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error) && img == complete);
    JAGE_CHECK(b.r->stats().lod_group_picks == 1 && b.r->stats().lod_fallback_searches == 0);
}

// The far cell of a_far_cell_submits_nothing_in_any_pass: a shadowed spot over 48 one-level groups 28 to 34 m ahead, drawn within 5.8 m.
namespace {
std::vector<jage::ecs::Entity> far_cell(Bench& b) {
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity lamp = b.world.create(light_types);
    b.world.get<jage::scene::Transform>(lamp)->position = {0, 4, -24.5f};
    b.world.get<jage::scene::Transform>(lamp)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Light* l = b.world.get<rn::Light>(lamp);
    l->kind = rn::LightKind::Spot; l->range = 9; l->spot_angle = 120; l->intensity = 4; l->shadows = true;
    std::vector<jage::ecs::Entity> far;
    for (std::uint32_t i = 0; i < 48; ++i) {
        const jage::ecs::Entity e = b.add({-3.0f + static_cast<float>(i % 8) * 0.8f, 0.3f, -22.0f - static_cast<float>(i / 8)}, b.ts.mesh_plane, b.ts.materials[0], 7000 + i * 2);
        b.world.get<jage::scene::Transform>(e)->scale = {0.1f, 0.1f, 0.1f};
        JAGE_CHECK(b.world.add(e, jage::ecs::type_id<rn::LodGroup>()) && b.world.add(e, jage::ecs::type_id<rn::LodMember>()));
        rn::LodGroup* g = b.world.get<rn::LodGroup>(e);
        g->size = 12;
        g->levels.push_back({0.2f, 0});
        *b.world.get<rn::LodMember>(e) = rn::LodMember{jage::schema::EntityRef{e.id()}, 0};
        far.push_back(e);
    }
    b.world.advance_tick();
    return far;
}
}  // namespace

JAGE_TEST(cullgpu, a_far_cell_submits_nothing_in_any_pass) {
    Bench b;
    if (!b.ready()) return;
    // inside the frustum, the sun's levels and the spot's view, 12 views the GPU stage culls
    const std::vector<jage::ecs::Entity> far = far_cell(b);
    std::vector<std::uint64_t> ids;
    for (const jage::ecs::Entity e : far) ids.push_back(e.id());
    std::sort(ids.begin(), ids.end());
    rn::RenderSettings settings = b.settings;
    settings.local_shadow_cache = false;  // every frame draws the lamp's faces
    std::string error;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        settings.cull_stage = stage;
        Run with, without;
        for (const jage::ecs::Entity e : far) b.world.set_enabled(e, true);
        b.world.advance_tick();
        for (int f = 0; f < 3; ++f) JAGE_CHECK(render(*b.r, b.world, settings, stage, with, error));
        std::vector<std::uint32_t> slots;
        b.r->store_slots_of(ids, slots);
        for (const jage::ecs::Entity e : far) b.world.set_enabled(e, false);
        b.world.advance_tick();
        for (int f = 0; f < 3; ++f) JAGE_CHECK(render(*b.r, b.world, settings, stage, without, error));
        std::printf("    %s stage: %u slots past range in %u of %u cells; %u camera and %u shadow draws in %u views, against %u and %u without the cell\n", stage == rn::CullStage::Gpu ? "GPU" : "CPU",
                    with.stats.range_culled, with.stats.range_cells_out, with.stats.range_cells, with.stats.draws, with.stats.shadow_draws, with.stats.shadow_views, without.stats.draws, without.stats.shadow_draws);
        JAGE_CHECK(with.gpu == (stage == rn::CullStage::Gpu));
        JAGE_CHECK(slots.size() == far.size() && with.stats.range_culled == far.size() && with.stats.range_cells_out >= 1 && without.stats.range_culled == 0);
        JAGE_CHECK(with.stats.shadow_views == without.stats.shadow_views && with.stats.shadow_views > 4 && with.stats.gpu_shadow_cull == (stage == rn::CullStage::Gpu));
        // no draw in the camera's passes or any shadow view, no list entry, and the frame byte for byte the frame without the cell
        JAGE_CHECK(with.stats.draws == without.stats.draws && with.stats.shadow_draws == without.stats.shadow_draws);
        std::vector<ListEntry> entries;
        JAGE_CHECK(entries_of(with.lists, entries));
        JAGE_CHECK(std::none_of(entries.begin(), entries.end(), [&](const ListEntry& e) { return std::find(slots.begin(), slots.end(), e.slot & rn::kVisibleIndex) != slots.end(); }));
        JAGE_CHECK(pixels_apart(with.image, without.image) == 0);
    }
    // the camera walked up to the cell: the groups within their range draw again
    for (const jage::ecs::Entity e : far) b.world.set_enabled(e, true);
    b.world.get<jage::scene::Transform>(b.ts.camera)->position = {0, 1.5f, -18};
    b.world.advance_tick();
    Run near;
    settings.cull_stage = rn::CullStage::Cpu;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(render(*b.r, b.world, settings, rn::CullStage::Cpu, near, error));
    std::printf("    near: %u of 48 slots past range, %u visible\n", near.stats.range_culled, near.stats.visible);
    JAGE_CHECK(near.stats.range_culled < far.size());
    std::vector<std::uint32_t> slots;
    b.r->store_slots_of(ids, slots);
    std::vector<ListEntry> entries;
    JAGE_CHECK(entries_of(near.lists, entries));
    JAGE_CHECK(std::any_of(entries.begin(), entries.end(), [&](const ListEntry& e) { return std::find(slots.begin(), slots.end(), e.slot & rn::kVisibleIndex) != slots.end(); }));
}

JAGE_TEST(cullgpu, a_cell_crossing_its_range_leaves_both_shadow_caches_equal_to_the_uncached_frame) {
    Bench b;
    if (!b.ready()) return;
    const std::vector<jage::ecs::Entity> far = far_cell(b);
    rn::RenderSettings cached = b.settings;
    cached.sun_shadow_cache = true;
    cached.local_shadow_cache = true;
    cached.cull_stage = rn::CullStage::Cpu;
    rn::RenderSettings uncached = cached;
    uncached.sun_shadow_cache = false;
    uncached.local_shadow_cache = false;
    std::string error;
    // the camera up at the cell, then back where every group is past its range, then up again: the caches' frames are the uncached ones
    const jage::schema::Vec3 near{0, 1.5f, -18}, back = b.world.get_read<jage::scene::Transform>(b.ts.camera)->position;
    std::uint32_t culled[3] = {0, 0, 0};
    for (int leg = 0; leg < 3; ++leg) {
        b.world.get<jage::scene::Transform>(b.ts.camera)->position = leg == 1 ? back : near;
        b.world.advance_tick();
        std::vector<std::uint8_t> img, ref;
        for (std::uint32_t f = 0; f < b.r->still_frames() + 3; ++f) JAGE_CHECK(b.r->render_to_image(b.world, cached, img, error));
        culled[leg] = b.r->stats().range_culled;
        const std::uint32_t picks = b.r->stats().sun_shadow_picks;
        JAGE_CHECK(b.r->render_to_image(b.world, uncached, ref, error));
        const std::size_t apart = pixels_apart(img, ref);
        std::printf("    leg %d: %u of 48 past range, %u sun picks compared, %zu pixels apart from the uncached frame\n", leg, culled[leg], picks, apart);
        JAGE_CHECK(apart == 0 && picks > 0);
        // the uncached frame emptied the sun cache: its next frames draw the levels again before the next leg
        for (std::uint32_t f = 0; f < 2; ++f) JAGE_CHECK(b.r->render_to_image(b.world, cached, img, error));
    }
    JAGE_CHECK(culled[0] < far.size() && culled[1] == far.size() && culled[2] == culled[0]);
}

JAGE_TEST(cullgpu, a_group_that_loses_a_level_draws_its_member_at_the_level_count) {
    Bench b;
    if (!b.ready()) return;
    // a group 28 m ahead, past the range of its lowest level, with a member at level 2: drawn by no pass while the group has three levels
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::LodGroup>()};
    const jage::ecs::Entity group = b.world.create(types);
    b.world.get<jage::scene::Transform>(group)->position = {0, 0.5f, -22};
    rn::LodGroup* g = b.world.get<rn::LodGroup>(group);
    g->size = 1;
    g->levels.push_back({0.6f, 0}); g->levels.push_back({0.3f, 0}); g->levels.push_back({0.2f, 0});
    const jage::ecs::Entity member = b.add({0, 0.5f, -22}, b.ts.mesh_plane, b.ts.materials[0], 7400);
    b.world.get<jage::scene::Transform>(member)->scale = {0.1f, 0.1f, 0.1f};
    JAGE_CHECK(b.world.add(member, jage::ecs::type_id<rn::LodMember>()));
    *b.world.get<rn::LodMember>(member) = rn::LodMember{jage::schema::EntityRef{group.id()}, 2};
    b.world.advance_tick();
    std::string error;
    const std::uint64_t ids[] = {member.id()};
    const auto drawn = [&](rn::CullStage stage) {
        Run run;
        for (int f = 0; f < 3; ++f) JAGE_CHECK(render(*b.r, b.world, b.settings, stage, run, error));
        std::vector<std::uint32_t> slots;
        b.r->store_slots_of(ids, slots);
        std::vector<ListEntry> entries;
        JAGE_CHECK(entries_of(run.lists, entries) && slots.size() == 1);
        return !slots.empty() && std::any_of(entries.begin(), entries.end(), [&](const ListEntry& e) { return (e.slot & rn::kVisibleIndex) == slots[0]; });
    };
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) JAGE_CHECK(!drawn(stage) && b.r->stats().range_culled == 1);
    // the middle level removed: the member's level is the level count, at which it draws while the group picks none, as it does past range
    rn::LodGroup* shrunk = b.world.get<rn::LodGroup>(group);
    shrunk->levels[1] = shrunk->levels[2];
    shrunk->levels.resize(2);
    b.world.advance_tick();
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        const bool shown = drawn(stage);
        std::printf("    %s stage: the member at the level count %s, %u slots past range\n", stage == rn::CullStage::Gpu ? "GPU" : "CPU", shown ? "draws" : "draws nowhere", b.r->stats().range_culled);
        JAGE_CHECK(shown && b.r->stats().range_culled == 0);
    }
}

JAGE_TEST(cullgpu, animate_cross_fading_picks_list_alike_on_both_stages) {
    Bench b;
    if (!b.ready()) return;
    for (const jage::ecs::Entity e : b.ts.entities) if (rn::MeshRenderer* mr = b.world.get<rn::MeshRenderer>(e)) mr->lod_fade_animate = true;
    b.world.advance_tick();
    std::vector<std::uint8_t> img;
    std::string error;
    b.settings.time_seconds = 0;
    JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error));
    // a coarser pick fades over the duration: the CPU's Animate words carry the picks into both stages
    b.settings.mesh_lod_threshold *= 8;
    b.settings.time_seconds = 0.1;
    (void)check_scene("animate", *b.r, b.world, b.settings);
    b.settings.cull_stage = rn::CullStage::Gpu;
    JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error) && b.r->stats().lod_fading >= 1 && b.r->stats().gpu_cull);
}

// A group with an animated fade that leaves its range fades out alike on both stages, then its cell is out like any other and is not picked.
JAGE_TEST(cullgpu, an_animated_group_fades_out_past_its_range_and_its_cell_goes_out) {
    Bench b;
    if (!b.ready()) return;
    const std::vector<jage::ecs::Entity> far = far_cell(b);
    for (const jage::ecs::Entity e : far) {
        rn::LodGroup* g = b.world.get<rn::LodGroup>(e);
        g->cross_fade = g->animate_cross_fade = true;
        g->levels = {};
        (void)g->levels.push_back({0.01f, 0});
    }
    b.world.advance_tick();
    std::vector<std::uint8_t> img;
    std::string error;
    const auto draw = [&](double at, float lowest) {
        for (const jage::ecs::Entity e : far) b.world.get<rn::LodGroup>(e)->levels[0].screen_height = lowest;
        b.world.advance_tick();
        b.settings.time_seconds = at;
        JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error));
        return b.r->stats();
    };
    b.settings.cull_stage = rn::CullStage::Cpu;
    JAGE_CHECK(draw(0, 0.01f).range_cells_out == 0);
    // the lowest height rises over the groups' own: they are past their range at once
    const auto leaving = draw(1, 0.9f);
    JAGE_CHECK(leaving.lod_fading >= far.size() && leaving.range_cells_out == 0);
    b.settings.time_seconds = 1.2;
    (void)check_scene("leaving", *b.r, b.world, b.settings);
    b.settings.cull_stage = rn::CullStage::Cpu;
    const auto gone = draw(1.6, 0.9f);
    std::printf("    leaving %u fading, %u cells out; gone %u fading, %u cells out, %u slots\n", leaving.lod_fading, leaving.range_cells_out, gone.lod_fading, gone.range_cells_out, gone.range_culled);
    JAGE_CHECK(gone.lod_fading == 0 && gone.range_cells_out >= 1 && gone.range_culled >= far.size());
    const auto back = draw(3, 0.01f);
    JAGE_CHECK(back.lod_fading >= far.size() && back.range_cells_out == 0);
}

JAGE_TEST(cullgpu, a_shorter_range_keeps_its_draw_during_sway_and_fade_in_a_shared_cell) {
    Bench b;
    if (!b.ready()) return;
    b.world.get<rn::Camera>(b.ts.camera)->fov = 60;
    b.settings.lod_bias = 0;
    b.settings.local_shadow_cache = false;
    const auto member = [&](float x, std::uint32_t mesh, std::uint64_t id, float range) {
        const auto e = b.add({x, 2, -4}, mesh, b.ts.materials[1], id);
        JAGE_CHECK(b.world.add(e, jage::ecs::type_id<rn::LodGroup>()) && b.world.add(e, jage::ecs::type_id<rn::LodMember>()));
        rn::LodGroup* g = b.world.get<rn::LodGroup>(e);
        g->size = 1;
        g->cross_fade = g->animate_cross_fade = true;
        g->levels.push_back({std::sqrt(3.0f) / (2 * range), 0});
        *b.world.get<rn::LodMember>(e) = rn::LodMember{jage::schema::EntityRef{e.id()}, 0};
        return e;
    };
    const std::uint64_t ids[] = {member(1, b.ts.mesh_plane, 7400, 10.02f).id()};
    (void)member(2, b.ts.mesh_cube, 7402, 50);
    std::string error;
    const auto draw = [&](float z, double time, bool visible, bool fading) {
        b.world.get<jage::scene::Transform>(b.ts.camera)->position = {1, 2, z};
        b.world.advance_tick();
        b.settings.time_seconds = time;
        Run cpu, gpu;
        JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, cpu, error));
        JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, gpu, error));
        std::vector<std::uint32_t> slots;
        b.r->store_slots_of(ids, slots);
        const auto drawn = [&](const Run& run) {
            std::vector<ListEntry> list;
            JAGE_CHECK(entries_of(run.lists, list) && slots.size() == 1);
            return !slots.empty() && std::any_of(list.begin(), list.end(), [&](const ListEntry& e) { return e.view == 0 && (e.slot & rn::kVisibleIndex) == slots[0]; });
        };
        const bool cpu_drawn = drawn(cpu), gpu_drawn = drawn(gpu);
        std::printf("    shared cell at %.2f m: CPU %d GPU %d fading %u\n", static_cast<double>(z + 4), cpu_drawn, gpu_drawn, cpu.stats.lod_fading);
        JAGE_CHECK(gpu.gpu && gpu.stats.range_cells_out == 0 && (cpu.stats.lod_fading != 0) == fading);
        JAGE_CHECK(cpu_drawn == visible && gpu_drawn == visible && lists_within("shared cell", *b.r, cpu.lists, gpu.lists));
    };
    draw(6, 0, true, false);
    draw(6.08f, 0.1, true, false);
    draw(6.2f, 0.2, true, true);
    draw(6.2f, 0.4, true, true);
    draw(6.2f, 0.8, false, false);
}

JAGE_TEST(cullgpu, changing_only_the_index_count_updates_both_draw_lists_without_rebuilding_the_tables) {
    Bench b;
    if (!b.ready()) return;
    b.settings.local_shadow_cache = false;
    rn::MeshStore& meshes = b.r->meshes();
    rn::GpuVertex vertices[3]{};
    vertices[0].px = -0.5f;
    vertices[1].px = 0.5f;
    vertices[2].py = 1.0f;
    for (auto& v : vertices) { v.nz = v.tx = v.tw = 1; v.color = 0xFFFFFFFFu; }
    const auto vb = meshes.upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(vertices), sizeof vertices));
    const std::uint32_t indices[] = {0, 1, 2, 2, 1, 0, 0, 1, 2};
    std::uint32_t mesh = 0;
    const auto update = [&](std::size_t count, float fraction) {
        const rn::MeshStore::RuntimeLod level{{indices, count}, fraction};
        mesh = meshes.set_runtime(mesh, "changing-count", vb, 3, std::span{&level, 1}, {-0.5f, 0, 0}, {0.5f, 1, 0});
        b.world.advance_tick();
    };
    update(3, 1);
    b.add({0, 1, 1}, mesh, b.ts.materials[0], 7800);
    std::string error;
    Run first, cpu, gpu;
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, first, error) && first.gpu);
    update(9, 1);
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Cpu, cpu, error));
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, gpu, error) && gpu.gpu);
    JAGE_CHECK(cpu.lists == gpu.lists && same_counts(cpu.stats, gpu.stats));
    bool camera = false, shadow = false;
    for (std::size_t i = 0; i + 3 < gpu.lists.size(); i += 4 + 2 * gpu.lists[i + 2]) {
        if (gpu.lists[i + 3] != 9) continue;
        if (gpu.lists[i] == 0) camera = true;
        else shadow = true;
    }
    JAGE_CHECK(camera && shadow);
    const auto rebuilds = first.stats.cull_rebuilds;
    std::printf("    table builds before and after the index edit: %u, %u, %u\n", rebuilds, cpu.stats.cull_rebuilds, gpu.stats.cull_rebuilds);
    JAGE_CHECK(cpu.stats.cull_rebuilds == rebuilds && gpu.stats.cull_rebuilds == rebuilds);
    update(9, 0.5f);
    Run changed;
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, changed, error));
    JAGE_CHECK(changed.stats.cull_rebuilds == rebuilds && changed.stats.cull_placed == gpu.stats.cull_placed + 1);
    rn::GpuVertexLayout layout;
    layout.stride = sizeof(rn::GpuVertex);
    layout.position = {jage::rhi::VertexFormat::Float3, 0, true};
    layout.normal = {jage::rhi::VertexFormat::Float3, 12, true};
    layout.uv0 = {jage::rhi::VertexFormat::Float2, 40, true};
    meshes.set_runtime_layout(mesh, meshes.add_layout(layout));
    Run packed;
    JAGE_CHECK(render(*b.r, b.world, b.settings, rn::CullStage::Gpu, packed, error));
    JAGE_CHECK(packed.stats.cull_rebuilds == rebuilds && packed.stats.cull_placed == changed.stats.cull_placed + 1);
    b.r.reset();
    b.dev->destroy(vb);
}

JAGE_TEST(cullgpu, a_draw_with_its_own_world_box_picks_levels_from_the_edited_mesh) {
    Bench b;
    if (!b.ready()) return;
    b.settings.lod_cross_fade = false;
    auto* camera = b.world.get<rn::Camera>(b.ts.camera);
    camera->orthographic = true;
    camera->ortho_size = 8.0f;
    rn::MeshStore& meshes = b.r->meshes();
    rn::GpuVertex vertices[3]{};
    vertices[0].px = -0.5f;
    vertices[1].px = 0.5f;
    vertices[2].py = 0.5f;
    for (auto& v : vertices) { v.nz = v.tx = v.tw = 1; v.color = 0xFFFFFFFFu; }
    const auto vb = meshes.upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(vertices), sizeof vertices));
    const std::uint32_t indices[] = {0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2};
    std::uint32_t mesh = 0;
    const auto edit = [&](std::size_t count, float extent) {
        const rn::MeshStore::RuntimeLod levels[] = {{{indices, count}, 1.0f}, {{indices, 9}, 0.25f}};
        mesh = meshes.set_runtime(mesh, "drawn-box", vb, 3, levels, {-extent, -extent, 0}, {extent, extent, 0});
        b.world.advance_tick();
    };
    edit(12, 0.5f);
    rn::DrawParams p;
    p.mesh = 7850; p.material = 7851; p.has_bounds = true;
    p.bounds_min = {-5, -4, -4}; p.bounds_max = {5, 6, 6};
    b.r->bind_mesh(p.mesh, mesh);
    b.r->bind_material(p.material, b.ts.materials[0]);
    const auto pick = [&](rn::CullStage stage) {
        b.r->draw_mesh(p, rn::Mat4::translation(0, 1, 1));
        std::string error;
        Run run;
        JAGE_CHECK(render(*b.r, b.world, b.settings, stage, run, error));
        for (std::size_t i = 0; i + 3 < run.lists.size(); i += 4 + 2 * run.lists[i + 2]) {
            const auto count = run.lists[i + 3];
            if (run.lists[i] == 0 && run.lists[i + 2] != 0 && (count == 9 || count == 12 || count == 15)) return count;
        }
        return 0u;
    };
    const auto small = pick(rn::CullStage::Gpu);
    const auto builds = b.r->stats().cull_rebuilds;
    edit(15, 4.0f);
    const auto large = pick(rn::CullStage::Gpu);
    JAGE_CHECK(pick(rn::CullStage::Cpu) == 15);
    meshes.set_runtime_bounds(mesh, {-0.5f, -0.5f, 0}, {0.5f, 0.5f, 0});
    const auto shrunk = pick(rn::CullStage::Cpu);
    std::printf("    indices with a fixed world box: %u, %u, %u\n", small, large, shrunk);
    JAGE_CHECK(small == 9 && large == 15 && shrunk == 9);
    JAGE_CHECK(pick(rn::CullStage::Gpu) == 9 && b.r->stats().cull_rebuilds == builds);
    b.r.reset();
    b.dev->destroy(vb);
}

JAGE_TEST(cullgpu, an_orthographic_camera_picks_levels_by_its_size_on_both_stages) {
    Bench b;
    if (!b.ready()) return;
    rn::Camera* cam = b.world.get<rn::Camera>(b.ts.camera);
    cam->orthographic = true;
    cam->ortho_size = 12;  // the spheres small on screen: coarser levels than the perspective camera's
    b.settings.lod_bias = 1;  // the LOD groups' bias, which no mesh level reads
    b.world.advance_tick();
    (void)check_scene("orthographic", *b.r, b.world, b.settings);
    std::vector<std::uint8_t> img;
    std::string error;
    b.settings.cull_stage = rn::CullStage::Gpu;
    JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error));
    const std::vector<std::uint32_t>& h = b.r->stats().lod_histogram;
    JAGE_CHECK(h.size() > 1 && std::any_of(h.begin() + 1, h.end(), [](std::uint32_t n) { return n != 0; }));
}

JAGE_TEST(cullgpu, a_turned_frame_bit_reaches_the_buckets_the_gpu_draws) {
    Bench b;
    if (!b.ready()) return;
    b.settings.cull_stage = rn::CullStage::Gpu;
    std::vector<std::uint8_t> img;
    std::string error;
    for (const bool straight : {false, true, false}) {
        b.settings.shadow_straight_edges = straight;
        JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error) && b.r->stats().gpu_cull);
        const std::vector<rn::Bucket>& drawn = b.r->buckets();
        JAGE_CHECK(!drawn.empty() && std::ranges::all_of(drawn, [&](const rn::Bucket& k) { return rn::has_straight_edges(k.variant) == straight; }));
    }
}

JAGE_TEST(cullgpu, more_than_sixteen_shadow_views_cull_on_the_cpu_beside_the_gpu_camera) {
    Bench b;
    if (!b.ready()) return;
    // two more shadowed point lights: four cascades, a spot and three cubes make 23 views
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    for (const float x : {-3.0f, 3.0f}) {
        const jage::ecs::Entity e = b.world.create(types);
        b.world.get<jage::scene::Transform>(e)->position = {x, 2, 1};
        rn::Light* l = b.world.get<rn::Light>(e);
        l->kind = rn::LightKind::Point; l->range = 6; l->intensity = 4; l->shadows = true;
    }
    b.world.advance_tick();
    (void)check_scene("views-23", *b.r, b.world, b.settings);
    std::vector<std::uint8_t> img;
    std::string error;
    b.settings.cull_stage = rn::CullStage::Gpu;
    JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error) && b.r->stats().gpu_cull);
    JAGE_CHECK(b.r->shadow_views().size() > 16 && b.r->stats().shadow_casters > 0);
    // no shadow segment is laid out: the GPU stage scans the camera's words alone, as without shadows
    const std::uint32_t words = b.r->stats().cull_words;
    b.settings.shadows = false;
    JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error) && b.r->stats().gpu_cull && b.r->stats().cull_words == words && words > 0);
}

JAGE_TEST(cullgpu, each_screen_camera_keeps_its_own_late_counts) {
    Bench b;
    if (!b.ready()) return;
    b.settings.local_shadow_cache = false;  // Draw the same tiles on the sampled frame and the camera switch.
    b.world.get<rn::Camera>(b.ts.camera)->viewport = {0, 0, 0.5f, 1};
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity right = b.world.create(types);
    b.world.get<jage::scene::Transform>(right)->position = {0, 3, 12};
    rn::Camera* rc = b.world.get<rn::Camera>(right);
    rc->viewport = {0.5f, 0, 0.5f, 1}; rc->priority = -1; rc->layers = 1;
    rc->fov = 10;  // a narrow view: its counts are not the frame camera's
    b.world.advance_tick();
    jage::rhi::TextureDesc td;
    td.width = b.settings.width; td.height = b.settings.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    const jage::rhi::TextureHandle target = b.dev->create_texture(td);
    jage::rendergraph::Graph graph(*b.dev);
    bool first = true;
    // frames as a player runs them, the counts of the GPU stage late by the frames in flight; the last frame names the narrow camera
    auto frames = [&](rn::CullStage stage) {
        b.settings.cull_stage = stage;
        for (int f = 0; f < 7; ++f) {
            b.settings.frame_camera = f == 6 ? right.id() : 0;
            b.dev->begin_frame();
            graph.begin();
            const jage::rendergraph::TextureId id = graph.import_texture(target, first ? jage::rhi::ResourceState::Common : jage::rhi::ResourceState::CopySource, "target");
            first = false;
            b.r->render(b.world, graph, id, b.settings);
            graph.export_resource(id, jage::rhi::ResourceState::CopySource);
            JAGE_CHECK(graph.compile());
            graph.execute();
            b.dev->end_frame();
        }
        b.dev->wait_idle();
        b.settings.frame_camera = 0;
        return b.r->stats();
    };
    const rn::RenderStats cpu = frames(rn::CullStage::Cpu), gpu_stats = frames(rn::CullStage::Gpu);
    JAGE_CHECK(!cpu.gpu_cull && gpu_stats.gpu_cull && cpu.visible > 0);
    const bool alike = same_counts(cpu, gpu_stats);
    for (const rn::RenderStats* q : {&cpu, &gpu_stats})
        if (!alike)
            std::printf("    %s: %u views, sun drawn %u kept %u scrolled %u strips %u rects %u moving %u, local drawn %u kept %u waiting %u moving %u, kept forms %u\n", q == &cpu ? "cpu" : "gpu", q->shadow_views, q->sun_shadow_views_rendered, q->sun_shadow_views_cached,
                        q->sun_shadow_views_scrolled, q->sun_shadow_strips, q->sun_shadow_rects, q->sun_shadow_views_moving, q->local_shadow_views_rendered, q->local_shadow_views_cached, q->local_shadow_views_deferred, q->local_shadow_views_moving, q->kept_forms);
    JAGE_CHECK(alike);
    b.dev->destroy(target);
}

JAGE_TEST(cullgpu, draw_runs_record_one_command_a_run_and_the_gpu_draws_no_empty_key) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    if (!jage::test::require_graphics_device(dev, "GPU culling")) return;
    if (!rn::gpu_cull_capable(dev->capabilities()) || !dev->capabilities().draw_count) { std::printf("    the device has no GPU cull stage or no draw counts: skipped\n"); return; }
    std::string error;
    rn::Renderer r(*dev);
    JAGE_CHECK(r.init(error));
    jage::ecs::World world;
    rn::HlodSceneSpec spec;
    spec.instances = 4000; spec.extent = 1024; spec.bake = false;
    rn::RenderSettings settings = rn::hlod_scene_settings(320, 180);
    settings.hlod = false;
    settings.cull_stage = rn::CullStage::Gpu;
    rn::HlodScene hs;
    JAGE_CHECK(rn::build_hlod_scene(r, world, spec, settings, hs, error));
    rn::RenderSettings single = settings;
    single.draw_count = false;
    std::vector<std::uint8_t> off, on;
    JAGE_CHECK(r.render_to_image(world, single, off, error));
    JAGE_CHECK(r.render_to_image(world, single, off, error));
    const rn::RenderStats one = r.stats();
    // the late counts of the runs arrive frames in flight + 1 later
    for (std::uint32_t f = 0; f < static_cast<std::uint32_t>(dev->frames_in_flight()) + 3; ++f) JAGE_CHECK(r.render_to_image(world, settings, on, error));
    const rn::RenderStats st = r.stats();
    std::printf("    %u runs hold %u keys: %u camera and %u shadow commands against %u and %u, %u draw-count commands recorded, %u draws issued by the GPU\n", st.draw_runs, st.run_keys, st.draws, st.shadow_draws,
                one.draws, one.shadow_draws, st.run_commands, st.run_draws);
    JAGE_CHECK(one.draw_runs == 0 && one.run_commands == 0);
    JAGE_CHECK(st.draw_runs > 0 && st.run_keys > st.draw_runs);
    // the passes recorded each run at least once (camera runs in depth-normals and forward), and drew what single draws draw
    JAGE_CHECK(st.run_commands >= st.draw_runs);
    JAGE_CHECK(pixels_apart(on, off) == 0);
    JAGE_CHECK(st.draws + st.shadow_draws < one.draws + one.shadow_draws);
    // a key whose union box meets a view but none of whose instances do issues no draw
    JAGE_CHECK(st.run_draws > 0 && st.run_draws < st.run_keys);
    // a turning camera empties keys of the frame before: the records past each run's count must draw nothing
    const jage::scene::Transform start = *world.get_read<jage::scene::Transform>(hs.camera);
    std::vector<std::uint8_t> turned[2][4];
    for (int mode = 0; mode < 2; ++mode) {
        const rn::RenderSettings& rs = mode == 0 ? settings : single;
        *world.get<jage::scene::Transform>(hs.camera) = start;  // get stamps the change
        world.advance_tick();
        std::vector<std::uint8_t> warm;
        JAGE_CHECK(r.render_to_image(world, rs, warm, error));
        JAGE_CHECK(r.render_to_image(world, rs, warm, error));
        for (int k = 0; k < 4; ++k) {
            world.get<jage::scene::Transform>(hs.camera)->rotation = rn::quat_from_euler_degrees(-6.0f, 150.0f + 20.0f * static_cast<float>(k), 0);  // across the field from its edge
            world.advance_tick();
            JAGE_CHECK(r.render_to_image(world, rs, turned[mode][k], error));
        }
    }
    for (int k = 0; k < 4; ++k) {
        const std::size_t apart = pixels_apart(turned[0][k], turned[1][k]);
        if (apart != 0) std::printf("    turn %d: %zu pixels apart\n", k, apart);
        JAGE_CHECK(apart == 0 && turned[0][k] != turned[0][(k + 1) % 4]);
    }
}

JAGE_TEST(cullgpu, the_geometry_pool_shares_pages_reuses_a_freed_block_after_the_frames_in_flight_grows_and_releases_an_empty_page) {
    Bench b;
    if (!b.ready()) return;
    rn::MeshStore& m = b.r->meshes();
    const std::uint32_t a = m.add_primitive("pool/a", rn::make_sphere(1, 16, 8)), c = m.add_primitive("pool/c", rn::make_sphere(1, 16, 8)), d = m.add_primitive("pool/d", rn::make_cube(1));
    const rn::GpuLod la = m.mesh(a)->lods[0], lc = m.mesh(c)->lods[0];
    JAGE_CHECK(la.page != 0xFFFFFFFFu && la.page == lc.page && m.mesh(d)->lods[0].page == la.page);
    JAGE_CHECK(la.vertex_offset % 256 == 0 && la.index_offset % 256 == 0 && lc.vertex_offset > la.vertex_offset);
    JAGE_CHECK(la.vertices == m.pages()[la.page] && la.indices == m.pages()[la.page]);
    const std::uint64_t used = m.pool_used();
    JAGE_CHECK(m.remove("pool/c"));
    JAGE_CHECK(m.pool_used() < used);
    // a frame in flight may still read the freed block: it returns after them
    const std::uint32_t early = m.add_primitive("pool/early", rn::make_sphere(1, 16, 8));
    JAGE_CHECK(m.mesh(early)->lods[0].vertex_offset != lc.vertex_offset);
    std::vector<std::uint8_t> img;
    std::string error;
    for (std::uint32_t f = 0; f <= b.dev->frames_in_flight() + 1; ++f) JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error));
    const std::uint32_t late = m.add_primitive("pool/late", rn::make_sphere(1, 16, 8));
    JAGE_CHECK(m.mesh(late)->lods[0].page == lc.page && m.mesh(late)->lods[0].vertex_offset == lc.vertex_offset);
    // a level past the free room opens a page of at least its size
    const std::size_t pages = m.pages().size();
    // 160,801 vertices take 32-bit indices, a page kind of its own whose first page stays: the second one is the page that goes
    const std::uint32_t wide = m.add_primitive("pool/wide", rn::make_plane(10, 400));
    const std::uint32_t wide_page = m.mesh(wide)->lods[0].page;
    const jage::rhi::BufferHandle wide_buffer = m.pages()[wide_page];
    JAGE_CHECK(m.mesh(wide)->lods[0].index_type == jage::rhi::IndexType::UInt32 && m.pages().size() == pages + 1 && wide_page == pages);
    JAGE_CHECK(m.remove("pool/wide"));
    for (std::uint32_t f = 0; f <= b.dev->frames_in_flight() + 1; ++f) JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error));
    JAGE_CHECK(m.pages()[wide_page].valid() && m.pages()[wide_page] == wide_buffer);
    const std::uint32_t big = m.add_primitive("pool/big", rn::make_plane(10, 500));
    JAGE_CHECK(m.pages().size() == pages + 2 && m.mesh(big)->lods[0].page == pages + 1);
    // a page that holds nothing again goes after the frames in flight, and the next new page takes its slot
    const std::uint64_t with_big = m.pool_bytes();
    JAGE_CHECK(m.remove("pool/big"));
    for (std::uint32_t f = 0; f <= b.dev->frames_in_flight() + 1; ++f) JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, error));
    JAGE_CHECK(!m.pages()[pages + 1].valid() && m.pool_bytes() < with_big);
    const std::uint32_t again = m.add_primitive("pool/again", rn::make_plane(10, 500));
    JAGE_CHECK(m.pages().size() == pages + 2 && m.mesh(again)->lods[0].page == pages + 1 && m.pages()[pages + 1].valid());
    std::printf("    %zu pages, %llu bytes, %llu used\n", m.pages().size(), static_cast<unsigned long long>(m.pool_bytes()), static_cast<unsigned long long>(m.pool_used()));
}

// A vertex stage on SV_InstanceID reads instance 0 in a draw run on Metal and Vulkan: only entries drawn outside runs may
JAGE_TEST(cullgpu, only_entries_drawn_outside_draw_runs_read_sv_instance_id) {
    const char* library = std::getenv("JAGE_SHADER_LIBRARY");
    if (library == nullptr) { std::printf("    JAGE_SHADER_LIBRARY unset: skipped\n"); return; }
    // decals (decal pass), the terrain's nodes, also in their stand-in surface, and rain (weather pass) never form runs
    const std::vector<std::string> allowed = {"renderer/decal.slang", "renderer/instance_id.slang", "renderer/plain_lit_terrain.slang", "renderer/terrain_cdlod.slang", "weather/rain.slang"};
    std::vector<std::string> found;
    std::vector<std::string> dirs = {""};
    while (!dirs.empty()) {
        const std::string dir = dirs.back();
        dirs.pop_back();
        std::vector<jage::platform::FileInfo> entries;
        if (!jage::platform::list_directory(jage::platform::join(library, dir), entries)) continue;
        for (const jage::platform::FileInfo& e : entries) {
            const std::string rel = dir.empty() ? e.name : dir + "/" + e.name;
            if (e.directory) { dirs.push_back(rel); continue; }
            if (!rel.ends_with(".slang")) continue;
            std::string text;
            if (!jage::platform::read_text(jage::platform::join(library, rel), text)) continue;
            if (text.find("SV_InstanceID") != std::string::npos) found.push_back(rel);
        }
    }
    std::sort(found.begin(), found.end());
    for (const std::string& f : found) if (std::find(allowed.begin(), allowed.end(), f) == allowed.end()) std::printf("    %s reads SV_InstanceID: use SV_JageInstance (manual 07, \"Instance index\")\n", f.c_str());
    JAGE_CHECK(found == allowed);
}

namespace {
constexpr const char* kCullKernels[] = {"csDecide", "csGather", "csTally", "csBlocks", "csApply", "csScatter", "csArgs", "csDraws"};
// The cull stage's kernels among the recorded pipelines (cull_stage.slang's csScatter by its first binding, the clipmap has one too)
std::size_t recorded_cull_kernels() {
    std::size_t n = 0;
    for (const jage::rhi::ListedPipeline& p : jage::rhi::describe_pipeline_list(jage::rhi::recorded_pipelines())) {
        if (!p.compute) continue;
        for (const char* k : kCullKernels) if (p.first_entry == k && (p.first_entry != "csScatter" || p.first_binding == "gCullFrame")) ++n;
    }
    return n;
}
}  // namespace

// A renderer that culls on the CPU builds no kernel of the GPU stage; the first frame that takes it builds all eight and culls with them.
JAGE_TEST(cullgpu, the_kernels_are_built_by_the_first_frame_that_takes_the_gpu_stage) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    if (!jage::test::require_graphics_device(dev, "GPU culling")) return;
    if (!rn::gpu_cull_capable(dev->capabilities())) { std::printf("    the device has no GPU cull stage: skipped\n"); return; }
    std::string error;
    jage::rhi::record_pipelines(true);
    rn::Renderer r(*dev);
    JAGE_CHECK(r.init(error));
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(r, world, ts, error));
    JAGE_CHECK(!r.gpu_cull_built());
    rn::RenderSettings settings;
    settings.width = 320; settings.height = 180;
    std::vector<std::uint8_t> image;
    for (const rn::CullStage stage : {rn::CullStage::Auto, rn::CullStage::Cpu}) {
        settings.cull_stage = stage;
        for (int f = 0; f < 3; ++f) JAGE_CHECK(r.render_to_image(world, settings, image, error) && !r.stats().gpu_cull);
    }
    const std::size_t cpu_kernels = recorded_cull_kernels();
    std::printf("    after six frames on the CPU stage: built %d, %zu of the kernels recorded\n", r.gpu_cull_built() ? 1 : 0, cpu_kernels);
    JAGE_CHECK(!r.gpu_cull_built() && cpu_kernels == 0);
    settings.cull_stage = rn::CullStage::Gpu;
    const jage::rhi::CompileStats before = jage::rhi::compile_stats();
    JAGE_CHECK(r.render_to_image(world, settings, image, error));
    const jage::rhi::CompileStats after = jage::rhi::compile_stats();
    const bool culled = r.stats().gpu_cull;
    const std::size_t gpu_kernels = recorded_cull_kernels();
    std::printf("    the first frame on the GPU stage: built %d, culled on the GPU %d, %zu kernels recorded; %llu shader objects in %.1f ms, %llu pipelines in %.1f ms\n",
                r.gpu_cull_built() ? 1 : 0, culled ? 1 : 0, gpu_kernels,
                static_cast<unsigned long long>(after.shaders_from_source + after.shaders_from_library - before.shaders_from_source - before.shaders_from_library),
                static_cast<double>(after.shader_ns - before.shader_ns) / 1e6, static_cast<unsigned long long>(after.pipelines - before.pipelines),
                static_cast<double>(after.pipeline_ns - before.pipeline_ns) / 1e6);
    JAGE_CHECK(r.gpu_cull_built() && culled && gpu_kernels == 8);
    const std::uint64_t objects = jage::rhi::compiled_objects();
    JAGE_CHECK(r.render_to_image(world, settings, image, error) && r.stats().gpu_cull);
    JAGE_CHECK(jage::rhi::compiled_objects() == objects);
    jage::rhi::record_pipelines(false);
}

// A running game reaches the GPU stage through a quality change: the hidden frame builds the kernels, the first frame after the commit culls with them.
JAGE_TEST(cullgpu, a_change_to_the_gpu_stage_builds_in_the_hidden_frame_and_lists_alike_from_its_first_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    if (!jage::test::require_graphics_device(dev, "GPU culling")) return;
    if (!rn::gpu_cull_capable(dev->capabilities())) { std::printf("    the device has no GPU cull stage: skipped\n"); return; }
    namespace json = jage::core::json;
    std::string error;
    rn::Renderer r(*dev);
    JAGE_CHECK(r.init(error));
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(r, world, ts, error));
    rn::RenderSettings settings;
    settings.width = 320; settings.height = 180;
    settings.cull_stage = rn::CullStage::Cpu;
    std::vector<std::uint8_t> image;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(r.render_to_image(world, settings, image, error));
    rn::QualityChange change;
    change.set_blocking(true);
    change.request(json::Value(json::Object{{"cull_stage", json::Value("gpu")}}));
    JAGE_CHECK(!r.gpu_cull_built());
    for (int f = 0; f < 4 && change.stats().warms == 0; ++f) JAGE_CHECK(change.after_frame(r, world, settings, false, error));
    std::printf("    hidden frames %u, %llu objects made in them, %.1f ms; built %d\n", change.stats().warms, static_cast<unsigned long long>(change.stats().warm_objects), change.stats().warm_ms,
                r.gpu_cull_built() ? 1 : 0);
    JAGE_CHECK(change.stats().warms == 1 && r.gpu_cull_built() && change.stats().warm_objects >= 16);
    settings = change.frame_settings(settings);
    JAGE_CHECK(change.committed() && settings.cull_stage == rn::CullStage::Gpu);
    const std::uint64_t objects = jage::rhi::compiled_objects();
    JAGE_CHECK(r.render_to_image(world, settings, image, error) && r.stats().gpu_cull);
    JAGE_CHECK(jage::rhi::compiled_objects() == objects);
    (void)check_scene("test-scene", r, world, settings);
    change.release();
}

// The census asks the kernels' shaders for a run that takes the GPU stage, and none for one that culls on the CPU.
JAGE_TEST(cullgpu, the_census_asks_the_kernels_only_for_the_gpu_stage) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    if (!jage::test::require_graphics_device(dev, "GPU culling")) return;
    if (!rn::gpu_cull_capable(dev->capabilities())) { std::printf("    the device has no GPU cull stage: skipped\n"); return; }
    namespace p = jage::platform;
    std::string error;
    rn::Renderer r(*dev);
    JAGE_CHECK(r.init(error));
    const jage::test::TempDir log_tmp_1("cull-census");
    const std::string log = log_tmp_1.child("file.txt");
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    rn::ShaderCensus census;
    census.list_only = true;  // the kernels are asked, no driver makes a pipeline
    for (const rn::CullStage stage : {rn::CullStage::Gpu, rn::CullStage::Auto}) {
        settings.cull_stage = stage;
        jage::shaders::set_request_log(log);
        JAGE_CHECK(r.census(settings, census) > 0);
        jage::shaders::set_request_log("");
        std::string text;
        (void)p::read_text(log, text);
        (void)p::remove_file(log);
        std::size_t asked = 0;
        for (const char* k : kCullKernels) asked += text.find(std::string("cull_stage.slang\t") + k + "\t") != std::string::npos ? 1 : 0;
        std::printf("    %s stage: %zu of the eight kernels asked\n", stage == rn::CullStage::Gpu ? "GPU" : "auto", asked);
        JAGE_CHECK(asked == (stage == rn::CullStage::Gpu ? 8u : 0u));
    }
}

namespace {
// A copy of the shader library without `left_out`: a pack or a source tree that lacks a shader
bool copy_library(const std::string& from, const std::string& to, std::string_view left_out, std::string_view rel = {}) {
    namespace p = jage::platform;
    std::vector<p::FileInfo> entries;
    if (!p::create_directories(to) || !p::list_directory(from, entries)) return false;
    for (const p::FileInfo& e : entries) {
        const std::string here = rel.empty() ? e.name : std::string(rel) + "/" + e.name;
        if (here == left_out) continue;
        if (e.directory) { if (!copy_library(p::join(from, e.name), p::join(to, e.name), left_out, here)) return false; continue; }
        std::vector<std::uint8_t> bytes;
        if (!p::read_file(p::join(from, e.name), bytes) || !p::write_file(p::join(to, e.name), bytes)) return false;
    }
    return true;
}
struct ErrorCount {
    std::size_t cull = 0, other = 0;
    std::string last_cull;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.severity < jage::core::Severity::Error) return;
        ErrorCount& n = *static_cast<ErrorCount*>(user);
        if (d.message.starts_with("cull stage: ")) { ++n.cull; n.last_cull = std::string(d.message); }
        else ++n.other;
        std::printf("    [%.*s] %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
    }
};
}  // namespace

JAGE_TEST(cullgpu, an_overflow_window_survives_a_shorter_list) {
    auto dev = jage::test::try_create_native_device("jage-window-overflow", true);
    if (!jage::test::require_graphics_device(dev, "instance store")) return;
    rn::Renderer renderer(*dev);
    JAGE_CHECK(rn::StoreRangeTest::retains_overflow(renderer));
}

JAGE_TEST(cullgpu, a_window_rejects_a_list_that_cannot_fit_beside_its_records) {
    auto dev = jage::test::try_create_native_device("jage-window-guard", true);
    if (!jage::test::require_graphics_device(dev, "instance store")) return;
    rn::Renderer renderer(*dev);
    ErrorCount errors;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink(&ErrorCount::sink, &errors);
    const auto rejected = rn::StoreRangeTest::rejected_entries(renderer);
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(rejected == 3 && errors.other == 1);
}

// A pack without the kernels (a CPU-stage census) started at the GPU stage: one Error, and the CPU stage culls with its lists.
JAGE_TEST(cullgpu, without_the_kernels_the_gpu_stage_falls_back_to_the_cpu_stage_with_one_error) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    if (!jage::test::require_graphics_device(dev, "GPU culling")) return;
    if (!rn::gpu_cull_capable(dev->capabilities())) { std::printf("    the device has no GPU cull stage: skipped\n"); return; }
    namespace p = jage::platform;
    const std::string library = jage::shaders::engine_library_path();
    const jage::test::TempDir lacking_dir("cull-without-kernels", false);
    const std::string& lacking = lacking_dir.path();
    JAGE_CHECK(copy_library(library, lacking, "renderer/cull_stage.slang") && !p::exists(p::join(lacking, "renderer/cull_stage.slang")));
    JAGE_CHECK(p::set_env("JAGE_SHADER_LIBRARY", lacking));
    ErrorCount errors;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&ErrorCount::sink, &errors);
    {
        std::string error;
        rn::Renderer r(*dev);
        JAGE_CHECK(r.init(error));
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(r, world, ts, error));
        rn::RenderSettings settings;
        settings.width = 320; settings.height = 180;
        settings.cull_stage = rn::CullStage::Gpu;
        settings.local_shadow_cache = false;  // the lists hold every spot and point view's casters in every frame
        settings.sun_shadow_cache = false;    // and every sun level's
        std::vector<std::uint8_t> image;
        std::vector<std::uint32_t> lists;
        for (int f = 0; f < 3; ++f) JAGE_CHECK(r.render_to_image(world, settings, image, error) && !r.stats().gpu_cull);
        JAGE_CHECK(r.cull_lists(lists, error));
        std::printf("    built %d, %zu cull stage errors, %zu others, lists %016llx\n", r.gpu_cull_built() ? 1 : 0, errors.cull, errors.other, static_cast<unsigned long long>(fnv(lists)));
        JAGE_CHECK(!r.gpu_cull_built() && errors.cull == 1 && errors.other == 0);
        std::vector<std::uint32_t> reference;
        if (jage::test::read_u32_reference(cull_reference("test-scene"), reference)) JAGE_CHECK(lists_within("fallback", r, lists, reference));
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
    JAGE_CHECK(p::set_env("JAGE_SHADER_LIBRARY", library));
    (void)p::remove_directory(lacking);
}

// A rig as many are, which the test below runs as a child: its renderer does not start and it returns without a word.
JAGE_TEST(start_child, a_rig_that_returns_quietly) {
    std::string how;
    if (!jage::platform::get_env("JAGE_START_CHILD", how)) return;
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("start-child", false, "the start of a renderer");
    if (!dev) return;
    const auto rig = [&] {
        std::string error;
        if (how == "beside") {
            rn::RendererStart start(*dev);
            start.begin("a renderer beside the test");
            (void)start.take(error);
            return;
        }
        rn::Renderer r(*dev);
        if (!r.init(error)) return;
    };
    if (how != "expected") { rig(); return; }
    const jage::test::StartRefusalExpected expected;
    rig();
}

// Bug: with a shader library that lacks one stage every rig returned quietly and the suite was green.
JAGE_TEST(scene, a_renderer_that_does_not_start_fails_a_test_that_checks_nothing) {
    namespace p = jage::platform;
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("start-refusal", false, "the start of a renderer");
    if (!dev) return;
    if (!dev->capabilities().compute || !dev->capabilities().compute_buffers) { std::printf("    the device builds its cluster lists without a shader: not checked on it\n"); return; }
    const jage::test::TempDir lacking("library-without-clusters", false);
    JAGE_CHECK(copy_library(jage::shaders::engine_library_path(), lacking.path(), "renderer/cluster_cull.slang") && p::exists(p::join(lacking.path(), "renderer/shadow.slang")));
    const auto ends = [&](std::string_view how, int exit_code, std::string_view line) {
        const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_START_CHILD", std::string(how)}, {"JAGE_SHADER_LIBRARY", lacking.path()}};
        const std::string_view args[] = {"start_child"};
        p::ProcessResult out;
        const bool ran = p::run_process(p::ProgramClass::Engine, p::executable_path(), args, out, {}, env);
        const bool as_told = ran && out.exit_code == exit_code && out.stdout_text.find(line) != std::string::npos;
        if (!as_told) std::printf("    exit %d, not %d with \"%.*s\":\n%s", out.exit_code, exit_code, static_cast<int>(line.size()), line.data(), out.stdout_text.c_str());
        return as_told;
    };
    JAGE_CHECK(ends("quiet", 1, "FAIL a renderer did not start: shader cluster_cull.slang: "));
    JAGE_CHECK(ends("beside", 1, "FAIL a renderer did not start: shader cluster_cull.slang: "));
    JAGE_CHECK(ends("expected", 0, "1 tests, 0 failures"));
}

// Every missing or failing kernel of the GPU cull stage is requested in one run so a cache-only device collects all eight at once.
JAGE_TEST(cullgpu, missing_cull_kernels_are_all_requested_in_one_run) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    if (!jage::test::require_graphics_device(dev, "GPU culling")) return;
    if (!rn::gpu_cull_capable(dev->capabilities())) { std::printf("    the device has no GPU cull stage: skipped\n"); return; }
    namespace p = jage::platform;
    namespace sh = jage::shaders;
    const std::string library = sh::engine_library_path();
    const jage::test::TempDir tmp("cull-all-missing", false);
    const std::string broken_lib = p::join(tmp.path(), "lib");
    const std::string req_log = p::join(tmp.path(), "requests.txt");
    JAGE_CHECK(copy_library(library, broken_lib, "renderer/cull_stage.slang"));
    std::string stub;
    for (const char* k : kCullKernels) {
        stub += "[shader(\"compute\")] [numthreads(1, 1, 1)] void " + std::string(k) + "() { int x = missing_cull_kernel_symbol; }\n";
    }
    JAGE_CHECK(p::write_text(p::join(broken_lib, "renderer/cull_stage.slang"), stub));

    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    struct Restore {
        std::string lib;
        jage::core::DiagnosticSink sink;
        void* user;
        ~Restore() {
            sh::set_request_log("");
            jage::core::set_diagnostic_sink(sink, user);
            (void)p::set_env("JAGE_SHADER_LIBRARY", lib);
        }
    } restore{library, previous, previous_user};

    JAGE_CHECK(p::set_env("JAGE_SHADER_LIBRARY", broken_lib));
    ErrorCount errors;
    jage::core::set_diagnostic_sink(&ErrorCount::sink, &errors);
    {
        std::string error;
        rn::Renderer r(*dev);
        JAGE_CHECK(r.init(error));
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(r, world, ts, error));
        sh::set_request_log(req_log);
        rn::RenderSettings settings;
        settings.width = 320; settings.height = 180;
        settings.cull_stage = rn::CullStage::Gpu;
        std::vector<std::uint8_t> image;
        JAGE_CHECK(r.render_to_image(world, settings, image, error) && !r.stats().gpu_cull);
        JAGE_CHECK(!r.gpu_cull_built() && errors.cull == 1 && errors.other == 0);
    }
    std::string log_text;
    JAGE_CHECK(p::read_text(req_log, log_text));
    std::size_t requested = 0, named_in_error = 0;
    for (const char* k : kCullKernels) {
        const std::string token = "cull_stage.slang\t" + std::string(k) + "\t";
        if (log_text.find(token) != std::string::npos) ++requested;
        if (errors.last_cull.find(k) != std::string::npos) ++named_in_error;
    }
    const bool names_all = errors.last_cull.starts_with("cull stage: csDecide, csGather, csTally, csBlocks, csApply, csScatter, csArgs, csDraws (");
    std::printf("    requested %zu of 8 kernels in one run, named %zu in the error (prefix %d)\n", requested, named_in_error, names_all ? 1 : 0);
    JAGE_CHECK(requested == 8u && named_in_error == 8u && names_all);
}

JAGE_TEST(cullgpu, four_shadow_levels_bound_the_window_reserve) {
    auto dev = jage::test::try_create_native_device("jage-store-reserve", true);
    if (!jage::test::require_graphics_device(dev, "instance store")) return;
    if (dev->capabilities().max_storage_range < (128ull << 20)) return;
    rn::Renderer renderer(*dev);
    rn::RenderSettings settings;
    settings.shadow_levels = 4;
    const auto bytes = rn::StoreRangeTest::mobile_reserve(renderer, settings);
    std::printf("    447488 slots at 128 MiB reach, four levels: %llu bytes reserved\n", static_cast<unsigned long long>(bytes));
    JAGE_CHECK(bytes >= 447488ull * 384 && bytes <= 480000ull * 384);
    settings.sun_shadows = rn::SunShadows::Floor;
    const auto floor = rn::StoreRangeTest::mobile_reserve(renderer, settings);
    settings.sun_shadows = rn::SunShadows::Levels;
    settings.shadow_levels = 2;
    JAGE_CHECK(floor == rn::StoreRangeTest::mobile_reserve(renderer, settings) && floor < bytes);
    settings.shadows = false;
    JAGE_CHECK(rn::StoreRangeTest::mobile_reserve(renderer, settings) < floor);
}

JAGE_TEST(cullgpu, scatter_skips_both_edges_of_a_window_without_shifting_the_next_entry) {
    namespace r = jage::rhi;
    namespace c = rn::cull;
    auto dev = jage::test::try_create_native_device("jage-scatter-range", true);
    if (!jage::test::require_graphics_device(dev, "instance store") || !rn::gpu_cull_capable(dev->capabilities())) return;
    rn::Renderer::Shader shader;
    std::string error;
    const bool built = rn::build_shader(*dev, "cull_stage.slang", "csScatter", r::ShaderStage::Compute, shader, error);
    JAGE_CHECK(built);
    if (!built) return;
    r::ComputePipelineDesc desc;
    desc.compute = shader.object.get();
    desc.name = "jage-scatter-range";
    const auto pipeline = dev->create_compute_pipeline(desc);
    JAGE_CHECK(pipeline.valid());
    if (!pipeline.valid()) return;

    std::array<std::uint32_t, c::kFHeader + 1> frame{};
    frame[c::kFFirstSlot] = 10;
    frame[c::kFSlots] = 2;
    frame[c::kFTotalWords] = frame[c::kFCamWords] = frame[c::kFCamKeys] = 1;
    frame[c::kFCamStartAt] = 4;
    frame[c::kFCamKeyAt] = 5;
    frame[c::kFBufferWords] = 9;
    frame[c::kFPrefixAt] = 1;
    frame[c::kFCamFadeAt] = 2;
    frame[c::kFHeader] = 60;
    frame[c::kFListEnd] = 64;
    const std::uint32_t owners[] = {9, 10, 12, 11, 0, 0, 1, 3, 0};
    const std::uint32_t work[] = {15, 0, 70, 71, 72, 73};
    std::array<std::uint32_t, 128> initial;
    initial.fill(0xababababu);
    const auto buffer = [&](const auto& words, std::string_view name) {
        const auto* data = reinterpret_cast<const std::uint8_t*>(std::data(words));
        return dev->create_buffer({sizeof(words), r::BufferUsage::Storage | r::BufferUsage::CopySource, r::MemoryKind::Device, name}, {data, sizeof(words)});
    };
    const auto header = buffer(frame, "jage-frame");
    const auto table = buffer(owners, "jage-owners");
    const auto scratch = buffer(work, "jage-work");
    const auto output = buffer(initial, "jage-list");
    const auto readback = dev->create_buffer({sizeof(initial), r::BufferUsage::CopyDest, r::MemoryKind::Readback, "jage-list-readback"});
    auto* list = dev->create_command_list(r::QueueType::Graphics, "jage-scatter");
    list->begin();
    using State = r::ResourceState;
    const r::BufferBarrier begin[] = {{scratch, State::Common, State::ShaderWrite}, {output, State::Common, State::ShaderWrite}};
    list->barrier({}, begin);
    r::ComputePassDesc pass;
    pass.name = "jage-scatter-range";
    list->begin_compute_pass(pass);
    list->set_pipeline(pipeline);
    for (const auto& binding : shader.bindings) {
        const auto handle = binding.name == "gCullFrame" ? header : binding.name == "gCullTables" ? table : binding.name == "gCullWork" ? scratch : output;
        list->set_parameter_buffer(r::BindingKind::StorageBuffer, binding.slot, handle, 0);
    }
    list->dispatch(1, 1, 1);
    list->end_compute_pass();
    const r::BufferBarrier copy[] = {{scratch, State::ShaderWrite, State::Common}, {output, State::ShaderWrite, State::CopySource}};
    list->barrier({}, copy);
    list->copy_buffer(output, 0, readback, 0, sizeof(initial));
    list->end();
    r::CommandList* lists[] = {list};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    const auto* data = static_cast<const std::uint32_t*>(dev->map(readback));
    JAGE_CHECK(data != nullptr);
    if (data) {
        std::printf("    list steps %08x %08x %08x %08x\n", data[120], data[122], data[124], data[126]);
        initial[122] = 0;
        initial[123] = 71;
        initial[126] = 15;
        initial[127] = 73;
        JAGE_CHECK(std::equal(initial.begin(), initial.end(), data));
        dev->unmap(readback);
    }
    dev->destroy_command_list(list);
    for (const auto handle : {header, table, scratch, output, readback}) dev->destroy(handle);
    dev->destroy(pipeline);
}

namespace {
// Frames of a bench on one stage, each held against the same frame with every instance compared again
struct Compares {
    static constexpr std::uint64_t kNobody = 0x5e1ea5e000002756ull;  // no renderer names it: binding it makes the next frame compare every instance
    Bench& b;
    rn::CullStage stage = rn::CullStage::Cpu;
    Run last;
    Run frame() {
        Run run;
        std::string error;
        JAGE_CHECK(render(*b.r, b.world, b.settings, stage, run, error));
        return run;
    }
    Run full() {
        b.r->bind_impostor(kNobody, 0);
        Run run = frame();
        JAGE_CHECK(run.stats.cull_compared > 0 && run.stats.cull_compared == run.stats.instances);
        return run;
    }
    static bool same(const Run& a, const Run& c) { return a.lists == c.lists && same_counts(a.stats, c.stats) && pixels_apart(a.image, c.image) == 0; }
    // The change is in its own frame's lists, nothing is compared after it, and the picture is the one a full compare gives
    void check(const char* what, bool redraws = true) {
        const Run now = frame();
        for (int f = 0; f < 3; ++f) {
            const Run still = frame();
            if (still.stats.cull_compared != 0 || still.lists != now.lists) std::printf("    %s: still frame %d compares %u of %u instances\n", what, f, still.stats.cull_compared, still.stats.instances);
            JAGE_CHECK(still.stats.cull_compared == 0 && still.lists == now.lists);
        }
        const Run settled = frame(), all = full();
        const bool seen = now.lists == all.lists && same(settled, all);
        const bool changed = last.image.empty() || last.lists != all.lists || pixels_apart(last.image, all.image) != 0;
        if (!seen || changed != redraws) std::printf("    %s: %s, %s\n", what, seen ? "seen" : "missed by the compare", changed ? "redrawn" : "the same picture");
        JAGE_CHECK(seen && changed == redraws);
        last = all;
    }
};
}  // namespace

JAGE_TEST(cullgpu, a_still_frame_compares_no_instance_and_every_change_is_in_its_frame) {
    Bench b;
    if (!b.ready(false)) return;
    b.settings.width = 160; b.settings.height = 90;
    b.settings.local_shadow_cache = false;
    const char* key = "test/still-subject";
    rn::GpuMaterial record;
    record.sampler = b.r->textures().sampler();
    record.base_color[0] = 0.1f; record.base_color[1] = 0.8f; record.base_color[2] = 0.1f;
    constexpr std::uint64_t kSubject = 7900, kFar = 7910;
    const jage::schema::Vec3 at{0, 1.5f, 3}, away{3000, 1.5f, 3};
    const jage::ecs::Entity subject = b.add(at, b.ts.mesh_cube, b.r->materials().add(key, record, "Lit", false, false), kSubject);
    (void)b.add(away, b.ts.mesh_cube, b.ts.materials[1], kFar);
    JAGE_CHECK(b.world.add(subject, jage::ecs::type_id<rn::MaterialOverride>()));
    const std::uint64_t ids[] = {subject.id()};
    const bool gpu = rn::gpu_cull_capable(b.dev->capabilities());
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && !gpu) { std::printf("    the device has no GPU cull stage: the CPU stage only\n"); break; }
        Compares c{b, stage, {}};
        const auto edit = [&] { b.world.advance_tick(); };
        const std::uint64_t block = b.r->create_property_block();
        b.world.get<rn::MaterialOverride>(subject)->block = block;
        edit();
        c.check("an override without a value");
        // none of these five writes a chunk
        b.r->property_block(block)->set_color("_BaseColor", {0.9f, 0.1f, 0.1f, 1});
        c.check("an override set");
        b.r->property_block(block)->set_color("_BaseColor", {0.1f, 0.1f, 0.9f, 1});
        c.check("an override changed");
        b.r->property_block(block)->clear();
        c.check("an override emptied");
        b.r->property_block(block)->set_color("_BaseColor", {0.1f, 0.1f, 0.9f, 1});
        c.check("an override set again");
        JAGE_CHECK(b.r->destroy_property_block(block));
        c.check("an override taken away");
        b.world.get<rn::MaterialOverride>(subject)->block = 0;
        edit();
        c.check("the override's component without a block", false);
        record.base_color[0] = 0.9f;
        JAGE_CHECK(b.r->materials().add(key, record, "Lit", false, false) == b.r->bound_material(kSubject + 1));
        c.check("a material edited in place");
        JAGE_CHECK(b.r->materials().remove(key));
        c.check("a material removed under its binding");
        record.base_color[0] = 0.1f;
        b.r->bind_material(kSubject + 1, b.r->materials().add(key, record, "Lit", false, false));
        c.check("a material bound");
        b.world.get<jage::scene::Transform>(subject)->position.x = 1;
        edit();
        c.check("an instance moved");
        b.world.set_enabled(subject, false);
        edit();
        c.check("an instance hidden");
        b.world.set_enabled(subject, true);
        edit();
        c.check("an instance shown");
        b.r->set_entities_drawn(b.world.id(), ids, false);
        c.check("an entity left undrawn");
        b.r->set_entities_drawn(b.world.id(), ids, true);
        c.check("an entity drawn again");
        b.settings.vegetation_density = 0.25f;  // the vegetation cells' own stage reads it, no instance does
        c.check("the vegetation density", false);
        b.settings.vegetation_density = 1;
        // the camera three kilometres on: the render origin follows it
        const jage::schema::Vec3 eye = b.world.get_read<jage::scene::Transform>(b.ts.camera)->position;
        const jage::schema::Vec3 before = b.r->render_origin();
        b.world.get<jage::scene::Transform>(b.ts.camera)->position.x = eye.x + away.x;
        edit();
        c.check("the origin moved");
        JAGE_CHECK(b.r->render_origin().x != before.x);
        b.world.get<jage::scene::Transform>(b.ts.camera)->position = eye;
        edit();
        c.check("the origin moved back");
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity second = b.world.create(types);
        b.world.get<jage::scene::Transform>(second)->position = {0, 3, 12};
        rn::Camera* view = b.world.get<rn::Camera>(second);
        view->viewport = {0.5f, 0, 0.5f, 1}; view->priority = 1; view->layers = 1; view->fov = 30;
        edit();
        c.check("a second view");
        JAGE_CHECK(c.last.stats.cameras == 2);
        b.world.get<jage::scene::Transform>(subject)->position = at;
        edit();
        c.check("an instance moved in two views");
        b.world.destroy(second);
        edit();
        c.check("one view again");
    }
}

// The culling box holds the farthest place the wind takes a vertex to: an edit of the sway alone moves it.
JAGE_TEST(cullgpu, a_sway_edited_in_place_widens_the_culling_box_in_its_frame) {
    Bench b;
    if (!b.ready(false)) return;
    b.settings.width = 160; b.settings.height = 90;
    b.settings.local_shadow_cache = false;
    const char* key = "test/still-sway";
    rn::GpuMaterial record;
    record.sampler = b.r->textures().sampler();
    const std::uint32_t material = b.r->materials().add(key, record, "Flat", false, false);
    const jage::ecs::Entity subject = b.add({0, 1.5f, 0}, b.ts.mesh_cube, material, 7920);
    Compares c{b, rn::CullStage::Cpu, {}};
    const std::uint64_t ids[] = {subject.id()};
    const auto listed = [&](const Run& run) {
        std::vector<std::uint32_t> slots;
        b.r->store_slots_of(ids, slots);
        std::vector<ListEntry> entries;
        JAGE_CHECK(entries_of(run.lists, entries) && slots.size() == 1);
        return !slots.empty() && std::any_of(entries.begin(), entries.end(), [&](const ListEntry& e) { return e.view == 0 && (e.slot & rn::kVisibleIndex) == slots[0]; });
    };
    // to the right until the camera no longer lists it
    bool outside = false;
    for (float x = 8; x < 64 && !outside; x += 1) {
        b.world.get<jage::scene::Transform>(subject)->position.x = x;
        b.world.advance_tick();
        outside = !listed(c.frame());
    }
    JAGE_CHECK(outside);
    c.check("beside the view");
    for (const bool sways : {true, false}) {
        record.wind[0] = sways ? 2.0f : 0.0f;
        JAGE_CHECK(b.r->materials().add(key, record, "Flat", false, false) == material);
        const Run now = c.frame();
        std::printf("    sway %.0f m: %s\n", static_cast<double>(record.wind[0]), listed(now) ? "listed" : "not listed");
        JAGE_CHECK(listed(now) == sways && now.lists == c.full().lists);
    }
}

// A mesh another crowd group left keeps nothing of it: sun, lamp and spot shadows, the depth culling and the picture are those of meshes of their own.
JAGE_TEST(cullgpu, a_mesh_handed_to_another_crowd_group_draws_and_casts_as_one_of_its_own) {
    Bench b;
    if (!b.ready(false)) return;
    constexpr std::uint64_t kBody = 7930;
    jage::assets::MeshBlob blob;
    jage::assets::MeshPrimitive& body = blob.lods.emplace_back().mesh;
    body = rn::make_cube(0.5f);
    body.joints.assign(body.positions.size() * 4, 0);
    body.weights.assign(body.positions.size() * 4, 0.0f);
    for (std::size_t v = 0; v < body.positions.size(); ++v) body.weights[v * 4] = 1;
    const std::uint32_t mesh = b.r->meshes().add_primitive("handed/body", body);
    const auto wears = [&](jage::schema::Vec3 at) {
        const jage::ecs::Entity e = b.add(at, mesh, b.ts.materials[0], kBody);
        JAGE_CHECK(b.world.add(e, jage::ecs::type_id<rn::SkinnedMesh>()));
        return e;
    };
    // the one that leaves its mesh stands raised by the lamp, the one that takes it comes from behind the wall into the spot's light
    const jage::ecs::Entity leaves = wears({-2.2f, 0.25f, 1}), takes = wears({0, 0.25f, 1}), stays = wears({0.5f, 0.25f, 1});
    const jage::ecs::Entity wall = b.add({0, 1.2f, 3}, b.ts.mesh_cube, b.ts.materials[0], 7935);
    b.world.get<jage::scene::Transform>(wall)->scale = {1.6f, 1.6f, 0.2f};
    const jage::assets::Mat4 bind[1] = {};
    JAGE_CHECK(b.r->bind_skin(kBody, blob, bind));
    std::unordered_map<std::uint64_t, std::uint64_t> poses, shares;
    b.r->set_pose_source([&](const jage::ecs::World&, jage::ecs::Entity e, std::uint64_t, std::span<rn::Mat4> bones) {
        const std::uint64_t pose = poses[e.id()];
        for (rn::Mat4& bone : bones) bone = rn::Mat4::translation(pose == 3 ? 2.2f : 0.0f, pose == 1 ? 1.0f : 0.0f, 0);
        return !bones.empty();
    });
    b.r->set_presentation_source([&](const jage::ecs::World&) { return rn::Renderer::PresentedFrame{nullptr, &shares}; });
    std::string error;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        const bool gpu = stage == rn::CullStage::Gpu;
        if (gpu && !rn::gpu_cull_capable(b.dev->capabilities())) { std::printf("    the device has no GPU cull stage: its leg is skipped\n"); continue; }
        rn::RenderSettings cached = b.settings;
        cached.cull_stage = stage;
        cached.sun_shadow_cache = cached.local_shadow_cache = true;
        cached.occlusion = gpu ? rn::Occlusion::On : rn::Occlusion::Off;
        rn::RenderSettings plain = cached;
        plain.local_shadow_cache = false;
        plain.occlusion = rn::Occlusion::Off;
        std::vector<std::uint8_t> before, handed, next, own;
        poses = {{leaves.id(), 1}, {takes.id(), 2}, {stays.id(), 2}};
        shares = poses;
        for (std::uint32_t f = 0; f < b.r->still_frames() + 4; ++f) { b.world.advance_tick(); JAGE_CHECK(b.r->render_to_image(b.world, cached, before, error)); }
        const bool culls = b.r->stats().occlusion;
        poses = {{leaves.id(), 2}, {takes.id(), 3}, {stays.id(), 2}};
        shares = poses;
        b.world.advance_tick();
        JAGE_CHECK(b.r->render_to_image(b.world, cached, handed, error));
        const rn::Renderer::SkinStats skin = b.r->skin_stats();
        b.world.advance_tick();
        JAGE_CHECK(b.r->render_to_image(b.world, cached, next, error));
        // Skin each member alone and redraw both sun grids without depth culling.
        shares.clear();
        b.world.advance_tick();
        b.r->empty_sun_shadow_cache();
        JAGE_CHECK(b.r->render_to_image(b.world, plain, own, error));
        JAGE_CHECK(b.r->stats().sun_shadow_views_cached == 0);
        std::printf("    %s stage, depth culling %s: %u meshes made at the hand-on, %zu pixels apart from meshes of their own in its frame, %zu in the next, %zu before\n", gpu ? "GPU" : "CPU", culls ? "on" : "off", skin.made,
                    pixels_apart(handed, own), pixels_apart(next, own), pixels_apart(before, own));
        JAGE_CHECK(skin.instances == 2 && skin.shared == 1 && skin.made == 0 && culls == (gpu && rn::occlusion_capable(b.dev->capabilities())));
        JAGE_CHECK(pixels_apart(before, own) > 100 && pixels_apart(handed, own) == 0 && pixels_apart(next, own) == 0);
    }
}

// Two poses, each shared by a group: the member that changes groups changes the mesh it draws, and no chunk and no binding.
JAGE_TEST(cullgpu, a_crowd_member_that_changes_groups_draws_the_new_groups_pose) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("cull-tests", true);
    if (!jage::test::require_graphics_device(dev, "a skinned crowd")) return;
    workers(0);
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SubmeshScene ss;
    JAGE_CHECK(rn::build_submesh_scene(renderer, world, ss, error));
    for (std::uint32_t p = 0; p < 2; ++p) {
        jage::assets::MeshBlob blob;
        jage::assets::LodLevel l;
        l.mesh = ss.primitives[p];
        l.mesh.joints.assign(l.mesh.positions.size() * 4, 0);
        l.mesh.weights.assign(l.mesh.positions.size() * 4, 0.0f);
        for (std::size_t v = 0; v < l.mesh.positions.size(); ++v) l.mesh.weights[v * 4] = 1;
        blob.lods.push_back(std::move(l));
        const jage::assets::Mat4 inverse_bind[1] = {};
        JAGE_CHECK(renderer.bind_skin(rn::mesh_part_key(ss.mesh, p), blob, inverse_bind));
    }
    // the first of each group is skinned, the member draws the vertices of the one it names
    world.destroy(ss.holed);
    const jage::ecs::Entity other = world.instantiate(ss.listed), member = world.instantiate(ss.listed);
    world.get<jage::scene::Transform>(other)->position.x = 1.1f;
    std::unordered_map<std::uint64_t, std::uint64_t> shares{{ss.listed.id(), 1}, {other.id(), 2}, {member.id(), 1}};
    for (const jage::ecs::Entity e : {ss.listed, other, member}) {
        JAGE_CHECK(world.add(e, jage::ecs::type_id<rn::SkinnedMesh>()));
        world.get<jage::scene::Transform>(e)->position.y = e == member ? -0.9f : 0.9f;
    }
    world.advance_tick();
    renderer.set_pose_source([&](const jage::ecs::World&, jage::ecs::Entity e, std::uint64_t, std::span<rn::Mat4> bones) {
        const auto group = shares.find(e.id());
        for (rn::Mat4& bone : bones) bone = rn::Mat4::translation(group != shares.end() && group->second == 1 ? 0.3f : -0.3f, 0, 0);
        return !bones.empty() && group != shares.end();
    });
    renderer.set_presentation_source([&](const jage::ecs::World&) { return rn::Renderer::PresentedFrame{nullptr, &shares}; });
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> first, moved, all, rests;
    for (int f = 0; f < 4; ++f) JAGE_CHECK(renderer.render_to_image(world, settings, first, error));
    std::printf("    %u of %u instances share a group's vertices, a held pose compares %u\n", renderer.skin_stats().shared, renderer.stats().instances, renderer.stats().cull_compared);
    JAGE_CHECK(renderer.skin_stats().shared == 2 && renderer.stats().cull_compared == 0);
    shares[member.id()] = 2;
    JAGE_CHECK(renderer.render_to_image(world, settings, moved, error));
    const std::uint32_t compared = renderer.stats().cull_compared;
    std::printf("    a change of group compares %u instances\n", compared);
    JAGE_CHECK(compared == 2);  // the member's two primitives
    renderer.bind_impostor(Compares::kNobody, 0);
    JAGE_CHECK(renderer.render_to_image(world, settings, all, error));
    JAGE_CHECK(pixels_apart(first, all) > 0 && pixels_apart(moved, all) == 0);
    // without a pose it draws its own mesh again, which no list of the frame names
    shares.erase(member.id());
    JAGE_CHECK(renderer.render_to_image(world, settings, rests, error));
    JAGE_CHECK(renderer.stats().cull_compared == 2);
    renderer.bind_impostor(Compares::kNobody, 0);
    JAGE_CHECK(renderer.render_to_image(world, settings, all, error));
    JAGE_CHECK(pixels_apart(moved, all) > 0 && pixels_apart(rests, all) == 0);
}

namespace {
enum class Deform { Rigid, Skin, Shape, Timed };

void close_camera(bool target, Deform mode) {
    auto dev = jage::test::try_create_native_device("camera-levels", true);
    if (!jage::test::require_graphics_device(dev, "camera mesh levels")) return;
    workers(0);
    rn::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    jage::assets::MeshBlob blob;
    for (bool fine : {true, false}) {
        auto& level = blob.lods.emplace_back();
        level.screen_fraction = fine ? 1.0f : 0.02f;
        auto& mesh = level.mesh;
        mesh = fine ? rn::make_sphere(0.5f, 124, 108) : rn::make_sphere(0.5f, 8, 4);
        if (mode == Deform::Skin) {
            mesh.joints.resize(mesh.positions.size() * 4);
            mesh.weights.resize(mesh.positions.size() * 4);
            for (std::size_t i = 0; i < mesh.positions.size(); ++i) mesh.weights[i * 4] = 1;
        } else if (mode == Deform::Shape) {
            auto& shape = mesh.shapes.emplace_back();
            shape.name = "Lift";
            shape.initial = 1;
            for (std::uint32_t i = 0; i < mesh.positions.size(); ++i) shape.deltas.push_back({i, {0, 0.05f, 0}, {}, {}});
        }
    }
    renderer.bind_mesh(43, renderer.meshes().add("camera/levels", blob));
    rn::RuntimeMaterial red(mode == Deform::Timed ? "Lit" : "Unlit");
    JAGE_CHECK(red.set_color("_BaseColor", {1, 0, 0, 1}));
    if (mode == Deform::Timed) JAGE_CHECK(red.set_color("_EmissionColor", {1, 0, 0, 1}));
    jage::ecs::World world;
    const auto model = world.create<jage::scene::Transform, rn::MeshRenderer>();
    auto& mr = *world.get<rn::MeshRenderer>(model);
    mr.mesh.id = 43;
    mr.material.id = renderer.create_material("camera/red", red);
    mr.lod_fade_animate = mode == Deform::Timed;
    if (mode == Deform::Skin) {
        const jage::assets::Mat4 bind[1] = {};
        JAGE_CHECK(renderer.bind_skin(43, blob, bind));
        JAGE_CHECK(world.add(model, jage::ecs::type_id<rn::SkinnedMesh>()));
        renderer.set_pose_source([](const auto&, auto, auto, std::span<rn::Mat4> bones) { bones[0] = rn::Mat4::translation(0.1f, 0, 0); return true; });
    } else if (mode == Deform::Shape) JAGE_CHECK(renderer.bind_skin(43, blob, {}));
    const bool shared = mode == Deform::Skin || mode == Deform::Shape;
    const auto main = world.create<jage::scene::Transform, rn::Camera>();
    const auto close = world.create<jage::scene::Transform, rn::Camera>();
    for (auto e : {main, close}) {
        auto& cam = *world.get<rn::Camera>(e);
        cam.clear_flags = rn::CameraClearFlags::SolidColor;
        cam.clear_color = {0, 0, 0, 1};
        cam.far_plane = 3000;
        cam.msaa = 1;
    }
    world.get<rn::Camera>(main)->priority = 1;
    rn::CameraTargetScene scene;
    if (target) {
        scene.render_texture = renderer.create_render_texture("camera/detail", 64, 64);
        world.get<rn::Camera>(close)->target_texture.id = scene.render_texture;
    } else {
        world.get<rn::Camera>(main)->viewport = {0, 0, 0.5f, 1};
        world.get<rn::Camera>(close)->viewport = {0.5f, 0, 0.5f, 1};
    }
    const float near_z = target ? 1.5f : 3.0f, far_z = target ? 1000.0f : 2000.0f;
    world.get<jage::scene::Transform>(close)->position.z = near_z;
    auto settings = rn::test_scene_settings();
    settings.width = 128;
    settings.height = 64;
    settings.mesh_lod_threshold = 1;
    settings.shadows = false;
    settings.environment_amortised = false;
    std::vector<std::uint8_t> image;
    const auto draw = [&](float z, double time) {
        settings.time_seconds = time;
        world.get<jage::scene::Transform>(main)->position.z = z;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, image, error));
        JAGE_CHECK(renderer.stats().cameras == 2 && renderer.stats().gpu_cull == (settings.cull_stage == rn::CullStage::Gpu));
    };
    const auto picture = [&] {
        std::vector<std::uint8_t> pixels;
        if (target) { JAGE_CHECK(rn::camera_target_readback(renderer, scene, pixels, error)); }
        else if (image.size() == 128 * 64 * 4)
            for (int y = 0; y < 64; ++y) pixels.insert(pixels.end(), image.begin() + (128 * y + 64) * 4, image.begin() + (128 * y + 128) * 4);
        return pixels;
    };
    for (const auto stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(dev->capabilities())) continue;
        settings.cull_stage = stage;
        const double start = stage == rn::CullStage::Cpu ? 0.0 : 4.0;
        draw(near_z, start);
        if (mode == Deform::Timed) draw(near_z, start + 1);
        const auto detailed = picture();
        JAGE_CHECK(detailed.size() == 64 * 64 * 4 && detailed[(32 * 64 + 32) * 4] > 150);
        if (shared) JAGE_CHECK(renderer.skin_stats().vertices == 13625 && renderer.skin_stats().dispatches == 1);
        draw(far_z, start + 2);
        if (mode == Deform::Timed) draw(far_z, start + 2.4);
        const auto actual = picture();
        const auto skin = renderer.skin_stats();
        const char* kind = mode == Deform::Skin ? "skin" : mode == Deform::Shape ? "shape" : mode == Deform::Timed ? "timed" : "rigid";
        std::printf("    close view %s %s %s: %zu pixels differ, %u vertices, %u dispatches\n",
                    stage == rn::CullStage::Cpu ? "CPU" : "GPU", target ? "texture" : "split", kind, pixels_apart(actual, detailed), skin.vertices, skin.dispatches);
        JAGE_CHECK(actual == detailed);
        if (shared) JAGE_CHECK(skin.vertices == 13625 && skin.dispatches == 1);
        if (mode == Deform::Rigid) {
            const auto& levels = renderer.stats().lod_histogram;
            JAGE_CHECK(levels.size() >= 2 && levels[1] == 1);
        }
        if (mode != Deform::Skin) continue;
        world.get<rn::Camera>(close)->layers = 2;
        draw(far_z, start + 2.5);
        JAGE_CHECK(renderer.skin_stats().vertices == 45 && renderer.skin_stats().dispatches == 1);
        world.get<rn::Camera>(close)->layers = 1;
        world.get<rn::Camera>(main)->far_plane = 100;
        draw(far_z, start + 3);
        JAGE_CHECK(renderer.skin_stats().offscreen == 0 && renderer.skin_stats().vertices == 13625 && picture() == detailed);
        world.get<rn::Camera>(main)->far_plane = 3000;
        if (target) {
            world.get<rn::Camera>(close)->viewport = {0, 0, 1, 0.125f};
            draw(far_z, start + 3.25);
            JAGE_CHECK(renderer.skin_stats().vertices == 45);
            world.get<rn::Camera>(close)->viewport = {0, 0, 1, 1};
            auto& lens = *world.get<rn::Camera>(close);
            lens.orthographic = true;
            lens.ortho_size = 1;
            world.get<jage::scene::Transform>(close)->position.z = far_z;
            draw(far_z, start + 3.5);
            JAGE_CHECK(renderer.skin_stats().vertices == 13625);
            world.get<rn::Camera>(close)->orthographic = false;
            // a script renders the far camera before every frame of the near one
            draw(near_z, start + 3.6);
            JAGE_CHECK(renderer.skin_stats().vertices == 13625);
            int changes = 0, still = 0;
            for (int i = 0; i < 4; ++i) {
                world.advance_tick();
                dev->begin_frame();
                JAGE_CHECK(renderer.render_camera(world, close, settings));
                dev->end_frame();
                changes += renderer.skin_stats().vertices != 13625 ? 1 : 0;
                JAGE_CHECK(renderer.skin_stats().dispatches == 1);
                draw(near_z, start + 3.61 + 0.01 * i);
                changes += renderer.skin_stats().vertices != 13625 ? 1 : 0;
                still += renderer.skin_stats().moving != 1 ? 1 : 0;
            }
            std::printf("    a camera rendered before each of 4 frames: %d level changes, %d frames without skin motion\n", changes, still);
            JAGE_CHECK(changes == 0 && still == 0);
            // the main camera's layers leave the model out and a mirror shows it, with the far camera and without
            const auto mirror = world.create<jage::scene::Transform, rn::PlanarReflectionProbe>();
            world.get<jage::scene::Transform>(mirror)->position.y = -1;
            world.get<rn::PlanarReflectionProbe>(mirror)->culling_mask = 1;
            world.get<rn::Camera>(main)->layers = 2;
            settings.reflection_probe_blending = true;
            const auto mirrored = [&] {
                world.advance_tick();
                JAGE_CHECK(renderer.render_to_image(world, settings, image, error));
                return renderer.skin_stats().vertices;
            };
            const auto beside_far = mirrored();
            world.get<rn::Camera>(close)->layers = 2;
            const auto alone = mirrored();
            std::printf("    in a mirror alone %u vertices, beside a far camera %u\n", alone, beside_far);
            JAGE_CHECK(beside_far == 13625 && alone == 13625);
            settings.reflection_probe_blending = false;
            world.destroy(mirror);
            // and a probe's capture alone, in a frame and in the pass of a camera rendered on request
            const auto probe = world.create<jage::scene::Transform, rn::ReflectionProbe>();
            world.get<jage::scene::Transform>(probe)->position.z = near_z;
            auto& capture = *world.get<rn::ReflectionProbe>(probe);
            capture.type = rn::ReflectionProbeType::Realtime;
            capture.refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
            capture.resolution = 16;
            capture.culling_mask = 1;
            const auto in_frame = mirrored();
            world.advance_tick();
            dev->begin_frame();
            JAGE_CHECK(renderer.render_camera(world, close, settings));
            dev->end_frame();
            const auto on_request = renderer.skin_stats().vertices;
            world.get<rn::ReflectionProbe>(probe)->culling_mask = 2;
            const auto unseen = mirrored();
            std::printf("    in a probe's capture alone %u vertices, in a script's pass %u, with no layer in common %u\n", in_frame, on_request, unseen);
            JAGE_CHECK(in_frame == 13625 && on_request == 13625 && unseen == 0);
            world.destroy(probe);
            world.get<rn::Camera>(main)->layers = ~0u;
            world.get<rn::Camera>(close)->layers = 1;
            world.get<jage::scene::Transform>(close)->position.z = near_z;
        }
    }
    if (mode == Deform::Skin && target) {
        world.destroy(close);
        world.get<jage::scene::Transform>(main)->position.z = near_z;
        world.advance_tick();
        settings.width = 64;
        std::array<std::int64_t, 17> times{};
        for (auto& ns : times) {
            JAGE_CHECK(renderer.render_to_image(world, settings, image, error));
            const auto stats = renderer.skin_stats();
            JAGE_CHECK(renderer.stats().cameras == 1 && stats.dispatches == 1 && stats.vertices == 13625);
            ns = stats.cpu_ns;
        }
        std::sort(times.begin(), times.end());
        std::printf("    one camera 13625 vertices 1 dispatch, image %016llx, median skin CPU %lld ns\n",
                    static_cast<unsigned long long>(jage::core::xxh64(image.data(), image.size(), 0)), static_cast<long long>(times[times.size() / 2]));
    }
}
}  // namespace

JAGE_TEST(cullgpu, a_texture_camera_picks_its_own_rigid_level) { close_camera(true, Deform::Rigid); }
JAGE_TEST(cullgpu, a_texture_camera_keeps_the_skin_it_sees_up_close) { close_camera(true, Deform::Skin); }
JAGE_TEST(cullgpu, a_split_camera_picks_its_own_rigid_level) { close_camera(false, Deform::Rigid); }
JAGE_TEST(cullgpu, a_split_camera_keeps_the_skin_it_sees_up_close) { close_camera(false, Deform::Skin); }
JAGE_TEST(cullgpu, a_close_camera_keeps_the_vertices_of_a_blend_shape) { close_camera(true, Deform::Shape); }
JAGE_TEST(cullgpu, a_texture_camera_ignores_the_frame_cameras_timed_fade) { close_camera(true, Deform::Timed); }
JAGE_TEST(cullgpu, a_split_camera_ignores_the_frame_cameras_timed_fade) { close_camera(false, Deform::Timed); }
