// The renderer's memory rules (manual 26, "Memory of a built player"): a frame owns what it uses and no more.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/vertex_layout.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "free_memory.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/components.hpp"
#include "jage/platform/thread.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/assets/texture.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/reflection_probes.hpp"
#include "jage/renderer/reflections_scene.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/upscaler.hpp"
#include "jage/renderer/sky_tables.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "../../rhi/tests/pausable_device.hpp"
#if defined(__APPLE__)
#include "../../rhi/src/metal/metal_faults.hpp"
#endif
#include "../src/shadow_atlas.hpp"
#include "../src/shared_content.hpp"
#include "depth_reader.hpp"
#include "refusal.hpp"
#include "texture_texels.hpp"

namespace rn = jage::renderer;

namespace {
// A device and renderer of the memory suite, and a world of one camera and one cube lit by what a case adds.
struct Env {
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    jage::ecs::Entity camera;
    Env() : Env(nullptr, false) {}
    // on another case's device, and holding what it holds once with it
    Env(jage::rhi::Device* on, bool share) {
        if (on == nullptr) device = jage::test::try_create_native_device("renderer-memory-tests", true);
        if (on == nullptr) on = device.get();
        if (on == nullptr) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*on);
        if (share) renderer->share_content();
        std::string error;
        if (!renderer->init(error) || !error.empty()) { std::printf("    %s\n", error.c_str()); renderer.reset(); return; }
        // the donor world fills the renderer's mesh and material stores; the case's world uses the cube and the first material
        jage::ecs::World donor;
        rn::TestScene ts;
        if (!rn::build_test_scene(*renderer, donor, ts, error)) { std::printf("    %s\n", error.c_str()); renderer.reset(); return; }
        renderer->bind_mesh(5000, ts.mesh_cube);
        renderer->bind_material(5001, ts.materials[0]);
        const jage::ecs::TypeId camera_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        camera = world.create(camera_types);
        world.get<jage::scene::Transform>(camera)->position = {0, 1, 3};
        const jage::ecs::TypeId cube_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity cube = world.create(cube_types);
        world.get<jage::scene::Transform>(cube)->position = {0, 0.5f, -2};
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(cube);
        mr->mesh.id = 5000;
        mr->material.id = 5001;
        add_light(rn::LightKind::Directional, {0, 3, 0});
        world.advance_tick();
    }
    [[nodiscard]] bool ok() const { return renderer != nullptr; }
    // a cube `out` metres away (80: the sun's levels reach past 64 m, so it takes all four)
    void add_far_cube(float out = 80) {
        const jage::ecs::TypeId cube_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity cube = world.create(cube_types);
        world.get<jage::scene::Transform>(cube)->position = {0, 0.5f, 3 - out};
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(cube);
        mr->mesh.id = 5000;
        mr->material.id = 5001;
    }
    jage::ecs::Entity add_light(rn::LightKind kind, jage::schema::Vec3 at) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity e = world.create(types);
        world.get<jage::scene::Transform>(e)->position = at;
        rn::Light* l = world.get<rn::Light>(e);
        l->kind = kind;
        rn::set_reference_intensity(*l, 1);
        l->range = 8;
        l->shadows = true;
        return e;
    }
    [[nodiscard]] bool frame(const rn::RenderSettings& settings, std::vector<std::uint8_t>* out = nullptr) {
        std::vector<std::uint8_t> pixels;
        std::string error;
        world.advance_tick();
        const bool ok_frame = renderer->render_to_image(world, settings, out != nullptr ? *out : pixels, error);
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        return ok_frame;
    }
};
rn::RenderSettings small_settings() {
    rn::RenderSettings s;
    s.width = 320;
    s.height = 180;
    s.shadow_level_resolution = 1024;  // every level a quarter of the 4096 cap
    s.scene_clipmap = rn::SceneClipmapTier::Off;  // its compute passes are the clipmap's tests'
    return s;
}
}  // namespace

JAGE_TEST(memory, a_cached_sun_reserves_half_the_atlas_within_the_cap) {
    rn::ShadowView views[4]{};
    for (auto& v : views) v.size = 2048;
    namespace sa = rn::shadow_atlas;
    JAGE_CHECK(sa::side(views, 8192, false) == 4096);
    JAGE_CHECK(sa::side(views, 8192, true) == 8192);
    JAGE_CHECK(sa::side(views, 16384, true) == 8192);
    JAGE_CHECK(sa::side(views, 4096, true) == 4096);
    JAGE_CHECK(!sa::fits(views, 4096, true) && sa::fits(views, 8192, true));
    JAGE_CHECK(sa::side(std::span(views).first(2), 8192, true) == 4096);
}

// The editor's Scene and Game view draw one world on one device: its meshes and textures exist once, and a view that writes into one takes its own.
JAGE_TEST(memory, two_sharing_renderers_hold_meshes_and_textures_once_and_part_at_a_write) {
    Env a(nullptr, true);
    if (!jage::test::require_graphics_device(a.device, "shared content")) return;
    JAGE_CHECK(a.ok());
    if (!a.ok()) return;
    const auto checker = [](std::uint32_t cell, std::uint8_t tint) {
        std::vector<jage::assets::Image> mips;
        for (std::uint32_t side = 256; side != 0; side /= 2) {
            jage::assets::Image image;
            image.width = image.height = side;
            image.pixels.resize(static_cast<std::size_t>(side) * side * 4);
            for (std::uint32_t y = 0; y < side; ++y) for (std::uint32_t x = 0; x < side; ++x) {
                const bool on = ((x * 256 / side / cell) + (y * 256 / side / cell)) % 2 == 0;
                const std::uint8_t texel[4] = {on ? tint : std::uint8_t{20}, on ? std::uint8_t{220} : std::uint8_t{40}, 60, 255};
                std::memcpy(image.pixels.data() + (static_cast<std::size_t>(y) * side + x) * 4, texel, 4);
            }
            mips.push_back(std::move(image));
        }
        return mips;
    };
    const std::vector<jage::assets::Image> first = checker(32, 240), second = checker(64, 10);
    const auto bind = [&](Env& e) {
        rn::GpuMaterial m;
        m.sampler = e.renderer->textures().sampler();
        m.base_map = e.renderer->textures().add_mips("shared/checker", first);
        e.renderer->bind_material(5001, e.renderer->materials().add("shared/material", m, "Lit", false, false));
        return m.base_map != 0;
    };
    const auto held = [&](std::string_view start) {
        std::uint64_t bytes = 0;
        for (const jage::rhi::MemoryUse& u : a.device->memory_by_name()) if (!u.deferred && u.name.starts_with(start)) bytes += u.bytes;
        return bytes;
    };
    const auto content = [&] { return std::pair{held("geometry-pool") + held("mesh-uv23"), held("renderer-texture-mips")}; };
    const auto settle = [&] { for (int i = 0; i < 5; ++i) { a.device->begin_frame(); a.device->end_frame(); } a.device->wait_idle(); };
    const rn::RenderSettings settings = small_settings();
    std::vector<std::uint8_t> own, again, other;
    JAGE_CHECK(bind(a) && a.frame(settings, &own));
    const auto one = content();
    if (a.device->memory_by_name().empty()) { std::printf("    the backend names no memory: counts skipped\n"); return; }
    JAGE_CHECK(one.first != 0 && one.second != 0);
    std::pair<std::uint64_t, std::uint64_t> two, alone, written;
    {
        Env b(a.device.get(), true);
        JAGE_CHECK(b.ok() && bind(b) && b.frame(settings, &other) && other == own);
        two = content();
        JAGE_CHECK(two == one);
        rn::TextureStore& textures = b.renderer->textures();
        jage::rhi::TextureType type = jage::rhi::TextureType::Texture3D;
        JAGE_CHECK(textures.add_alias("shared/by-name", "shared/checker") && textures.texture("shared/checker").valid());
        JAGE_CHECK(textures.texture("shared/by-name") == textures.texture("shared/checker"));
        JAGE_CHECK(textures.texture_type("shared/by-name", type) && type == jage::rhi::TextureType::Texture2D);
        JAGE_CHECK(textures.format("shared/by-name") == textures.format("shared/checker") && textures.format("shared/by-name") != jage::rhi::Format::Unknown);
        {
            Env c(a.device.get(), false);
            JAGE_CHECK(c.ok() && bind(c) && c.frame(settings, &other) && other == own);
            alone = content();
            JAGE_CHECK(alone.first == one.first * 2 && alone.second == one.second * 2);
        }
        JAGE_CHECK(b.renderer->textures().update("shared/checker", second) && b.frame(settings, &other) && other != own);
        settle();
        written = content();
        JAGE_CHECK(written.first == one.first && written.second == one.second * 2);
        JAGE_CHECK(a.frame(settings, &again) && again == own);
        JAGE_CHECK(b.renderer->textures().update("shared/checker", first) && b.frame(settings, &other) && other == own);
        b.renderer->meshes().release(b.renderer->meshes().find("test/cube"));
        JAGE_CHECK(a.frame(settings, &again) && again == own);
    }
    settle();
    JAGE_CHECK(content() == one && a.frame(settings, &again) && again == own);
    JAGE_CHECK(a.renderer->textures().remove("shared/checker"));
    settle();
    JAGE_CHECK(content().second == 0);
    std::printf("    meshes and textures: one %.2f and %.2f MB, two sharing %.2f and %.2f, two not sharing %.2f and %.2f, after a write %.2f and %.2f\n", static_cast<double>(one.first) / 1e6, static_cast<double>(one.second) / 1e6,
                static_cast<double>(two.first) / 1e6, static_cast<double>(two.second) / 1e6, static_cast<double>(alone.first) / 1e6, static_cast<double>(alone.second) / 1e6, static_cast<double>(written.first) / 1e6, static_cast<double>(written.second) / 1e6);
    jage::jobs::stop();
}

JAGE_TEST(memory, mesh_copies_lists_and_graphs_have_their_own_pools) {
    const auto held = [](std::string_view name) {
        for (const jage::core::MemoryRow& r : jage::core::memory_report().rows) if (r.name == name) return r.bytes;
        return std::uint64_t{0};
    };
    const std::uint64_t graphs = held("graph-materials");
    {
        rn::GraphMaterialSource source;
        for (int i = 0; i < 100; ++i) source.graph.nodes.emplace_back();
        source.count();
        JAGE_CHECK(held("graph-materials") >= graphs + 100 * sizeof(jage::shadergraph::Node));
    }
    JAGE_CHECK(held("graph-materials") == graphs);
    {
        jage::core::json::Value text(jage::core::json::Object{});
        text.set("note", jage::core::json::Value(std::string(10'000, 'x')));
        const rn::RuntimeMaterial one(std::make_shared<rn::GraphMaterialSource>(), text);
        const rn::RuntimeMaterial two = one;
        JAGE_CHECK(held("graph-materials") >= graphs + 20'000 && two.is_graph());
    }
    JAGE_CHECK(held("graph-materials") == graphs);
    const std::uint64_t meshes = held("mesh-geometry"), lists = held("renderer-lists");
    {
        Env e;
        if (!jage::test::require_graphics_device(e.device, "memory pools")) return;
        JAGE_CHECK(e.ok());
        if (!e.ok()) return;
        for (int i = 0; i < 2; ++i) JAGE_CHECK(e.frame(small_settings()));
        JAGE_CHECK(held("mesh-geometry") > meshes && held("renderer-lists") == lists);  // no recording runs: a frame counts no list
        e.renderer->count_memory();
        JAGE_CHECK(held("renderer-lists") > lists);
    }
    JAGE_CHECK(held("mesh-geometry") == meshes && held("renderer-lists") == lists);
}

JAGE_TEST(memory, a_texture_and_a_buffer_of_one_name_are_two_rows_of_the_device_and_one_of_a_bench) {
    const auto device = jage::test::try_create_native_device("renderer-memory-names", true);
    if (!jage::test::require_graphics_device(device != nullptr, "device rows")) return;
    jage::rhi::TextureDesc td;
    td.width = td.height = 256;
    td.name = "one-name";
    const jage::rhi::TextureHandle texture = device->create_texture(td);
    jage::rhi::BufferDesc bd;
    bd.size = 1u << 20;
    bd.usage = jage::rhi::BufferUsage::Storage;
    bd.name = "one-name";
    const jage::rhi::BufferHandle buffer = device->create_buffer(bd);
    JAGE_CHECK(texture.valid() && buffer.valid());
    std::uint64_t bytes[2] = {}, total = 0;
    int rows = 0, merged = 0;
    for (const jage::rhi::MemoryUse& u : device->memory_by_name()) if (u.name == "one-name") { bytes[u.kind == jage::rhi::MemoryUse::Kind::Texture ? 1 : 0] = u.bytes; ++rows; }
    JAGE_CHECK(rows == 2 && bytes[0] >= bd.size && bytes[1] >= 256u * 256u * 4u);
    int reported = 0;
    for (const jage::core::MemoryRow& r : jage::core::memory_report().rows) if (r.name == "one-name") { JAGE_CHECK(r.bytes == bytes[r.texture ? 1 : 0]); ++reported; }
    for (const jage::rhi::MemoryUse& u : jage::rhi::merge_kinds(device->memory_by_name())) if (u.name == "one-name") { total = u.bytes; ++merged; }
    JAGE_CHECK(reported == 2 && merged == 1 && total == bytes[0] + bytes[1]);
    device->destroy(texture);
    device->destroy(buffer);
}

// The settings' atlas is the cap: the tiles keep their size (a cascade is a quarter of the cap) and the texture is the smallest power of two the views fit in.
// An array whose texture and copies another thread made goes in with a submit; a sharing renderer takes that one and makes none.
JAGE_TEST(memory, an_array_recorded_off_the_frame_is_held_once_and_an_unused_one_leaves_nothing) {
    Env a(nullptr, true);
    if (!jage::test::require_graphics_device(a.device, "an array recorded off the frame")) return;
    Env b(a.device.get(), true);
    JAGE_CHECK(a.ok() && b.ok());
    if (a.device->memory_by_name().empty()) { std::printf("    the backend names no memory: counts skipped\n"); return; }
    const auto arrays = [&] {
        std::uint32_t n = 0;
        for (const jage::rhi::MemoryUse& u : a.device->memory_by_name()) if (!u.deferred && u.name == "renderer-encoded-array") n += u.count;
        return n;
    };
    const auto staged = [&](Env& e, std::uint8_t seed) {
        std::vector<jage::assets::TextureBlob> layers(2);
        for (std::size_t l = 0; l < layers.size(); ++l) {
            layers[l].format = jage::rhi::Format::RGBA8Unorm;
            layers[l].width = layers[l].height = 64;
            layers[l].mips.push_back({64, 64, std::vector<std::uint8_t>(64u * 64u * 4u, static_cast<std::uint8_t>(seed + l))});
        }
        const rn::TextureStore& textures = e.renderer->textures();
        std::shared_ptr<rn::TextureStore::StagedArray> s;
        std::thread([&] {
            s = textures.stage_encoded_array(layers, 0);
            if (s != nullptr) textures.record_staged_array(*s);
        }).join();
        return s;
    };
    const std::uint32_t none = arrays();
    const auto first = staged(a, 10);
    JAGE_CHECK(first != nullptr && first->copies != nullptr && arrays() == none + 1);
    JAGE_CHECK(first != nullptr && a.renderer->textures().add_encoded_array("recorded", *first) != 0 && first->copies == nullptr && !first->texture.valid() && arrays() == none + 1);
    const auto second = staged(b, 10);
    JAGE_CHECK(second != nullptr && second->copies == nullptr && b.renderer->textures().add_encoded_array("recorded", *second) != 0 && arrays() == none + 1);
    auto unused = staged(a, 90);
    JAGE_CHECK(unused != nullptr && arrays() == none + 2);
    unused.reset();
    JAGE_CHECK(arrays() == none + 1);
    a.device->wait_idle();
}

// Bug: on OpenGL ES and WebGPU the frame that started a world's terrain made its layers' arrays and submitted every copy of them
JAGE_TEST(memory, an_array_copied_in_steps_makes_one_texture_and_holds_the_texels_it_was_staged_with) {
    Env env;
    if (!jage::test::require_graphics_device(env.device, "an array copied in steps")) return;
    JAGE_CHECK(env.ok());
    if (!env.ok()) return;
    namespace r = jage::rhi;
    r::Device& dev = *env.device;
    const auto arrays = [&] {
        std::uint32_t n = 0;
        for (const r::MemoryUse& u : dev.memory_by_name()) if (!u.deferred && u.name == "renderer-encoded-array") n += u.count;
        return n;
    };
    std::vector<jage::assets::TextureBlob> layers(2);
    for (std::size_t l = 0; l < layers.size(); ++l) {
        layers[l].format = r::Format::RGBA8Unorm;
        layers[l].width = layers[l].height = 64;
        for (const std::uint32_t side : {64u, 32u}) {
            std::vector<std::uint8_t> texels(static_cast<std::size_t>(side) * side * 4u);
            for (std::size_t i = 0; i < texels.size(); ++i) texels[i] = static_cast<std::uint8_t>(i / 4 * 7 + i / 256 * 3 + l * 50 + side);
            layers[l].mips.push_back({side, side, std::move(texels)});
        }
    }
    rn::TextureStore& textures = env.renderer->textures();
    const auto staged = [&] {
        std::shared_ptr<rn::TextureStore::StagedArray> s;
        std::thread([&] { s = textures.stage_encoded_array(layers, 0); }).join();
        return s;
    };
    const auto level = [&](r::TextureHandle texture, std::uint32_t mip, std::uint32_t layer) {
        const std::uint32_t side = 64u >> mip, pitch = r::texture_copy_pitch(side * 4);
        r::BufferDesc bd;
        bd.size = std::uint64_t{pitch} * side;
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        const r::BufferHandle buffer = dev.create_buffer(bd);
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "array-readback");
        cl->begin();
        const r::TextureBarrier to_copy[] = {{texture, r::ResourceState::CopyDest, r::ResourceState::CopySource}}, back[] = {{texture, r::ResourceState::CopySource, r::ResourceState::CopyDest}};
        cl->barrier(to_copy, {});
        r::TextureRegion region;
        region.mip = mip;
        region.layer = layer;
        cl->copy_texture_to_buffer(texture, region, buffer, 0, pitch);
        cl->barrier(back, {});
        cl->end();
        r::CommandList* lists[] = {cl};
        dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
        dev.destroy_command_list(cl);
        std::vector<std::uint8_t> out;
        const auto* p = static_cast<const std::uint8_t*>(dev.map(buffer));
        for (std::uint32_t y = 0; p != nullptr && y < side; ++y) out.insert(out.end(), p + std::size_t{y} * pitch, p + std::size_t{y} * pitch + side * 4u);
        dev.destroy(buffer);
        return out;
    };
    const std::uint32_t none = arrays();
    const bool counts = !dev.memory_by_name().empty();
    for (const int stop_after : {1000, 4}) {  // 4: the start comes before the last step
        const std::string key = "stepped-" + std::to_string(stop_after);
        const auto s = staged();
        JAGE_CHECK(s != nullptr);
        if (s == nullptr) return;
        int calls = 0, most_levels = 0;
        for (bool done = false; !done && calls < stop_after; ++calls) {
            const std::size_t before = s->copied;
            done = textures.step_staged_array(*s, 16u * 256u);  // 16 rows of a level whose rows take 256 bytes
            most_levels = std::max(most_levels, static_cast<int>(s->copied - before));
        }
        JAGE_CHECK(calls == (stop_after == 4 ? 4 : 13) && most_levels <= 1);  // the texture, then 4 and 2 bands of each layer
        const std::uint32_t held = arrays();
        const std::uint32_t index = textures.add_encoded_array(key, *s);
        JAGE_CHECK(index != 0 && !s->texture.valid() && (!counts || arrays() == held));
        for (std::uint32_t l = 0; l < 2; ++l) for (std::uint32_t m = 0; m < 2; ++m) JAGE_CHECK(level(textures.texture(key), m, l) == layers[l].mips[m].bytes);
    }
    auto left = staged();
    if (left != nullptr) for (int i = 0; i < 3; ++i) JAGE_CHECK(!textures.step_staged_array(*left, 16u * 256u));
    left.reset();
    JAGE_CHECK(!counts || arrays() == none + 2);
    dev.wait_idle();
}

JAGE_TEST(memory, one_directional_light_with_four_levels_takes_an_atlas_of_2048) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    env.add_far_cube();
    rn::RenderSettings settings = small_settings();
    settings.sun_shadow_cache = false;
    JAGE_CHECK(settings.shadow_atlas == 4096 && settings.shadow_levels == 4);
    JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(env.renderer->stats().shadow_views == 4);
    const std::vector<rn::ShadowView>& views = env.renderer->shadow_views();
    JAGE_CHECK(views.size() == 4);
    const std::uint32_t atlas = env.renderer->stats().shadow_atlas;
    std::printf("    4 cascades of 1024 in an atlas of %u\n", atlas);
    JAGE_CHECK(atlas == 2048);
    for (const rn::ShadowView& v : views) JAGE_CHECK(v.size == 1024 && v.x + v.size <= atlas && v.y + v.size <= atlas);
    std::vector<float> texels;
    std::uint32_t size = 0;
    JAGE_CHECK(env.renderer->read_shadow_atlas(texels, size) && size == 2048);
    // a spot light takes a tile of the local lights' atlas: the cascades' atlas keeps its side
    const jage::ecs::Entity spot = env.add_light(rn::LightKind::Spot, {2, 3, 0});
    JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(env.renderer->stats().shadow_views == 5 && env.renderer->stats().shadow_atlas == 2048 && env.renderer->stats().local_shadow_atlas >= 256);
    env.world.destroy(spot);
    // a second sun's four cascades that 2048 cannot also hold: the atlas grows to the cap in the frame the light appears
    const jage::ecs::Entity sun = env.add_light(rn::LightKind::Directional, {0, 10, 0});
    JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(env.renderer->stats().shadow_views == 8 && env.renderer->stats().shadow_atlas == 4096);
    // and falls back once the frames since the light left are many enough, not at once
    env.world.destroy(sun);
    JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(env.renderer->stats().shadow_views == 4 && env.renderer->stats().shadow_atlas == 4096);
    for (std::uint32_t i = 0; i < rn::kShadowAtlasShrinkFrames; ++i) JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(env.renderer->stats().shadow_atlas == 2048);
    // a lower tier's cap is a cap: the atlas follows it down at once, the levels halve into half of it, the outermost first
    rn::RenderSettings low = settings;
    low.shadow_atlas = 1024;
    JAGE_CHECK(env.frame(low));
    JAGE_CHECK(env.renderer->stats().shadow_views == 4 && env.renderer->stats().shadow_atlas == 1024);
    std::uint32_t li = 0;
    for (const rn::ShadowView& v : env.renderer->shadow_views()) { JAGE_CHECK(v.size == (li == 0 ? 512u : 256u) && v.x + v.size <= 1024 && v.y + v.size <= 1024); ++li; }
}

// A room the sun's first two levels hold (its far end between 8 and 16 m): both levels at atlas/2 when the level resolution asks for that or more.
JAGE_TEST(memory, a_room_of_two_shadow_levels_gives_each_half_the_atlas_side_at_either_cap) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    env.add_far_cube(12);
    for (const bool larger : {false, true})
        for (const std::uint32_t cap : {4096u, 2048u}) {
            rn::RenderSettings s = small_settings();
            s.shadow_level_resolution = larger ? cap : cap / 2;
            s.shadow_atlas = cap;
            JAGE_CHECK(env.frame(s));
            std::uint32_t levels = 0;
            for (const rn::ShadowView& v : env.renderer->shadow_views()) if (v.kind == 0) { ++levels; JAGE_CHECK(v.size == cap / 2); }
            std::printf("    cap %u, level resolution %u: %u levels of %u in an atlas of %u\n", cap, s.shadow_level_resolution, levels, cap / 2, env.renderer->stats().shadow_atlas);
            JAGE_CHECK(levels == 2 && env.renderer->stats().shadow_atlas == cap);
        }
}

// The shadow tier floors (manual 15, "Tier floors"): the sun keeps two levels of 512 texels; local faces up to the low cap; a local atlas of 0 folds spot and point lights.
JAGE_TEST(memory, the_sun_floor_keeps_two_levels_and_a_local_atlas_of_0_folds) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    env.add_far_cube();
    (void)env.add_light(rn::LightKind::Point, {2, 2, 0});
    (void)env.add_light(rn::LightKind::Spot, {-2, 3, 0});
    rn::RenderSettings s = small_settings();
    s.shadow_filter = 3;
    s.sun_shadows = rn::SunShadows::Floor;
    s.local_shadow_resolution = 256;
    JAGE_CHECK(env.frame(s));
    std::uint32_t suns = 0, locals = 0;
    for (const rn::ShadowView& v : env.renderer->shadow_views()) {
        if (v.kind == 0) { ++suns; JAGE_CHECK(v.size == rn::kSunShadowFloorTexels && v.filter <= 1); }
        else { ++locals; JAGE_CHECK(std::has_single_bit(v.size) && v.size >= 64 && v.size <= 256); }
    }
    std::printf("    floor: %u sun views of %u, %u local views of at most 256\n", suns, rn::kSunShadowFloorTexels, locals);
    JAGE_CHECK(suns == rn::kSunShadowFloorLevels && locals == 7 && env.renderer->stats().lights_folded == 0);
    s.local_shadow_atlas = 0;
    JAGE_CHECK(env.frame(s));
    JAGE_CHECK(env.renderer->stats().shadow_views == 2 && env.renderer->stats().lights_folded == 2 && env.renderer->stats().cluster_fold);
    s.light_fold = false;
    JAGE_CHECK(env.frame(s));
    JAGE_CHECK(env.renderer->stats().shadow_views == 2 && env.renderer->stats().lights_folded == 0 && !env.renderer->stats().cluster_fold);
    s.sun_shadows = rn::SunShadows::Levels;
    s.local_shadow_atlas = 2048;
    s.local_shadow_resolution = 1024;
    JAGE_CHECK(env.frame(s));
    JAGE_CHECK(env.renderer->stats().shadow_views == 4 + 7);
    // cascades at a quarter of the atlas; spot and point faces a power of two by their size on screen, up to local_shadow_resolution
    for (const rn::ShadowView& v : env.renderer->shadow_views())
        JAGE_CHECK(v.kind == 0 ? v.size == s.shadow_atlas / 4 && v.filter == 3 : std::has_single_bit(v.size) && v.size >= 64 && v.size <= s.local_shadow_resolution);
}

// A frame with the sun alone has nothing for the light culling to decide: every cluster holds the sun. The compute encoder opens with a local light or a probe.
JAGE_TEST(memory, a_frame_without_a_local_light_or_probe_opens_no_compute_encoder) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    const rn::RenderSettings settings = small_settings();
    JAGE_CHECK(env.frame(settings) && env.frame(settings));  // the first frames bake the environment
    JAGE_CHECK(env.frame(settings));
    const jage::rhi::FrameStats sun_only = env.device->frame_stats();
    std::printf("    sun only: %u render, %u compute, %u blit encoders\n", sun_only.render_encoders, sun_only.compute_encoders, sun_only.blit_encoders);
    JAGE_CHECK(sun_only.compute_encoders == 0 && !env.renderer->stats().cluster_cull && !env.renderer->stats().cluster_cpu);
    // the lists the culling would write: the sun, once, in every cluster
    std::vector<std::uint32_t> clusters;
    JAGE_CHECK(env.renderer->read_clusters(clusters));
    const std::size_t per = rn::kClusterStride, total = clusters.size() / per;
    std::size_t sun_everywhere = 0;
    for (std::size_t c = 0; c < total; ++c) if (clusters[c * per] == 1 && clusters[c * per + 1] == 0) ++sun_everywhere;
    JAGE_CHECK(total == 16 * 9 * 24 && sun_everywhere == total);
    JAGE_CHECK(env.renderer->stats().lights == 1);
    // a point light reaches some clusters only: the culling runs, one compute encoder, or the job system's lists and none where compute writes no buffer
    const bool cpu_lists = !(env.device->capabilities().compute && env.device->capabilities().compute_buffers);
    const jage::ecs::Entity lamp = env.add_light(rn::LightKind::Point, {0, 2, 0});
    JAGE_CHECK(env.frame(settings));
    const jage::rhi::FrameStats with_lamp = env.device->frame_stats();
    std::printf("    with a lamp: %u compute encoders, lists from the %s\n", with_lamp.compute_encoders, cpu_lists ? "job system" : "cull pass");
    JAGE_CHECK(with_lamp.compute_encoders == (cpu_lists ? 0u : 1u) && env.renderer->stats().cluster_cull == !cpu_lists && env.renderer->stats().cluster_cpu == cpu_lists);
    JAGE_CHECK(env.renderer->read_clusters(clusters));
    std::size_t with_light = 0;
    for (std::size_t c = 0; c < total; ++c) if (clusters[c * per] == 2) ++with_light;
    JAGE_CHECK(with_light > 0 && with_light < total);
    // and the sun alone again: no encoder
    env.world.destroy(lamp);
    JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(env.device->frame_stats().compute_encoders == 0 && !env.renderer->stats().cluster_cull && !env.renderer->stats().cluster_cpu);
}

// Velocity and linear depth are written beside the colour for the passes that read them (motion blur, depth of field, soft particles, decals, features): a frame
// without such a pass owns neither, MSAA targets and resolves.
JAGE_TEST(memory, a_frame_without_a_reader_has_no_velocity_or_linear_depth_target) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    const rn::RenderSettings settings = small_settings();
    JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(!env.renderer->stats().motion_depth);
    // a volume with motion blur reads the velocity
    env.world.get<rn::Camera>(env.camera)->post_processing = true;
    rn::VolumeProfile prof;
    prof.settings.motion_blur.intensity = {1, true};
    prof.settings.motion_blur.quality = {rn::MotionBlurQuality::Low, true};
    env.renderer->volumes().bind_profile(9, prof);
    const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const jage::ecs::Entity volume = env.world.create(vt);
    env.world.get<rn::Volume>(volume)->profile.id = 9;
    JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(env.renderer->stats().motion_depth);
    env.world.destroy(volume);
    JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(!env.renderer->stats().motion_depth);
}

// A one-sample frame that writes velocity holds the four-channel motion target, 4 bytes a pixel over the two-channel one; a multisampled one keeps two channels.
JAGE_TEST(memory, a_one_sample_motion_blur_frame_has_its_four_bytes) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    rn::RenderSettings settings = small_settings();
    settings.msaa = 1;
    settings.forward_targets = rn::ForwardTargets::Motion;
    env.world.get<rn::Camera>(env.camera)->msaa = 4;
    const auto named = [&](std::string_view name) {
        std::uint64_t bytes = 0;
        for (const jage::rhi::MemoryUse& u : env.device->memory_by_name()) if (u.name == name) bytes = u.bytes;
        return bytes;
    };
    // what the device holds for a target of a format and sample count at the frame's size
    const auto measure = [&](jage::rhi::Format format, std::uint32_t samples, const char* name) {
        jage::rhi::TextureDesc td;
        td.width = settings.width; td.height = settings.height; td.samples = samples; td.format = format;
        td.usage = samples > 1 ? jage::rhi::TextureUsage::RenderTarget : jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::Sampled;
        td.name = name;
        const jage::rhi::TextureHandle h = env.device->create_texture(td);
        const std::uint64_t bytes = named(name);
        env.device->destroy(h);
        env.device->wait_idle();
        return bytes;
    };
    const std::uint64_t wide = measure(jage::rhi::Format::RGBA16Float, 1, "cost-motion-wide"), narrow = measure(jage::rhi::Format::RG16Float, 1, "cost-motion-narrow");
    JAGE_CHECK(env.frame(settings));
    JAGE_CHECK(env.renderer->stats().velocity);
    const std::uint64_t one = named("scene-velocity-msaa");
    const double pixels = static_cast<double>(settings.width) * static_cast<double>(settings.height);
    // the four-sample target beside the one-sample one, which the frame before left under the same name
    std::uint64_t four = 0, narrow_four = 0;
    if (jage::rhi::supported_samples(env.device->capabilities(), 4) == 4) {
        narrow_four = measure(jage::rhi::Format::RG16Float, 4, "cost-motion-narrow-4x");
        settings.msaa = 4;
        JAGE_CHECK(env.frame(settings));
        const std::uint64_t both = named("scene-velocity-msaa");
        four = both > narrow_four ? both - one : both;
    }
    std::printf("    %ux%u: the motion target holds %llu bytes at one sample (%.2f a pixel; an RG16Float target %llu, %.2f a pixel less), %llu at four samples (an RG16Float target of four samples %llu)\n",
                settings.width, settings.height, static_cast<unsigned long long>(one), static_cast<double>(one) / pixels, static_cast<unsigned long long>(narrow),
                static_cast<double>(one - std::min(one, narrow)) / pixels, static_cast<unsigned long long>(four), static_cast<unsigned long long>(narrow_four));
    JAGE_CHECK(rn::Renderer::motion_format(1) == jage::rhi::Format::RGBA16Float && rn::Renderer::motion_format(4) == jage::rhi::Format::RG16Float);
    JAGE_CHECK(one != 0 && one == wide && one > narrow && static_cast<double>(one) >= pixels * 8.0);
    JAGE_CHECK(four == narrow_four);
}

// Bug: the forward fragments wrote velocity and depth into a pass with the colour target alone, which the Khronos layer of the Pixel 8a
// reported; on the Vulkan device under the layer the test scene draws on the colour target alone and the harness counts no message.
JAGE_TEST(memory, the_test_scene_draws_on_the_colour_target_alone_without_a_validation_message) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    if (env.device->capabilities().backend != jage::rhi::Backend::Vulkan) { std::printf("    not the Vulkan device: skipped\n"); return; }
    jage::ecs::World world;
    rn::TestScene ts;
    std::string error;
    JAGE_CHECK(rn::build_test_scene(*env.renderer, world, ts, error));
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(env.renderer->render_to_image(world, rn::test_scene_settings(), pixels, error) && error.empty());
    JAGE_CHECK(!env.renderer->stats().motion_depth && !pixels.empty());
    std::printf("    the test scene on %s with one colour target\n", env.device->capabilities().device_name.c_str());
}

namespace {
// The pipelines a frame made, by name.
std::vector<std::string> made_pipelines() {
    std::vector<std::string> out;
    for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) if (o.kind == "pipeline" || o.kind == "compute pipeline") out.push_back(o.name);
    return out;
}

// A census that makes none of the pipelines it lists: a software device keeps the machine code of each, over 24 GB for a whole list on two devices.
rn::ShaderCensus listed_alone() {
    rn::ShaderCensus census;
    census.list_only = true;
    return census;
}

// The list as a build packs it, and what a built game tells its renderer of it: a frame draws the forms of the list alone.
std::vector<std::uint8_t> list_of_build(const rn::Renderer& census) { return jage::rhi::pipeline_list_with_features(jage::rhi::recorded_pipelines(), census.census_listed_features()); }
void take_forms(rn::Renderer& renderer, std::span<const std::uint8_t> list) {
    std::vector<std::string> features;
    if (jage::rhi::pipeline_list_features(list, features)) renderer.set_listed_forms(features);
}

// A native device that names each pipeline it makes and a census's list lacks: those a start that made the list ahead would still make in play.
class ListedDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    ListedDevice(std::unique_ptr<jage::rhi::Device> native, jage::rhi::Capabilities caps, std::vector<std::uint8_t> list)
        : ForwardingDevice(std::move(native), "listed"), caps_(std::move(caps)), list_(std::move(list)) {}
    static std::unique_ptr<ListedDevice> create(std::string_view name, std::vector<std::uint8_t> list) {
        std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device(name, true);
        if (native == nullptr) return nullptr;
        jage::rhi::Capabilities caps = native->capabilities();
        return std::make_unique<ListedDevice>(std::move(native), std::move(caps), std::move(list));
    }
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& d) override {
        return look(d.name, [&] { return ForwardingDevice::create_graphics_pipeline(d); });
    }
    jage::rhi::PipelineHandle create_compute_pipeline(const jage::rhi::ComputePipelineDesc& d) override {
        return look(d.name, [&] { return ForwardingDevice::create_compute_pipeline(d); });
    }
    // The names since the last call.
    std::vector<std::string> unlisted() {
        const std::lock_guard lock(mutex_);
        return std::exchange(unlisted_, {});
    }

private:
    template <class Make>
    jage::rhi::PipelineHandle look(std::string_view name, const Make& make) {
        const std::lock_guard lock(mutex_);
        jage::rhi::record_pipelines(true);
        const jage::rhi::PipelineHandle made = make();
        const std::vector<std::uint8_t> record = jage::rhi::recorded_pipelines();
        jage::rhi::record_pipelines(false);
        if (jage::rhi::pipeline_list_size(jage::rhi::subtract_pipeline_lists(record, list_)) != 0) unlisted_.emplace_back(name);
        return made;
    }
    jage::rhi::Capabilities caps_;
    std::vector<std::uint8_t> list_;
    std::mutex mutex_;
    std::vector<std::string> unlisted_;
};
}  // namespace

// A depth reader gets the linear depth alone (no velocity target), the split draws the sky with the transparents or, writing velocity, at the end of the opaques, and no form changes a pixel.
JAGE_TEST(memory, a_depth_reader_gets_the_linear_depth_alone_and_the_forward_forms_draw_the_same_picture) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    jage::ecs::World world;
    rn::TestScene ts;
    std::string error;
    JAGE_CHECK(rn::build_test_scene(*env.renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> plain, form;
    JAGE_CHECK(env.renderer->render_to_image(world, settings, plain, error) && error.empty());
    const rn::RenderStats& st = env.renderer->stats();
    JAGE_CHECK(!st.motion_depth && !st.velocity && !st.forward_split && st.forward_passes == 1 && st.skybox);
    settings.forward_split = rn::ForwardSplit::Always;
    JAGE_CHECK(env.renderer->render_to_image(world, settings, form, error) && error.empty());
    JAGE_CHECK(st.forward_split && !st.sky_with_opaques && st.forward_passes == 2 && form == plain);
    settings.forward_targets = rn::ForwardTargets::Motion;
    JAGE_CHECK(env.renderer->render_to_image(world, settings, form, error) && error.empty());
    JAGE_CHECK(st.velocity);
    JAGE_CHECK(st.sky_with_opaques && st.forward_passes == 2);
    JAGE_CHECK(form == plain);
    settings = rn::test_scene_settings();
    settings.forward_targets = rn::ForwardTargets::Motion;
    JAGE_CHECK(env.renderer->render_to_image(world, settings, form, error) && error.empty());
    JAGE_CHECK(st.velocity && !st.forward_split && form == plain);
    auto reader = std::make_unique<DepthReader>(*env.device);
    DepthReader* r = reader.get();
    env.renderer->add_feature(std::move(reader));
    // the split's sky is the colour form an earlier frame made: the frame makes no sky pipeline
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    JAGE_CHECK(env.renderer->render_to_image(world, rn::test_scene_settings(), form, error) && error.empty());
    const std::vector<std::string> made = made_pipelines();
    jage::rhi::note_objects(false);
    JAGE_CHECK(std::count(made.begin(), made.end(), "renderer-skybox") == 0);
    JAGE_CHECK(r->saw_depth && !r->saw_velocity && st.motion_depth && !st.velocity && st.forward_split && st.forward_passes == 2 && form == plain);
    // the depth form resolves the linear depth the velocity form does: the cube nearer than the sky's far plane
    const std::vector<float> depth = r->depth();
    settings = rn::test_scene_settings();
    settings.forward_targets = rn::ForwardTargets::Motion;
    JAGE_CHECK(env.renderer->render_to_image(world, settings, form, error) && error.empty());
    JAGE_CHECK(r->saw_velocity && form == plain);
    JAGE_CHECK(!st.sky_with_opaques && st.forward_passes == 3);
    const std::vector<float> motion = r->depth();
    JAGE_CHECK(!depth.empty() && depth == motion);
    const auto [nearest, farthest] = std::minmax_element(depth.begin(), depth.end());
    JAGE_CHECK(!depth.empty() && *nearest > 0.0f && *nearest < *farthest);
    if (!depth.empty()) std::printf("    linear depth %.3f to %.3f\n", static_cast<double>(*nearest), static_cast<double>(*farthest));
    JAGE_CHECK(env.renderer->remove_feature("depth reader"));
    // the depth form by the switch: one pass, the depth alone
    settings.forward_targets = rn::ForwardTargets::Depth;
    JAGE_CHECK(env.renderer->render_to_image(world, settings, form, error) && error.empty());
    JAGE_CHECK(st.motion_depth && !st.velocity && !st.forward_split && st.forward_passes == 1 && form == plain);
}

namespace {
// Kept draws come after the frame's own, and a software device reads a border pixel at what the depth test leaves of it (manual 07, "Centroid inputs").
bool same_picture(const jage::rhi::Device& device, const std::vector<std::uint8_t>& frame, const std::vector<std::uint8_t>& before, std::uint32_t samples) {
    if (samples < 2 || !device.capabilities().software) return frame == before;
    if (frame == before) return true;
    const auto differ = jage::rhi::compare_reference(frame, before, 0), over = jage::rhi::compare_reference(frame, before, 48);
    std::printf("    %s is a software device: a border pixel follows the order of the draws there. %llu of %zu values differ (%zu allowed), %llu by more than 48 steps (0 allowed)\n",
                device.capabilities().device_name.c_str(), static_cast<unsigned long long>(differ), before.size(), before.size() / 1000, static_cast<unsigned long long>(over));
    return over == 0 && differ <= before.size() / 1000;
}
}  // namespace

// A frame whose targets change (the first water, a depth reader, motion blur, and back) keeps every draw, the sky among them, in the form it has until
// the worker made the new one. The worker is let through one job a frame, so each step between the two forms is a frame.
JAGE_TEST(memory, the_scene_stays_while_its_form_for_other_targets_is_made) {
    using T = rn::ForwardTargets;
    using S = rn::ForwardSplit;
    struct Change { const char* name; T from, to; S from_split, to_split; std::uint32_t msaa; bool late = false; };
    for (const Change& c : {Change{"motion to a split with depth beside a late opaque", T::Motion, T::Depth, S::Auto, S::Always, 4, true}, Change{"colour to a split with depth", T::Auto, T::Depth, S::Auto, S::Always, 4}, Change{"depth to motion in a split", T::Depth, T::Motion, S::Always, S::Always, 1},
                            Change{"motion to a split with depth", T::Motion, T::Depth, S::Auto, S::Always, 1}, Change{"motion to colour", T::Motion, T::Auto, S::Auto, S::Auto, 4},
                            Change{"depth to a split colour", T::Depth, T::Auto, S::Auto, S::Always, 1}}) {
        Env env;
        if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
        jage::ecs::World world;
        rn::TestScene ts;
        std::string error;
        JAGE_CHECK(rn::build_test_scene(*env.renderer, world, ts, error));
        if (c.late) {
            rn::MaterialAsset late;
            late.shader = "Lit";
            late.queue = 2990;
            std::vector<std::string> issues;
            env.renderer->bind_material(0x99, rn::add_material_asset(env.renderer->materials(), env.renderer->textures(), "late-opaque", late, {}, issues));
            world.get<rn::MeshRenderer>(ts.entities.front())->material.id = 0x99;
            world.advance_tick();
        }
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.msaa = c.msaa;
        settings.forward_targets = c.from;
        settings.forward_split = c.from_split;
        std::vector<std::uint8_t> plain, px;
        for (int k = 0; k < 3; ++k) JAGE_CHECK(env.renderer->render_to_image(world, settings, plain, error) && error.empty());
        env.renderer->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        settings.forward_targets = c.to;
        settings.forward_split = c.to_split;
        const rn::RenderStats& st = env.renderer->stats();
        int frames = 0, changed = 0, kept = 0;
        std::uint32_t dropped = 0;
        for (bool more = true; more; ++frames) {
            JAGE_CHECK(env.renderer->render_to_image(world, settings, px, error) && error.empty());
            changed += same_picture(*env.device, px, plain, c.msaa) ? 0 : 1;
            kept += st.kept_forms > 0 ? 1 : 0;
            dropped += st.dropped_loads;
            more = env.renderer->step_threaded_pipelines();
        }
        JAGE_CHECK(dropped == 0 && env.device->gpu_errors() == 0u);
        std::printf("    %s: %d frames, %d of them with draws in the form before, %d with another picture\n", c.name, frames, kept, changed);
        JAGE_CHECK(kept > 0 && changed == 0 && st.kept_forms == 0);
        JAGE_CHECK(st.motion_depth == (c.to != T::Auto) && st.velocity == (c.to == T::Motion) && st.forward_split == (c.to_split == S::Always));
        env.renderer->set_threaded_pipelines(false);
    }
}

// Bug: the sky's own pass, between a reader and a glass still in the motion form, dropped the samples of the velocity that the glass's pass loads.
JAGE_TEST(memory, a_kept_glass_loads_no_target_the_skys_pass_dropped) {
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    jage::ecs::World world;
    rn::TestScene ts;
    std::string error;
    JAGE_CHECK(rn::build_test_scene(*env.renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 4;
    settings.forward_targets = rn::ForwardTargets::Motion;
    std::vector<std::uint8_t> plain, px;
    for (int k = 0; k < 3; ++k) JAGE_CHECK(env.renderer->render_to_image(world, settings, plain, error) && error.empty());
    env.renderer->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    env.renderer->add_feature(std::make_unique<DepthReader>(*env.device));
    settings.forward_targets = rn::ForwardTargets::Depth;
    settings.forward_split = rn::ForwardSplit::Always;
    int frames = 0, changed = 0, kept = 0;
    std::uint32_t dropped = 0;
    for (bool more = true; more; more = env.renderer->step_threaded_pipelines(), ++frames) {
        JAGE_CHECK(env.renderer->render_to_image(world, settings, px, error) && error.empty());
        changed += same_picture(*env.device, px, plain, settings.msaa) ? 0 : 1;
        kept += env.renderer->stats().kept_forms > 0 ? 1 : 0;
        dropped += env.renderer->stats().dropped_loads;
    }
    std::printf("    %d frames, %d with kept forms, %d with another picture, %u loads of dropped targets\n", frames, kept, changed, dropped);
    JAGE_CHECK(kept > 0 && changed == 0 && dropped == 0 && env.device->gpu_errors() == 0u);
    env.renderer->set_threaded_pipelines(false);
    JAGE_CHECK(env.renderer->remove_feature("depth reader"));
}

namespace {
// Counts Error diagnostics reporting a pass key outside shadow_caster_keys or material_pass_keys.
struct ShadowKeyErrors {
    int count = 0;
    jage::core::DiagnosticSink previous = nullptr;
    void* previous_user = nullptr;
    ShadowKeyErrors() {
        previous = jage::core::diagnostic_sink(&previous_user);
        jage::core::set_diagnostic_sink(&ShadowKeyErrors::sink, this);
    }
    ~ShadowKeyErrors() { jage::core::set_diagnostic_sink(previous, previous_user); }
    ShadowKeyErrors(const ShadowKeyErrors&) = delete;
    ShadowKeyErrors& operator=(const ShadowKeyErrors&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto* self = static_cast<ShadowKeyErrors*>(user);
        if (d.severity == jage::core::Severity::Error &&
            (d.message.find("shadow pass key not in shadow_caster_keys") != std::string_view::npos ||
             d.message.find("pass key not in material_pass_keys") != std::string_view::npos)) ++self->count;
        if (self->previous != nullptr) self->previous(d, self->previous_user);
    }
};

// The renderer's test scene drawn until the worker has nothing to do, one job a frame.
struct HeldScene {
    Env env;
    jage::ecs::World world;
    rn::TestScene ts;
    std::vector<std::uint8_t> before;
    bool start(const rn::RenderSettings& from) {
        if (!env.ok()) return false;
        std::string error;
        bool ok = rn::build_test_scene(*env.renderer, world, ts, error);
        for (int k = 0; k < 3; ++k) ok = env.renderer->render_to_image(world, from, before, error) && ok;
        env.renderer->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        env.renderer->set_settings_wait(std::int64_t{600} * 1'000'000'000);  // a busy machine compiles longer than a change waits in play
        return ok && error.empty();
    }
    jage::ecs::Entity add_cutout() {
        rn::Renderer& r = *env.renderer;
        rn::MaterialAsset cut;
        cut.shader = "Lit";
        cut.surface.alpha_clip = true;
        cut.surface.base_color = {0.9f, 0.2f, 0.1f, 1.0f};
        std::vector<std::string> issues;
        r.bind_material(0x4598, rn::add_material_asset(r.materials(), r.textures(), "group-cut", cut, {}, issues));
        const auto e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<rn::MeshRenderer>(e)->mesh = world.get_read<rn::MeshRenderer>(ts.entities.front())->mesh;
        world.get<rn::MeshRenderer>(e)->material.id = 0x4598;
        world.get<jage::scene::Transform>(e)->position.y = 1.0f;
        return e;
    }
};
// Frames that show neither picture, and those that show the first again after the second.
struct Shown {
    int frames = 0, other = 0, back = 0, first = 0;
    void add(const std::vector<std::uint8_t>& px, const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
        ++frames;
        if (px == a) { ++first; back += first != frames ? 1 : 0; }
        else if (px != b) ++other;
    }
};
}  // namespace

// A prefab's group whose assets are bound stays out of the picture until every draw of it has its pipelines, then appears whole.
JAGE_TEST(memory, a_bound_group_appears_whole_once_its_pipelines_are_made) {
    for (const bool stand_ins : {false, true}) {
        HeldScene held;
        if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
        rn::Renderer& r = *held.env.renderer;
        const rn::RenderSettings s = rn::test_scene_settings();
        const bool started = held.start(s);
        JAGE_CHECK(started);
        if (!started) return;
        const bool coverage = r.stats().coverage_draws > 0;
        const auto e = held.add_cutout();
        std::string error;
        constexpr std::uint64_t kGroup = 0x77;
        r.hold_entity_group(held.world.id(), e.id(), kGroup);
        held.world.advance_tick();
        r.set_stand_in_surfaces(stand_ins);
        std::vector<std::uint8_t> px, last;
        JAGE_CHECK(r.render_to_image(held.world, s, px, error) && px == held.before && r.is_group_held(kGroup));
        r.bound_entity_group(kGroup);
        const auto before = r.threaded_jobs_asked();
        std::uint64_t first = 0;
        int hidden = 0, early = 0, missing = 0, other = 0, shown = 0;
        for (bool more = true; more || shown < 2; more = r.step_threaded_pipelines()) {
            const bool was_held = r.is_group_held(kGroup);
            const bool drew = r.render_to_image(held.world, s, px, error) && hidden + shown < 200;
            JAGE_CHECK(drew);
            if (!drew) break;
            if (hidden == 0) first = r.threaded_jobs_asked() - before;
            if (was_held) { ++hidden; early += px == held.before ? 0 : 1; continue; }
            ++shown;
            missing += px == held.before ? 1 : 0;
            other += !last.empty() && px != last ? 1 : 0;
            last = px;
        }
        std::printf("    %s: %d frames without the group, %d with it, %d early, %d missing, %d changed once more\n", stand_ins ? "with stand-ins" : "without", hidden, shown, early, missing, other);
        JAGE_CHECK(hidden > 1 && shown >= 2 && early == 0 && missing == 0);
        std::printf("    %llu jobs asked together, %llu frame waits\n", static_cast<unsigned long long>(first), static_cast<unsigned long long>(r.threaded_waits()));
        JAGE_CHECK(stand_ins || !coverage || (first >= 3 && hidden <= 4));
        JAGE_CHECK(r.threaded_waits() == 0);
        JAGE_CHECK(held.env.device->gpu_errors() == 0u);
        JAGE_CHECK(stand_ins || other == 0);
        r.set_threaded_pipelines(false);
    }
}

JAGE_TEST(memory, a_single_cutout_arrives_with_its_coverage) {
    HeldScene held;
    if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
    const auto s = rn::test_scene_settings();
    const bool started = held.start(s);
    JAGE_CHECK(started);
    if (!started) return;
    auto& r = *held.env.renderer;
    const auto coverage = r.stats().coverage_draws;
    const auto e = held.add_cutout();
    held.world.get<rn::MeshRenderer>(e)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    held.world.advance_tick();
    std::string error;
    std::vector<std::uint8_t> px, first;
    int hidden = 0, shown = 0, changed = 0;
    do {
        JAGE_CHECK(r.render_to_image(held.world, s, px, error));
        if (first.empty() && px == held.before) {
            ++hidden;
            JAGE_CHECK(r.material_programs(0x4598) == rn::MaterialPrograms::Making);
            continue;
        }
        JAGE_CHECK(r.material_programs(0x4598) == rn::MaterialPrograms::Made);
        if (first.empty()) first = px;
        ++shown;
        changed += px != first ? 1 : 0;
        if (coverage != 0) JAGE_CHECK(r.stats().coverage_draws > coverage);
    } while (r.step_threaded_pipelines());
    std::printf("    single cutout: %d hidden, %d shown, %d changed once more\n", hidden, shown, changed);
    JAGE_CHECK(hidden > 0 && shown > 0 && changed == 0 && r.threaded_waits() == 0);
    r.set_threaded_pipelines(false);
}

JAGE_TEST(memory, a_replacement_solid_is_ready_for_both_draws_at_the_handover) {
    HeldScene held;
    if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
    const auto s = rn::test_scene_settings();
    const bool started = held.start(s);
    JAGE_CHECK(started);
    if (!started) return;
    auto& r = *held.env.renderer;
    const bool solids = r.stats().solid_depth_draws != 0;
    rn::MaterialAsset next;
    next.shader = "Lit";
    next.surface.cull = rn::RenderFace::Both;
    next.surface.emission_color = {0.1f, 0.3f, 0.1f, 1.0f};
    std::vector<std::string> issues;
    const auto material = rn::add_material_asset(r.materials(), r.textures(), "replacement", next, {}, issues);
    r.make_ahead(material, held.ts.materials[8]);
    std::string error;
    std::vector<std::uint8_t> px;
    do {
        JAGE_CHECK(r.render_to_image(held.world, s, px, error) && px == held.before);
    } while (!r.made_ahead(material) && r.step_threaded_pipelines());
    JAGE_CHECK(r.made_ahead(material));
    r.end_ahead(material);
    r.bind_material(0x761, material);
    held.world.get<rn::MeshRenderer>(held.ts.entities.front())->material.id = 0x761;
    held.world.advance_tick();
    JAGE_CHECK(r.render_to_image(held.world, s, px, error) && px != held.before);
    const auto& draws = r.buckets();
    const auto it = std::ranges::find(draws, material, &rn::Bucket::material);
    const bool ready = it != draws.end() && !it->undrawn && (!solids || (it->depth_equal && it->solid_depth));
    std::printf("    replacement solid: depth path %d, ready on first draw %d\n", int(solids), int(ready));
    JAGE_CHECK(ready && r.threaded_waits() == 0);
    r.set_threaded_pipelines(false);
}

JAGE_TEST(memory, turning_on_equal_depth_keeps_the_whole_scene) {
    HeldScene held;
    if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
    auto s = rn::test_scene_settings();
    s.depth_equal = false;
    const bool started = held.start(s);
    JAGE_CHECK(started);
    if (!started) return;
    auto& r = *held.env.renderer;
    s.depth_equal = true;
    std::string error;
    std::vector<std::uint8_t> px;
    int partial = 0;
    std::uint32_t shown = 0;
    for (bool more = true; more || r.stats().held_settings; more = r.step_threaded_pipelines()) {
        JAGE_CHECK(r.render_to_image(held.world, s, px, error));
        const auto once = r.stats().solid_depth_draws + r.stats().coverage_draws;
        if (once == 0) JAGE_CHECK(px == held.before);
        else if (shown == 0) shown = once;
        if (shown != once) ++partial;
    }
    std::printf("    equal depth: %u draws together, %d partial frames\n", shown, partial);
    const auto& caps = held.env.device->capabilities();
    if (rn::prepass_depth_proven(caps.backend) && caps.binding != jage::rhi::BindingModel::TextureSlots && jage::rhi::supported_samples(caps, 4) == 4) JAGE_CHECK(shown > 0);
    JAGE_CHECK(partial == 0 && r.threaded_waits() == 0);
    r.set_threaded_pipelines(false);
}

// A game makes the forward programs of the samples its screen draws with, never those of both forms, and the prepass has one form (manual 07, "Centroid inputs").
JAGE_TEST(memory, a_frame_and_a_census_ask_the_forward_programs_of_their_own_samples_alone) {
    const jage::test::QuietDevices quiet;
    namespace sh = jage::shaders;
    struct Case { const char* name; std::uint32_t msaa; rn::AaMethod method; bool covered; bool mirror = false; };
    for (const Case& c : {Case{"one sample", 1, rn::AaMethod::None, false}, Case{"four samples", 4, rn::AaMethod::None, true}, Case{"the temporal method", 4, rn::AaMethod::Temporal, false},
                          Case{"four samples over a mirror", 4, rn::AaMethod::None, true, true}, Case{"the temporal method over a mirror", 4, rn::AaMethod::Temporal, false, true}}) {
        const jage::test::TempDir tmp("memory-forward-forms", false);
        JAGE_CHECK(jage::platform::create_directories(tmp.path()));
        for (const bool census : {false, true}) {
            if (census && (!c.covered || c.mirror)) continue;
            HeldScene held;
            if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
            rn::RenderSettings s = c.mirror ? rn::reflection_scene_settings() : rn::test_scene_settings();
            s.msaa = c.msaa;
            s.aa_method = c.method;
            std::string error;
            std::vector<std::uint8_t> px;
            const std::string log = jage::platform::join(tmp.path(), census ? "census.txt" : "frames.txt");
            if (c.mirror) {
                rn::ReflectionScene hall;
                JAGE_CHECK(rn::build_reflection_scene(*held.env.renderer, held.world, rn::ReflectionSceneKind::Hall, hall, error));
                s.width = 320; s.height = 180;
                s.reflections = rn::ReflectionsTier::Off;
                s.scene_clipmap = rn::SceneClipmapTier::Off;
                rn::place_floor_mirror(held.world, hall, s);
                held.world.get<rn::Camera>(hall.camera)->msaa = c.msaa;
            } else JAGE_CHECK(rn::build_test_scene(*held.env.renderer, held.world, held.ts, error));
            rn::ShaderCensus listed;
            listed.list_only = true;
            sh::set_request_log(log);
            if (census) JAGE_CHECK(held.env.renderer->census(s, listed) > 0);
            else for (int k = 0; k < 3; ++k) JAGE_CHECK(held.env.renderer->render_to_image(held.world, s, px, error) && error.empty());
            sh::set_request_log("");
            JAGE_CHECK(!c.mirror || held.env.renderer->stats().planar_probes == 1);
            std::string text;
            JAGE_CHECK(jage::platform::read_text(log, text));
            std::size_t forward[2] = {}, vertex[2] = {}, prepass[2] = {};
            for (std::size_t at = 0; at < text.size();) {
                const std::size_t end = std::min(text.find('\n', at), text.size());
                const std::string_view line = std::string_view(text).substr(at, end - at);
                const std::size_t form = line.find("JAGE_COVERED_INPUTS=1") != std::string_view::npos ? 1 : 0;
                forward[form] += line.find("\tfsLit<") != std::string_view::npos ? 1 : 0;
                vertex[form] += line.find("\tvsLit<") != std::string_view::npos ? 1 : 0;
                prepass[form] += line.find("\tfsLitDepthNormals<") != std::string_view::npos ? 1 : 0;
                at = end + 1;
            }
            std::printf("    %s, %s: %zu forward fragments of the centre and %zu of the covered part, %zu and %zu vertex stages, %zu and %zu of the prepass\n", c.name, census ? "census" : "frames", forward[0], forward[1], vertex[0], vertex[1], prepass[0], prepass[1]);
            JAGE_CHECK(forward[c.covered ? 1 : 0] > 0 && forward[c.covered ? 0 : 1] == 0 && prepass[1] == 0 && (c.mirror || vertex[1] == (c.covered ? vertex[0] : 0)));
        }
    }
}

// A frame without a scene clipmap and the build of a game that never has one ask Lit's forward fragments without the lookup, one with it asks the others alone (manual 15, "The form without a clipmap").
// Bug: a scene without dynamic GI in a game that has it elsewhere asked the form its build does not list, and its programs were not among those derived ahead.
JAGE_TEST(memory, a_frame_and_a_census_without_a_clipmap_ask_the_forward_programs_without_its_lookup) {
    const jage::test::QuietDevices quiet;
    namespace sh = jage::shaders;
    struct Case { const char* name; rn::SceneClipmapTier tier; bool dynamic_gi, without; };
    for (const Case& c : {Case{"no dynamic GI", rn::SceneClipmapTier::High, false, true}, Case{"the clipmap off", rn::SceneClipmapTier::Off, true, true}, Case{"dynamic GI", rn::SceneClipmapTier::High, true, false}}) {
        const jage::test::TempDir tmp("memory-clipmap-forms", false);
        JAGE_CHECK(jage::platform::create_directories(tmp.path()));
        std::vector<std::string> features;
        for (const char* by : {"frames", "build", "built game", "its scene without dynamic GI", "derived ahead"}) {
            const bool in_list = std::string_view(by) == "its scene without dynamic GI", ahead = std::string_view(by) == "derived ahead";
            const bool frames = std::string_view(by) == "frames" || in_list, built = std::string_view(by) == "built game";
            HeldScene held;
            if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
            if (!rn::scene_clipmap_capable(held.env.device->capabilities())) return;
            rn::RenderSettings s = rn::test_scene_settings();
            s.scene_clipmap = c.tier;
            s.dynamic_gi = frames && !in_list && c.dynamic_gi;
            std::string error, text;
            std::vector<std::uint8_t> px;
            JAGE_CHECK(rn::build_test_scene(*held.env.renderer, held.world, held.ts, error));
            const std::string log = jage::platform::join(tmp.path(), std::string(by) + ".txt");
            rn::ShaderCensus census;
            census.list_only = true;
            if (built) census.held_groups = features;
            else { census.content_known = true; census.content_components = {"Camera"}; census.dynamic_gi = c.dynamic_gi; }
            if (in_list) held.env.renderer->set_listed_forms(features);
            const ShadowKeyErrors unlisted;
            sh::set_request_log(log);
            if (ahead) JAGE_CHECK(rn::census_every_scene(*held.env.renderer, s, census) > 0);
            else if (!frames) JAGE_CHECK(held.env.renderer->census(s, census) > 0);
            else for (int k = 0; k < 3; ++k) JAGE_CHECK(held.env.renderer->render_to_image(held.world, s, px, error) && error.empty());
            sh::set_request_log("");
            if (std::string_view(by) == "build") features = held.env.renderer->census_listed_features();
            JAGE_CHECK(jage::platform::read_text(log, text));
            std::size_t forward[2] = {}, coverage[2] = {};
            for (std::size_t at = 0; at < text.size();) {
                const std::size_t end = std::min(text.find('\n', at), text.size());
                const std::string_view line = std::string_view(text).substr(at, end - at);
                at = end + 1;
                const std::size_t entry = line.find("\tfsLit<");
                if (entry == std::string_view::npos || (std::strtoul(std::string(line.substr(entry + 7, 12)).c_str(), nullptr, 10) & rn::kLitUnlit) != 0) continue;  // an unlit surface has one form
                auto& of = line.find("JAGE_FORWARD_COVERAGE=1") != std::string_view::npos ? coverage : forward;  // the clips alone, which light nothing, have one form
                ++of[line.find("JAGE_NO_CLIPMAP=1") != std::string_view::npos ? 1 : 0];
            }
            std::printf("    %s, %s: %zu forward fragments with the lookup and %zu without, %zu of the coverage, %d draws with a key the census lacks\n", c.name, by, forward[0], forward[1], coverage[0] + coverage[1], unlisted.count);
            const bool both = ahead && !c.without;
            JAGE_CHECK(forward[c.without ? 1 : 0] > 0 && (both ? forward[1] == forward[0] : forward[c.without ? 0 : 1] == 0) && coverage[1] == 0 && unlisted.count == 0);
        }
    }
}

// The switch of a scene's dynamic GI asks the other form of every forward program once: the frames until it is made draw every surface in the one they have, and none waits.
JAGE_TEST(memory, a_switch_of_dynamic_gi_keeps_every_draw_while_the_other_forms_are_made) {
    const jage::test::QuietDevices quiet;
    HeldScene held;
    if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
    if (!rn::scene_clipmap_capable(held.env.device->capabilities())) return;
    rn::Renderer& r = *held.env.renderer;
    const ShadowKeyErrors unlisted;
    rn::RenderSettings s = rn::test_scene_settings();
    s.scene_clipmap = rn::SceneClipmapTier::Low;
    JAGE_CHECK(held.start(s));
    const auto turned = [&](bool on) {
        return std::ranges::all_of(r.buckets(), [&](const rn::Bucket& b) { return (b.debug_group & rn::kNoClipmapStages) != 0 ? !on : on || (b.variant & rn::kLitUnlit) != 0; });
    };
    const std::uint32_t draws = r.stats().draws;
    JAGE_CHECK(draws > 0 && turned(false));
    std::string error;
    std::vector<std::uint8_t> px;
    for (int turn = 0; turn < 3; ++turn) {
        const bool on = turn != 1;
        s.dynamic_gi = on;
        std::uint32_t least = 0xFFFFFFFFu, stand_ins = 0;
        int frames = 0, former = 0;
        for (bool more = true; more && error.empty(); more = r.step_threaded_pipelines(), ++frames) {
            held.world.advance_tick();
            if (!r.render_to_image(held.world, s, px, error)) break;
            least = std::min(least, r.stats().draws);
            stand_ins = std::max(stand_ins, r.stats().stand_in_draws);
            former += turned(on) ? 0 : 1;
        }
        std::printf("    dynamic GI %s: %d frames, %d of them with draws in the former form, at least %u of %u draws, at most %u stand-ins\n", on ? "on" : "off", frames, former, least, draws, stand_ins);
        JAGE_CHECK(error.empty() && least == draws && stand_ins == 0 && turned(on));
        JAGE_CHECK(turn == 0 ? former > 0 : former == 0);  // both forms are there after the first switch
    }
    JAGE_CHECK(r.threaded_waits() == 0 && unlisted.count == 0);
    r.set_threaded_pipelines(false);
}

// The form without the lookup draws the picture of the one with it: the frames after a census that asked the lookup draw with it (one that only lists leaves them no pipeline).
JAGE_TEST(memory, a_frame_without_a_clipmap_draws_the_same_picture_with_and_without_the_lookup) {
    const jage::test::QuietDevices quiet;
    constexpr rn::SceneClipmapTier kTiers[] = {rn::SceneClipmapTier::High, rn::SceneClipmapTier::Off};
    std::vector<std::uint8_t> px[2][2];
    for (const bool lookup : {false, true}) {
        HeldScene held;
        if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
        if (!rn::scene_clipmap_capable(held.env.device->capabilities())) return;
        rn::Renderer& r = *held.env.renderer;
        rn::RenderSettings s = rn::test_scene_settings();
        std::string error;
        JAGE_CHECK(rn::build_test_scene(r, held.world, held.ts, error));
        rn::ShaderCensus census;
        census.content_known = true;
        census.content_components = {"Camera"};
        s.scene_clipmap = rn::SceneClipmapTier::High;  // the frames after the census draw with the lookup, also without a clipmap
        if (lookup) JAGE_CHECK(r.census(s, census) > 0);
        for (std::size_t t = 0; t < std::size(kTiers); ++t) {
            s.scene_clipmap = kTiers[t];
            for (int k = 0; k < 3; ++k) JAGE_CHECK(r.render_to_image(held.world, s, px[lookup ? 1 : 0][t], error) && error.empty());
            const bool bare = std::ranges::any_of(r.buckets(), [](const rn::Bucket& b) { return (b.debug_group & rn::kNoClipmapStages) != 0; });
            JAGE_CHECK(r.stats().draws > 0 && bare == !lookup);
        }
    }
    for (std::size_t t = 0; t < std::size(kTiers); ++t) {
        const std::vector<std::uint8_t>& with = px[1][t], &without = px[0][t];
        int most = 0;
        std::size_t apart = 0;
        JAGE_CHECK(with.size() == without.size() && !with.empty());
        for (std::size_t i = 0; i < std::min(with.size(), without.size()); ++i) if (const int d = std::abs(int{with[i]} - int{without[i]}); d != 0) { most = std::max(most, d); ++apart; }
        std::printf("    the clipmap at %s: %zu of %zu values differ, by %d of 255 at most\n", std::string(rn::scene_clipmap_tier_name(kTiers[t])).c_str(), apart, with.size(), most);
        JAGE_CHECK(most <= 1);
    }
}

namespace {
rn::StageGroup light_stages_of(const rn::Renderer& r) {
    rn::StageGroup all = 0;
    for (const rn::Bucket& b : r.buckets()) all = static_cast<rn::StageGroup>(all | (b.debug_group & (rn::kLightStages | rn::kNoPenumbraStages)));
    return all;
}
}  // namespace

// A light form leaves out what its world lacks: every byte of the picture is that of the form with every light effect, which a census that knows nothing of the content leaves the frames after it.
JAGE_TEST(memory, a_light_form_draws_the_picture_of_the_one_with_every_light_effect) {
    const jage::test::QuietDevices quiet;
    for (const auto& [sun, penumbra] : {std::pair{true, true}, std::pair{true, false}, std::pair{false, true}, std::pair{false, false}}) {
        std::vector<std::uint8_t> px[2];
        for (const bool every : {false, true}) {
            HeldScene held;
            if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
            rn::Renderer& r = *held.env.renderer;
            rn::RenderSettings s = rn::test_scene_settings();
            if (!penumbra) s.shadow_penumbra = rn::ShadowPenumbraTier::Off;
            std::string error;
            JAGE_CHECK(rn::build_test_scene(r, held.world, held.ts, error));
            rn::Light* const l = held.world.get<rn::Light>(held.ts.sun);
            JAGE_CHECK(l != nullptr);
            if (l == nullptr) return;
            l->shadows = sun;
            if (every) JAGE_CHECK(r.census(s, {}) > 0);
            for (int k = 0; k < 3; ++k) JAGE_CHECK(r.render_to_image(held.world, s, px[every ? 1 : 0], error) && error.empty());
            const rn::StageGroup asked = static_cast<rn::StageGroup>((sun ? rn::kPlainLightStages : rn::kLightStages) | (penumbra ? 0 : rn::kNoPenumbraStages));
            JAGE_CHECK(r.stats().draws > 0 && light_stages_of(r) == (every ? 0 : asked));
        }
        std::size_t apart = 0;
        JAGE_CHECK(px[0].size() == px[1].size() && !px[0].empty());
        for (std::size_t i = 0; i < std::min(px[0].size(), px[1].size()); ++i) apart += px[0][i] != px[1][i] ? 1 : 0;
        std::printf("    the sun %s a shadow, %s penumbra: %zu of %zu values differ\n", sun ? "throws" : "throws no", penumbra ? "with" : "without", apart, px[0].size());
        JAGE_CHECK(apart == 0);
    }
}

// A light effect that appears in a running game asks the fuller form: the frames until it is made draw every surface in the one they have, and none waits.
JAGE_TEST(memory, a_light_effect_that_appears_keeps_every_draw_while_its_form_is_made) {
    const jage::test::QuietDevices quiet;
    HeldScene held;
    if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
    rn::Renderer& r = *held.env.renderer;
    const ShadowKeyErrors unlisted;
    const rn::RenderSettings s = rn::test_scene_settings();
    JAGE_CHECK(held.start(s));
    rn::Light* const l = held.world.get<rn::Light>(held.ts.sun);
    JAGE_CHECK(l != nullptr);
    if (l == nullptr) return;
    const std::uint32_t draws = r.stats().draws;
    std::string error;
    std::vector<std::uint8_t> px;
    for (int turn = 0; turn < 3; ++turn) {
        l->shadows = turn == 1;
        const rn::StageGroup asked = turn == 1 ? rn::kPlainLightStages : rn::kLightStages;
        const auto turned = [&] { return (light_stages_of(r) & rn::kLightStages) == asked; };
        std::uint32_t least = 0xFFFFFFFFu, stand_ins = 0;
        int frames = 0, former = 0;
        for (bool more = true; more && error.empty(); more = r.step_threaded_pipelines(), ++frames) {
            held.world.advance_tick();
            if (!r.render_to_image(held.world, s, px, error)) break;
            least = std::min(least, r.stats().draws);
            stand_ins = std::max(stand_ins, r.stats().stand_in_draws);
            former += turned() ? 0 : 1;
        }
        std::printf("    the sun's shadow %s: %d frames, %d of them with draws in the former form, at least %u of %u draws, at most %u stand-ins\n", turn == 1 ? "on" : "off", frames, former, least, draws, stand_ins);
        JAGE_CHECK(error.empty() && least == draws && stand_ins == 0 && turned());
        JAGE_CHECK(turn == 0 ? former > 0 : former == 0);  // both forms are there after the first switch
    }
    JAGE_CHECK(r.threaded_waits() == 0 && unlisted.count == 0);
    r.set_threaded_pipelines(false);
}

// A build holds the leanest light form its content reaches, a second one only where that has no sun's shadow either, and its frames ask nothing else.
JAGE_TEST(memory, a_census_lists_the_light_forms_its_content_reaches) {
    const jage::test::QuietDevices quiet;
    struct Case { const char* name; bool effects, sun, plain_scene; std::vector<std::string_view> features; };
    const Case cases[] = {{"no effect, no sun", false, false, true, {rn::kPlainLightsFeature}},
                          {"a sun", false, true, true, {rn::kPlainLightsFeature, rn::kSunShadowFeature}},
                          {"effects in every scene", true, true, false, {rn::kEveryLightFeature}},
                          {"effects in one scene of two", true, false, true, {rn::kEveryLightFeature, rn::kPlainLightsFeature}},
                          {"effects in one scene of two and a sun", true, true, true, {rn::kEveryLightFeature}}};
    for (const Case& c : cases) {
        HeldScene held;
        if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
        std::string error;
        JAGE_CHECK(rn::build_test_scene(*held.env.renderer, held.world, held.ts, error));
        rn::ShaderCensus census;
        census.list_only = census.content_known = true;
        census.content_components = {"Camera"};
        census.light_effects = c.effects;
        census.sun_shadow = c.sun;
        census.plain_scene = c.plain_scene;
        JAGE_CHECK(held.env.renderer->census(rn::test_scene_settings(), census) > 0);
        std::vector<std::string> listed = held.env.renderer->census_listed_features();
        std::erase_if(listed, [](const std::string& f) { return !f.starts_with("lights|"); });
        std::printf("    %s: %zu light features\n", c.name, listed.size());
        JAGE_CHECK(listed.size() == c.features.size());
        for (const std::string_view f : c.features) JAGE_CHECK(std::ranges::find(listed, f) != listed.end());
        if (!c.effects) continue;
        // a game with that list and the frames a census run draws before it, in a scene with none of it
        rn::Light* const sun = held.world.get<rn::Light>(held.ts.sun);
        JAGE_CHECK(sun != nullptr);
        if (sun == nullptr) return;
        sun->shadows = false;
        held.world.advance_tick();
        const std::vector<std::string> other = listed.size() == 2 ? std::vector<std::string>{} : std::vector<std::string>{std::string(rn::kPlainLightsFeature)};
        for (const bool before : {false, true}) {
            held.env.renderer->set_listed_forms(before ? other : listed);
            if (before) held.env.renderer->set_content_forms(census);
            std::vector<std::uint8_t> px;
            JAGE_CHECK(held.env.renderer->render_to_image(held.world, rn::test_scene_settings(), px, error));
            const std::ptrdiff_t leaner = std::ranges::count_if(held.env.renderer->buckets(), [](const rn::Bucket& b) { return !b.undrawn && (b.debug_group & rn::kLightStages) != 0; });
            std::printf("    its frame%s: %td of %zu draws in the leaner form\n", before ? " before the census" : "", leaner, held.env.renderer->buckets().size());
            JAGE_CHECK((leaner > 0) == (listed.size() == 2));
        }
    }
}

namespace {
// The keys and the texts of a request log's forward fragments of Lit
std::map<std::string, std::string> lit_fragments(const std::string& log) {
    std::map<std::string, std::string> out;
    std::string text;
    JAGE_CHECK(jage::platform::read_text(log, text));
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const std::size_t entry = line.find("\tfsLit<");
        if (entry == std::string::npos || line.find("JAGE_FORWARD_COVERAGE=1") != std::string::npos || (std::strtoul(line.substr(entry + 7, 12).c_str(), nullptr, 10) & rn::kLitUnlit) != 0) continue;
        out.emplace(line.substr(0, line.find('\t')), line);
    }
    return out;
}
}  // namespace

// Bug: the list of a build joins its tiers' lists, and it named the forms a tier took: beside a tier with traced reflections the built game asked one without them for a form nobody had packed.
JAGE_TEST(memory, every_tier_of_a_built_game_asks_the_light_forms_its_own_census_packed) {
    const jage::test::QuietDevices quiet;
    namespace sh = jage::shaders;
    const jage::test::TempDir tmp("memory-light-tiers", false);
    JAGE_CHECK(jage::platform::create_directories(tmp.path()));
    struct Case { const char* name; bool effects, sun, switches; };
    for (const Case& c : {Case{"no effect", false, true, false}, Case{"effects in one scene of two", true, false, false}, Case{"code that switches the penumbra", false, true, true}}) {
        std::set<std::string> features;
        std::map<std::string, std::string> keys[2][2];  // by the build and the built game, then by the tier
        for (const int built : {0, 1}) for (const int tier : {0, 1}) {
            HeldScene held;
            if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
            rn::RenderSettings s = rn::test_scene_settings();
            s.scene_hdr = true;
            s.reflections = tier == 0 ? rn::ReflectionsTier::Full : rn::ReflectionsTier::Off;
            s.shadow_penumbra = tier == 0 ? rn::ShadowPenumbraTier::High : rn::ShadowPenumbraTier::Off;
            std::string error;
            JAGE_CHECK(rn::build_test_scene(*held.env.renderer, held.world, held.ts, error));
            rn::ShaderCensus census;
            census.list_only = census.content_known = true;
            census.content_components = {"Camera"};
            census.light_effects = c.effects;
            census.sun_shadow = c.sun;
            census.plain_scene = true;
            census.penumbra_switch = c.switches;
            if (built != 0) census.held_groups = std::vector<std::string>(features.begin(), features.end());
            const std::string log = jage::platform::join(tmp.path(), std::to_string(built) + std::to_string(tier) + ".txt");
            sh::set_request_log(log);
            JAGE_CHECK(held.env.renderer->census(s, census) > 0);
            sh::set_request_log("");
            for (const std::string& f : held.env.renderer->census_listed_features()) features.insert(f);
            keys[built][tier] = lit_fragments(log);
            (void)jage::platform::remove_file(log);
        }
        for (const int tier : {0, 1}) {
            const auto with = [&](const char* define) { return std::ranges::count_if(keys[0][tier], [&](const auto& k) { return k.second.find(define) != std::string::npos; }); };
            std::printf("    %s, %s: %zu fragments, %td with plain lights, %td without penumbra\n", c.name, tier == 0 ? "high" : "low", keys[0][tier].size(), with("JAGE_PLAIN_LIGHTS=1"), with("JAGE_NO_PENUMBRA=1"));
            JAGE_CHECK(!keys[0][tier].empty() && keys[1][tier] == keys[0][tier]);
            const std::ptrdiff_t all = std::ssize(keys[0][tier]);
            JAGE_CHECK(with("JAGE_PLAIN_LIGHTS=1") == (tier == 0 ? 0 : c.effects ? all / 2 : all) && with("JAGE_NO_PENUMBRA=1") == (tier == 0 || c.switches ? 0 : all));
        }
    }
}

namespace {
struct LackWarnings {
    std::vector<std::string> lacks;
    jage::core::DiagnosticSink previous = nullptr;
    void* previous_user = nullptr;
    LackWarnings() {
        previous = jage::core::diagnostic_sink(&previous_user);
        jage::core::set_diagnostic_sink(&LackWarnings::sink, this);
    }
    ~LackWarnings() { jage::core::set_diagnostic_sink(previous, previous_user); }
    LackWarnings(const LackWarnings&) = delete;
    LackWarnings& operator=(const LackWarnings&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto* self = static_cast<LackWarnings*>(user);
        if (d.message.find("is not in the game's shader pack") != std::string_view::npos) self->lacks.emplace_back(d.message);
        if (self->previous != nullptr) self->previous(d, self->previous_user);
    }
};
}  // namespace

// A pack without the light form of a frame draws the fuller one it holds and says nothing; one with a leaner form alone draws that one and names what is lost.
JAGE_TEST(memory, a_pack_without_the_light_form_of_a_frame_draws_the_fuller_one_or_names_the_loss) {
    const jage::test::QuietDevices quiet;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    const std::string saved = sh::cache_directory();
    for (const bool fuller : {true, false}) {
        const jage::test::TempDir tmp("memory-light-pack", false);
        const std::string pack = p::join(tmp.path(), "pack"), empty = p::join(tmp.path(), "empty");
        JAGE_CHECK(p::create_directories(pack) && p::create_directories(empty));
        std::vector<std::uint8_t> px[2];
        const auto draw = [&](bool game) {
            HeldScene held;
            if (!held.env.ok()) return false;
            rn::Renderer& r = *held.env.renderer;
            const rn::RenderSettings s = rn::test_scene_settings();
            std::string error;
            bool ok = rn::build_test_scene(r, held.world, held.ts, error);
            rn::Light* const sun = held.world.get<rn::Light>(held.ts.sun);
            if (sun == nullptr) return false;
            // the pack's frames draw the fullest form, or the one of a world without the sun's shadow
            sun->shadows = fuller || game;
            if (!game) r.set_listed_forms(std::vector<std::string>{std::string(fuller ? rn::kEveryLightFeature : rn::kPlainLightsFeature)});
            for (int k = 0; k < 3; ++k) ok = r.render_to_image(held.world, s, px[game ? 1 : 0], error) && ok;
            if (!error.empty()) std::printf("    %s\n", error.c_str());
            return ok && r.stats().draws > 0;
        };
        sh::set_cache_directory(pack);
        const bool made = draw(false);
        sh::set_cache_directory(empty);
        sh::set_precompiled_directory(pack);
        sh::withhold_compiler();
        std::size_t lacks = 0, named = 0;
        bool drawn = false;
        if (made) {
            const LackWarnings warnings;
            drawn = draw(true);
            lacks = warnings.lacks.size();
            named = static_cast<std::size_t>(std::ranges::count_if(warnings.lacks, [](const std::string& w) { return w.find("without the sun's shadow") != std::string::npos; }));
        }
        sh::withhold_compiler(false);
        sh::set_precompiled_directory("");
        sh::set_cache_directory(saved);
        if (!jage::test::require_graphics_device(made, "renderer memory")) return;
        std::printf("    the pack holds a %s form: %zu messages of lacking stages, %zu name the sun's shadow\n", fuller ? "fuller" : "leaner", lacks, named);
        JAGE_CHECK(drawn && (fuller ? lacks == 0 && px[1] == px[0] : named > 0));
    }
}

// Bug: where a build holds two light forms, the frames after a sun began to throw its shadow drew the surfaces without it until the worker had made their fuller form.
JAGE_TEST(memory, a_built_game_draws_a_suns_shadow_in_the_frame_it_appears) {
    const jage::test::QuietDevices quiet;
    const ShadowKeyErrors unlisted;
    for (const int steps : {2, 1000}) {  // while the scene's programs are in the making, and with every one made
        HeldScene held;
        if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
        rn::Renderer& r = *held.env.renderer;
        const rn::RenderSettings s = rn::test_scene_settings();
        const std::string features[] = {std::string(rn::kEveryLightFeature), std::string(rn::kPlainLightsFeature)};
        std::string error;
        std::vector<std::uint8_t> px, shown;
        JAGE_CHECK(rn::build_test_scene(r, held.world, held.ts, error));
        rn::Light* const sun = held.world.get<rn::Light>(held.ts.sun);
        JAGE_CHECK(sun != nullptr);
        if (sun == nullptr) return;
        for (int k = 0; k < (steps > 2 ? 3 : 0); ++k) JAGE_CHECK(r.render_to_image(held.world, s, px, error));  // the casters' programs, which no light form changes
        r.set_listed_forms(features);
        r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        const auto drawn_leaner = [&] { return std::ranges::count_if(r.buckets(), [](const rn::Bucket& b) { return !b.undrawn && (b.debug_group & rn::kLightStages) != 0; }); };
        sun->shadows = false;
        int frames = 0;
        for (bool more = true; more && frames < steps && error.empty(); more = r.step_threaded_pipelines(), ++frames) { held.world.advance_tick(); JAGE_CHECK(r.render_to_image(held.world, s, px, error)); }
        const std::ptrdiff_t leaner = drawn_leaner();
        sun->shadows = true;
        std::ptrdiff_t worst = 0;
        int after = 0;
        for (bool more = true; more && error.empty(); more = r.step_threaded_pipelines(), ++after) {
            held.world.advance_tick();
            JAGE_CHECK(r.render_to_image(held.world, s, px, error));
            worst = std::max(worst, drawn_leaner());
            if (after == 0) shown = px;
        }
        std::printf("    after %d frames: %td draws in the leaner form, then %d frames with the shadow, at most %td of their draws without its code, the first %s the last\n", frames, leaner, after, worst, shown == px ? "is" : "is not");
        JAGE_CHECK(error.empty() && worst == 0 && (steps == 2 || (leaner > 0 && shown == px)) && r.threaded_waits() == 0);
        r.set_threaded_pipelines(false);
    }
    JAGE_CHECK(unlisted.count == 0);
}

// The built game's scan disagrees with the build in both directions, including a camera made in code.
JAGE_TEST(memory, a_built_games_census_asks_the_forward_programs_its_build_packed) {
    const jage::test::QuietDevices quiet;
    namespace sh = jage::shaders;
    const jage::test::TempDir tmp("memory-built-census", false);
    JAGE_CHECK(jage::platform::create_directories(tmp.path()));
    for (const std::uint32_t camera : {1u, 4u}) {
        std::vector<std::string> features;
        std::set<std::string> lit_keys[2];
        std::size_t forms[2][2] = {};  // by the build and the built game, the centre's and the covered part's
        for (const bool built : {false, true}) {
            HeldScene held;
            if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
            rn::RenderSettings s = rn::test_scene_settings();
            s.msaa = 4;
            std::string error, text;
            JAGE_CHECK(rn::build_test_scene(*held.env.renderer, held.world, held.ts, error));
            rn::ShaderCensus census;
            census.list_only = true;  // the names are asked, no driver makes a pipeline
            if (built) {
                census.held_groups = features;
                census.camera_msaa = camera == 1 ? 8u : 1u;
            } else { census.content_known = true; census.content_components = {"Camera"}; census.camera_msaa = camera; }
            const std::string log = jage::platform::join(tmp.path(), std::to_string(camera) + (built ? "-built.txt" : "-build.txt"));
            sh::set_request_log(log);
            JAGE_CHECK(held.env.renderer->census(s, census) > 0);
            sh::set_request_log("");
            if (built) JAGE_CHECK(held.env.renderer->census_listed_features() == features);
            else features = held.env.renderer->census_listed_features();
            JAGE_CHECK(jage::platform::read_text(log, text));
            for (std::size_t at = 0; at < text.size();) {
                const std::size_t end = std::min(text.find('\n', at), text.size());
                const std::string_view line = std::string_view(text).substr(at, end - at);
                if (line.find("renderer/lit.slang\t") != std::string_view::npos) lit_keys[built ? 1 : 0].emplace(line.substr(0, line.find('\t')));
                if (line.find("\tfsLit<") != std::string_view::npos || line.find("\tvsLit<") != std::string_view::npos)
                    ++forms[built ? 1 : 0][line.find("JAGE_COVERED_INPUTS=1") != std::string_view::npos ? 1 : 0];
                at = end + 1;
            }
        }
        std::printf("    cameras of %u: the build asks %zu stages of the centre and %zu of the covered part, the built game %zu and %zu\n", camera, forms[0][0], forms[0][1], forms[1][0], forms[1][1]);
        JAGE_CHECK(forms[0][0] > 0 && (forms[0][1] > 0) == (camera > 1) && forms[1][0] == forms[0][0] && forms[1][1] == forms[0][1]);
        JAGE_CHECK(!lit_keys[0].empty() && lit_keys[1] == lit_keys[0]);
    }
}

namespace {
struct ForwardSize final : rn::RendererFeature {
    std::uint32_t width = 0, height = 0, samples = 0;
    std::string_view name() const noexcept override { return "forward size"; }
    rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::BeforeRenderingOpaques; }
    bool requires_motion_depth() const noexcept override { return false; }
    bool writes_camera_color() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override { width = frame.width; height = frame.height; samples = frame.samples; }
};

void check_upscaler_change(rn::UpscalerBackend backend, std::uint32_t samples, bool enable) {
    HeldScene held;
    if (!jage::test::require_graphics_device(held.env.ok(), "upscaler change")) return;
    const auto& caps = held.env.device->capabilities();
    if (!rn::temporal_capable(caps) || !rn::upscaler_refusal(caps, backend).empty()) return;
    rn::RenderSettings off = rn::test_scene_settings();
    off.msaa = samples;
    if (samples == 1) off.render_scale = 0.75f;
    rn::RenderSettings on = off;
    on.upscaler = backend;
    on.upscaler_mode = rn::UpscalerMode::Performance;
    on.render_scale = 1;
    const auto& from = enable ? off : on;
    const auto& to = enable ? on : off;
    rn::Renderer& r = *held.env.renderer;
    auto feature = std::make_unique<ForwardSize>();
    const auto* size = feature.get();
    r.add_feature(std::move(feature));
    HeldScene control;
    const bool started = held.start(from) && control.start(from);
    JAGE_CHECK(started);
    if (!started) return;
    rn::Renderer& reference = *control.env.renderer;
    reference.set_threaded_pipelines(false);
    if (!enable && backend == rn::UpscalerBackend::Xess && reference.upscaler_status().active != backend) {
        JAGE_CHECK(!reference.upscaler_status().reason.empty());
        std::printf("    XeSS refused: %s\n", reference.upscaler_status().reason.c_str());
        return;
    }
    r.set_threaded_pipelines(true);  // the normal wait budget, still one job per step
    r.set_settings_wait(0);  // the time limit of other settings must never cut this change short
    std::vector<std::uint8_t> px, expected;
    std::string error;
    int waited = 0, wrong = 0;
    bool switched = false;
    const bool commit = samples == 4;
    jage::core::reset_frame_load_waits();
    for (const jage::test::HangDeadline deadline; deadline.open() && !switched;) {
        {
            const jage::core::FrameThread frame("upscaler change");
            const bool ready = !commit || r.settings_ready(held.world, to);
            JAGE_CHECK(r.render_to_image(held.world, ready ? to : from, px, error) && error.empty());
            if (commit) JAGE_CHECK(ready == !r.stats().held_settings);
        }
        switched = !r.stats().held_settings;
        if (!switched) ++waited;
        // The old picture keeps advancing through its own jitter sequence.
        const auto& drawn = switched ? to : from;
        JAGE_CHECK(reference.render_to_image(control.world, drawn, expected, error) && error.empty());
        const auto& status = reference.upscaler_status();
        if (enable && backend == rn::UpscalerBackend::Xess && switched && status.active != backend && !status.reason.empty()) {
            JAGE_CHECK(reference.render_to_image(control.world, drawn, expected, error) && error.empty());
        }
        if (backend == rn::UpscalerBackend::Xess && drawn.upscaler == backend && status.active != backend && !status.reason.empty()) {
            std::printf("    XeSS refused: %s\n", status.reason.c_str());
            return;
        }
        const bool active = drawn.upscaler != rn::UpscalerBackend::None;
        const auto scaled = rn::render_scale_size(off, off.width, off.height);
        const std::uint32_t w = active ? rn::upscaler_render_side(on.width, backend, on.upscaler_mode) : scaled[0];
        const std::uint32_t h = active ? rn::upscaler_render_side(on.height, backend, on.upscaler_mode) : scaled[1];
        const std::uint32_t count = active ? 1u : jage::rhi::supported_samples(caps, samples);
        const bool matches = size->width == w && size->height == h && size->samples == count && r.stats().upscaler == drawn.upscaler &&
                             r.upscaler_status().active == drawn.upscaler && r.upscaler_status().reset == (active && switched) &&
                             r.stats().history_valid == (active && !switched) && r.stats().jitter_phase == reference.stats().jitter_phase;
        if (!matches || !same_picture(*held.env.device, px, expected, count)) {
            if (wrong++ == 0) std::printf("    first mismatch: held %d, forward %u x %u at %u, expected %u x %u at %u, phase %u vs %u, pixels equal %d\n",
                !switched, size->width, size->height, size->samples, w, h, count, r.stats().jitter_phase, reference.stats().jitter_phase, px == expected);
        }
        if (!switched) (void)r.step_threaded_pipelines();
    }
    const auto waits = jage::core::frame_load_waits().count + r.threaded_waits();
    std::printf("    %s %s at %u samples: %d held, %d wrong, %u x %u at %u samples, %llu frame waits\n", std::string(rn::upscaler_name(backend)).c_str(),
                enable ? "on" : "off", samples, waited, wrong, size->width, size->height, size->samples, static_cast<unsigned long long>(waits));
    JAGE_CHECK(switched && waited > 0 && wrong == 0 && waits == 0 && r.threaded_jobs_unfinished() == 0 && held.env.device->gpu_errors() == 0);
    if (!enable && !commit && switched && waited > 0) {
        // The last use can still be recent when its kernels have already gone.
        for (std::uint32_t f = 0; f < held.env.device->frames_in_flight(); ++f)
            JAGE_CHECK(r.render_to_image(held.world, off, px, error) && error.empty());
        const auto plain = px;
        JAGE_CHECK(r.render_to_image(held.world, on, px, error) && error.empty());
        JAGE_CHECK(r.stats().held_settings && r.stats().upscaler == rn::UpscalerBackend::None && px == plain);
        JAGE_CHECK(r.render_to_image(held.world, off, px, error) && !r.stats().held_settings && px == plain);
    }
    r.set_threaded_pipelines(false);
}
}  // namespace

// A change of form used to leave every draw out until the worker made its pipeline.
JAGE_TEST(memory, a_change_of_samples_hdr_or_lighting_shows_the_frame_before_until_all_its_pipelines_are_made) {
    using Change = void (*)(rn::RenderSettings&);
    struct Case { const char* name; Change from, to; };
    const Change none = [](rn::RenderSettings&) {};
    for (const Case& c : {Case{"msaa 1 to 4", [](rn::RenderSettings& s) { s.msaa = 1; }, none}, Case{"msaa 4 to 1", none, [](rn::RenderSettings& s) { s.msaa = 1; }},
                          Case{"hdr off", none, [](rn::RenderSettings& s) { s.scene_hdr = false; }}, Case{"hdr on", [](rn::RenderSettings& s) { s.scene_hdr = false; }, none},
                          Case{"straight shadow edges", none, [](rn::RenderSettings& s) { s.shadow_straight_edges = true; }},
                          Case{"lights per vertex", none, [](rn::RenderSettings& s) { s.additional_lights = rn::AdditionalLights::PerVertex; }},
                          Case{"low forms, a narrow shadow filter and no msaa", none, [](rn::RenderSettings& s) { s.low_forms = true; s.shadow_filter = 1; s.msaa = 1; }}}) {
        rn::RenderSettings from = rn::test_scene_settings(), to = from;
        c.from(from);
        c.to(to);
        HeldScene fresh, held;
        if (!jage::test::require_graphics_device(fresh.env.ok(), "renderer memory")) return;
        JAGE_CHECK(fresh.start(to) && held.start(from));
        rn::Renderer& r = *held.env.renderer;
        std::string error;
        std::vector<std::uint8_t> px;
        Shown shown;
        int waited = 0;
        for (bool more = true; more || r.stats().held_settings;) {
            JAGE_CHECK(r.render_to_image(held.world, to, px, error) && error.empty());
            shown.add(px, held.before, fresh.before);
            waited += r.stats().held_settings ? 1 : 0;
            more = r.step_threaded_pipelines();
        }
        std::printf("    %s: %d frames, %d with the settings before, %d of the picture before, %d with neither picture\n", c.name, shown.frames, waited, shown.first, shown.other);
        JAGE_CHECK(waited > 0 && shown.first == waited && shown.other == 0 && shown.back == 0 && px == fresh.before && held.before != fresh.before);
        r.set_threaded_pipelines(false);
        fresh.env.renderer->set_threaded_pipelines(false);
    }
    for (const auto backend : {rn::UpscalerBackend::Fsr, rn::UpscalerBackend::Xess})
        for (const std::uint32_t samples : {1u, 4u})
            for (const bool enable : {true, false}) check_upscaler_change(backend, samples, enable);
}

JAGE_TEST(memory, a_cameras_msaa_changes_when_its_pipelines_are_made) {
    rn::RenderSettings settings = rn::test_scene_settings(), one = settings;
    one.msaa = 1;
    HeldScene fresh, held;
    if (!jage::test::require_graphics_device(fresh.env.ok(), "renderer memory")) return;
    JAGE_CHECK(fresh.start(one) && held.start(settings));
    held.world.get<rn::Camera>(held.ts.camera)->msaa = 1;
    rn::Renderer& r = *held.env.renderer;
    std::string error;
    std::vector<std::uint8_t> px;
    Shown shown;
    for (bool more = true; more || r.stats().held_settings; more = r.step_threaded_pipelines()) {
        JAGE_CHECK(r.render_to_image(held.world, settings, px, error) && error.empty());
        shown.add(px, held.before, fresh.before);
    }
    std::printf("    %d frames, %d of the picture before, %d with neither picture\n", shown.frames, shown.first, shown.other);
    JAGE_CHECK(shown.first > 0 && shown.other == 0 && shown.back == 0 && px == fresh.before);
}

// The newest of two changes wins, one taken back ends the wait, and past the limit a change is drawn with a warning.
JAGE_TEST(memory, a_held_change_is_replaced_taken_back_and_limited) {
    rn::RenderSettings settings = rn::test_scene_settings(), one = settings, two = settings;
    one.msaa = 1;
    two.msaa = 2;
    HeldScene fresh, held;
    if (!jage::test::require_graphics_device(fresh.env.ok(), "renderer memory")) return;
    JAGE_CHECK(fresh.start(one) && held.start(settings));
    rn::Renderer& r = *held.env.renderer;
    std::string error;
    std::vector<std::uint8_t> px;
    const auto draw = [&](const rn::RenderSettings& s) { JAGE_CHECK(r.render_to_image(held.world, s, px, error) && error.empty()); };
    draw(two);
    JAGE_CHECK(r.stats().held_settings && px == held.before);
    draw(settings);
    JAGE_CHECK(!r.stats().held_settings && px == held.before);
    draw(two);
    Shown shown;
    for (bool more = true; more || r.stats().held_settings; more = r.step_threaded_pipelines()) {
        draw(one);
        shown.add(px, held.before, fresh.before);
    }
    JAGE_CHECK(shown.first > 0 && shown.other == 0 && shown.back == 0 && px == fresh.before);
    // a worker that makes nothing: the change is drawn at the limit
    rn::RenderSettings ldr = one;
    ldr.scene_hdr = false;
    draw(ldr);
    JAGE_CHECK(r.stats().held_settings && px == fresh.before);
    r.set_settings_wait(0);
    int warnings = 0;
    jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Warning && d.message.starts_with("a settings change waited")) ++*static_cast<int*>(user);
    }, &warnings, nullptr);
    draw(ldr);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(!r.stats().held_settings && !r.stats().scene_hdr && warnings == 1);
}

// Bug: a view that drew in turn with others ended their wait in every frame, so they never got the settings they asked.
JAGE_TEST(memory, views_in_turn_each_get_their_own_settings) {
    rn::RenderSettings asked[3] = {rn::test_scene_settings(), rn::test_scene_settings(), rn::test_scene_settings()};
    asked[1].msaa = 1;
    asked[2].scene_hdr = false;
    HeldScene held;
    if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
    std::vector<std::uint8_t> own[3], px;
    std::string error;
    for (int v = 1; v < 3; ++v) {
        HeldScene fresh;
        JAGE_CHECK(fresh.start(asked[v]));
        own[v] = fresh.before;
        fresh.env.renderer->set_threaded_pipelines(false);
    }
    JAGE_CHECK(held.start(asked[0]));
    own[0] = held.before;
    rn::Renderer& r = *held.env.renderer;
    int waited[3] = {}, wrong = 0, turns = 0, calm = 0;
    for (; turns < 4000 && calm < 3; ++turns) {
        bool holds = false;
        for (int v = 0; v < 3; ++v) {
            JAGE_CHECK(r.render_to_image(held.world, asked[v], px, error) && error.empty());
            holds = holds || r.stats().held_settings;
            waited[v] += r.stats().held_settings ? 1 : 0;
            wrong += !r.stats().held_settings && px != own[v] ? 1 : 0;
        }
        const bool made = r.step_threaded_pipelines();
        calm = holds || made ? 0 : calm + 1;
    }
    std::printf("    %d turns, frames held %d, %d and %d, %d frames of another view's settings\n", turns, waited[0], waited[1], waited[2], wrong);
    JAGE_CHECK(calm == 3 && waited[0] == 0 && waited[1] > 0 && waited[2] > 0 && wrong == 0);
    r.set_threaded_pipelines(false);
}

// Bug: a change asked while every frame only cleared waited for the limit, and one called off left later frames asking for it.
JAGE_TEST(memory, a_change_during_frames_that_only_clear_waits_for_nothing_and_ends_when_called_off) {
    rn::RenderSettings settings = rn::test_scene_settings(), one = settings;
    one.msaa = 1;
    HeldScene held;
    if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
    JAGE_CHECK(held.start(settings));
    rn::Renderer& r = *held.env.renderer;
    jage::ecs::World menu, map;
    rn::Camera& clearing = *menu.get<rn::Camera>(menu.create<jage::scene::Transform, rn::Camera>());
    clearing.main = true;
    clearing.clear_flags = rn::CameraClearFlags::SolidColor;
    const jage::ecs::Entity eye = map.create<jage::scene::Transform, rn::Camera>();
    map.get<rn::Camera>(eye)->target_texture.id = r.create_render_texture("held/map", 64, 64);
    jage::schema::Color colour;
    JAGE_CHECK(!r.settings_ready(menu, one) && r.clear_only_frame(menu, settings, colour) && r.settings_ready(menu, one));
    r.forget_next_settings();
    std::string error;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(!r.settings_ready(held.world, one) && r.render_to_image(held.world, settings, px, error) && r.stats().held_settings);
    r.forget_next_settings();
    JAGE_CHECK(r.clear_only_frame(menu, settings, colour) && r.render_camera(map, eye, settings) && !r.stats().held_settings);
    r.set_threaded_pipelines(false);
}

// Bug: a change there and back within eight frames left its wait in place, and the camera's samples never changed again.
JAGE_TEST(memory, a_change_there_and_back_at_once_ends_its_wait) {
    rn::RenderSettings settings = rn::test_scene_settings(), one = settings, vertex = settings;
    one.msaa = 1;
    vertex.additional_lights = rn::AdditionalLights::PerVertex;
    HeldScene fresh, held;
    if (!jage::test::require_graphics_device(fresh.env.ok(), "renderer memory")) return;
    JAGE_CHECK(fresh.start(one) && held.start(settings));
    rn::Renderer& r = *held.env.renderer;
    std::string error;
    std::vector<std::uint8_t> px;
    int frames = 0;
    const auto commit = [&](const rn::RenderSettings& from, const rn::RenderSettings& to) {
        frames = 0;
        for (bool ready = false; !ready && frames < 4000; ++frames) {
            ready = r.settings_ready(held.world, to);
            JAGE_CHECK(r.render_to_image(held.world, ready ? to : from, px, error) && error.empty());
            (void)r.step_threaded_pipelines();
        }
    };
    commit(settings, vertex);
    const int there = frames;
    commit(vertex, settings);
    std::printf("    there in %d frames, back in %d\n", there, frames);
    JAGE_CHECK(there > 2 && frames < 8 && !r.stats().held_settings && px == held.before);
    held.world.get<rn::Camera>(held.ts.camera)->msaa = 1;
    for (int k = 0; k < 400 && px != fresh.before; ++k) {
        JAGE_CHECK(r.render_to_image(held.world, settings, px, error) && error.empty());
        (void)r.step_threaded_pipelines();
    }
    JAGE_CHECK(!r.stats().held_settings && px == fresh.before);
    r.set_threaded_pipelines(false);
    fresh.env.renderer->set_threaded_pipelines(false);
}

// Bug: stencil turned on beside running frames dropped every pipeline, and the frames until they were made showed a few surfaces.
JAGE_TEST(memory, a_stencil_target_that_comes_late_shows_the_frame_before_until_all_its_pipelines_are_made) {
    struct Case { const char* name; std::uint32_t msaa; bool masks; };
    for (const Case& c : {Case{"materials with stencil", 1, false}, Case{"materials with stencil at four samples", 4, false}, Case{"sprite masks", 1, true}}) {
        rn::RenderSettings settings = c.masks ? rn::sprite_mask_scene_settings() : rn::stencil_queue_scene_settings(c.msaa);
        settings.stencil = false;
        std::string error;
        const auto start = [&](Env& env, jage::ecs::World& world, bool stencil, std::vector<std::uint8_t>& image) {
            env.renderer->configure_stencil(stencil);
            rn::SpriteMaskScene masked;
            rn::StencilQueueScene queued;
            bool ok = c.masks ? rn::build_sprite_mask_scene(*env.renderer, world, masked, error) : rn::build_stencil_queue_scene(*env.renderer, world, queued, error);
            for (int k = 0; k < 3; ++k) ok = env.renderer->render_to_image(world, settings, image, error) && ok;
            return ok && error.empty();
        };
        Env on, late;
        if (!jage::test::require_graphics_device(on.ok() && late.ok(), "renderer memory")) return;
        if (!late.device->supports_format(jage::rhi::Format::D32FloatS8, jage::rhi::TextureUsage::DepthStencil)) return;
        jage::ecs::World with_stencil, world;
        std::vector<std::uint8_t> with, without, px;
        JAGE_CHECK(start(on, with_stencil, true, with) && start(late, world, false, without));
        rn::Renderer& r = *late.renderer;
        JAGE_CHECK(on.renderer->stencil_active() && !r.stencil_active() && with != without);
        r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        r.set_settings_wait(std::int64_t{600} * 1'000'000'000);
        r.turn_stencil_on();
        Shown shown;
        int waited = 0;
        for (bool more = true; more || r.stencil_turns(); more = r.step_threaded_pipelines()) {
            JAGE_CHECK(r.render_to_image(world, settings, px, error) && error.empty());
            shown.add(px, without, with);
            waited += r.stencil_active() ? 0 : 1;
        }
        std::printf("    %s: %d frames, %d without the target, %d of the picture without stencil, %d with neither picture\n", c.name, shown.frames, waited, shown.first, shown.other);
        JAGE_CHECK(waited > 1 && shown.first == waited && shown.other == 0 && shown.back == 0 && px == with && r.stencil_active() && late.device->gpu_errors() == 0u);
        r.set_threaded_pipelines(false);
    }
}

// Bug: a change the caller commits and one set directly replaced each other in every frame, each with a new wait, so neither ended.
JAGE_TEST(memory, a_change_to_commit_and_one_set_directly_both_end) {
    rn::RenderSettings settings = rn::test_scene_settings(), vertex = settings, both = settings;
    vertex.additional_lights = both.additional_lights = rn::AdditionalLights::PerVertex;
    both.msaa = 1;
    HeldScene fresh, held;
    if (!jage::test::require_graphics_device(fresh.env.ok(), "renderer memory")) return;
    JAGE_CHECK(fresh.start(both) && held.start(settings));
    rn::Renderer& r = *held.env.renderer;
    std::string error;
    std::vector<std::uint8_t> px;
    int direct = 0, frames = 0;
    for (bool ready = false; !ready && frames < 2000; ++frames) {
        ready = r.settings_ready(held.world, both);
        JAGE_CHECK(r.render_to_image(held.world, ready ? both : vertex, px, error) && error.empty());
        direct += px == held.before ? 1 : 0;
        (void)r.step_threaded_pipelines();
    }
    std::printf("    the one set directly after %d frames, the other after %d\n", direct, frames);
    JAGE_CHECK(direct > 0 && direct < frames && frames < 2000 && px == fresh.before);
    r.set_threaded_pipelines(false);
    fresh.env.renderer->set_threaded_pipelines(false);
}

// The shipped player's change: the tier commits when the worker made its pipelines, one frame after its only hidden frame.
JAGE_TEST(memory, a_quality_change_commits_when_the_worker_made_what_is_on_screen) {
    rn::RenderSettings from = rn::test_scene_settings(), to = from;
    to.msaa = 1;
    to.additional_lights = rn::AdditionalLights::PerVertex;
    HeldScene fresh, held;
    if (!jage::test::require_graphics_device(fresh.env.ok(), "renderer memory")) return;
    JAGE_CHECK(fresh.start(to) && held.start(from));
    rn::Renderer& r = *held.env.renderer;
    std::string error;
    std::vector<std::uint8_t> px;
    rn::RenderSettings s = from;
    rn::QualityChange change;
    change.request(jage::core::json::Value(jage::core::json::Object{{"msaa", jage::core::json::Value(std::int64_t{1})}, {"additional_lights", jage::core::json::Value("per_vertex")}}));
    Shown shown;
    int commit = 0;
    for (bool more = true; more || change.pending(); more = r.step_threaded_pipelines()) {
        if (change.pending()) JAGE_CHECK(change.after_frame(r, held.world, s, false, error) && error.empty());
        s = change.frame_settings(s);
        JAGE_CHECK(r.render_to_image(held.world, s, px, error) && error.empty());
        shown.add(px, held.before, fresh.before);
        if (change.committed()) commit = shown.frames;
    }
    std::printf("    %d frames, commit at %d after %u waits, %d with neither picture\n", shown.frames, commit, change.stats().pipeline_waits, shown.other);
    JAGE_CHECK(change.stats().warms == 1 && change.stats().commits == 1 && change.stats().pipeline_waits > 0);
    JAGE_CHECK(shown.first == commit - 1 && shown.other == 0 && shown.back == 0 && px == fresh.before);
}

// Bug: a change asked ahead with the sun's read, the decals' technique and the targets of the frames before it, so the first frame of its own settings had other pipelines to ask for.
JAGE_TEST(memory, a_change_asks_ahead_for_the_forms_its_own_settings_draw_with) {
    for (const bool decals : {false, true}) for (const bool lowers : {true, false}) {
        rn::RenderSettings full = rn::test_scene_settings();
        full.msaa = 1;
        full.depth_normals_prepass = true;
        full.sun_visibility = !decals;
        rn::RenderSettings low = full;
        low.low_forms = true;
        low.sun_visibility = low.depth_normals_prepass = false;
        low.shadow_filter = 1;
        const rn::RenderSettings &from = lowers ? full : low, &to = lowers ? low : full;
        HeldScene fresh, held;
        if (!jage::test::require_graphics_device(fresh.env.ok(), "renderer memory")) return;
        for (HeldScene* h : {&fresh, &held}) {
            if (!decals) continue;
            rn::MaterialAsset red;
            red.shader = "Decal";
            red.surface.base_color = {0.9f, 0.1f, 0.1f, 1.0f};
            std::vector<std::string> issues;
            h->env.renderer->bind_decal_material(8503, rn::add_decal_material_asset(h->env.renderer->decal_materials(), h->env.renderer->textures(), "level-decal", red, {}, issues));
            h->env.renderer->add_feature(std::make_unique<rn::DecalFeature>(rn::DecalSettings{}));
            const auto e = h->world.create<jage::scene::Transform, rn::DecalProjector>();
            rn::DecalProjector* d = h->world.get<rn::DecalProjector>(e);
            d->material.id = 8503;
            d->size = {6, 6, 6};
            JAGE_CHECK(issues.empty());
        }
        JAGE_CHECK(fresh.start(to) && held.start(from));
        rn::Renderer& r = *held.env.renderer;
        JAGE_CHECK((r.stats().decals > 0) == decals && r.stats().dbuffer == (decals && lowers) && r.stats().sun_visibility == from.sun_visibility);
        std::string error;
        std::vector<std::uint8_t> px;
        int waited = 0;
        while (!r.settings_ready(held.world, to) && waited < 4096) {
            JAGE_CHECK(r.render_to_image(held.world, from, px, error) && error.empty() && px == held.before);
            (void)r.step_threaded_pipelines();
            ++waited;
        }
        const std::uint64_t asked = r.threaded_jobs_asked();
        JAGE_CHECK(r.render_to_image(held.world, to, px, error) && error.empty() && !r.stats().held_settings);
        const auto undrawn = std::ranges::count_if(r.buckets(), [](const rn::Bucket& b) { return b.undrawn; });
        std::printf("    %s, %s: %d frames waited, the first frame asks %llu more, keeps %u former forms, leaves %td draws out, sun pass %d, decal buffers %d\n", decals ? "decals" : "the sun", lowers ? "down" : "up", waited,
                    static_cast<unsigned long long>(r.threaded_jobs_asked() - asked), r.stats().kept_forms, undrawn, r.stats().sun_visibility ? 1 : 0, r.stats().dbuffer ? 1 : 0);
        JAGE_CHECK(waited > 0 && r.threaded_jobs_asked() == asked && r.stats().kept_forms == 0 && undrawn == 0 && px == fresh.before);
        JAGE_CHECK(r.stats().sun_visibility == to.sun_visibility && r.stats().dbuffer == (decals && !lowers));
        r.set_threaded_pipelines(false);
        fresh.env.renderer->set_threaded_pipelines(false);
    }
}

// The pass that takes a smaller picture to the window's size is made before the hidden frame that first draws it.
JAGE_TEST(memory, a_change_of_the_size_alone_has_its_upscale_pass_before_the_hidden_frame) {
    std::uint64_t made[2] = {};
    std::uint32_t waits[2] = {};
    for (const bool prepared : {false, true}) {
        HeldScene held;
        if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
        rn::RenderSettings s = rn::test_scene_settings();
        JAGE_CHECK(held.start(s));
        rn::Renderer& r = *held.env.renderer;
        if (prepared) r.prepare_upscale(s.render_scale_filter);
        std::string error;
        std::vector<std::uint8_t> px;
        rn::QualityChange change;
        change.request(jage::core::json::Value(jage::core::json::Object{{"render_scale", jage::core::json::Value(0.6)}}));
        for (const jage::test::HangDeadline deadline; deadline.open() && change.pending();) {
            JAGE_CHECK(change.after_frame(r, held.world, s, false, error) && error.empty());
            s = change.frame_settings(s);
            JAGE_CHECK(r.render_to_image(held.world, s, px, error) && error.empty());
        }
        JAGE_CHECK(change.stats().commits == 1 && change.stats().warms == 1 && s.render_scale < 1);
        made[prepared ? 1 : 0] = change.stats().warm_objects;
        waits[prepared ? 1 : 0] = change.stats().pipeline_waits;
        change.release();
    }
    std::printf("    the hidden frame made %llu objects, %llu with the pass there before; frames waited %u and %u\n", static_cast<unsigned long long>(made[0]), static_cast<unsigned long long>(made[1]), waits[0], waits[1]);
    JAGE_CHECK(made[0] == made[1] && waits[0] > 0 && waits[1] == 0);
}

// Bug: a fixed-step host whose renderer has a worker waited some frames for that pass, so another change could take the place of the first.
JAGE_TEST(memory, a_blocking_change_of_the_size_commits_in_the_frame_after_its_request) {
    for (const bool refused : {false, true}) {
        HeldScene held;
        if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
        rn::RenderSettings s = rn::test_scene_settings();
        JAGE_CHECK(held.start(s));
        rn::Renderer& r = *held.env.renderer;
        std::string error;
        rn::QualityChange change;
        change.set_blocking(true);
        change.request(jage::core::json::Value(jage::core::json::Object{{"render_scale", jage::core::json::Value(0.6)}}));
        if (refused) jage::rhi::refuse_lazy_pipelines("fsUpscale");
        const bool drawn = change.after_frame(r, held.world, s, false, error);
        jage::rhi::refuse_lazy_pipelines({});
        s = change.frame_settings(s);
        std::printf("    %s: committed %d after %u waits\n", refused ? "a refused pass" : "the pass", change.committed() ? 1 : 0, change.stats().pipeline_waits);
        JAGE_CHECK(drawn && error.empty() && change.committed() && change.stats().warms == 1 && change.stats().pipeline_waits == 0 && s.render_scale < 1);
        change.release();
    }
}

// Bug: a change asked for the programs on screen only after its whole list was made, so the frames under the tier before took the time of both.
JAGE_TEST(memory, a_change_with_a_short_list_asks_for_what_is_on_screen_while_the_list_is_made) {
    for (const bool beside : {false, true}) {
        rn::RenderSettings s = rn::test_scene_settings(), to = s;
        to.msaa = 1;
        to.additional_lights = rn::AdditionalLights::PerVertex;
        HeldScene held;
        if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
        JAGE_CHECK(held.start(s));
        rn::Renderer& r = *held.env.renderer;
        std::string error;
        std::vector<std::uint8_t> px;
        // every other worker is held, so the list's job cannot begin before the change was asked
        std::atomic<unsigned> held_workers{0};
        std::atomic<bool> open{false};
        jage::jobs::Counter holds;
        const unsigned others = jage::jobs::worker_count() - 1;
        for (unsigned n = 0; n < others; ++n) {
            jage::jobs::JobDesc jd;
            jd.name = "hold-a-worker";
            jd.signal = &holds;
            jd.fn = [&] { ++held_workers; while (!open.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
            jage::jobs::run(std::move(jd));
        }
        for (const jage::test::HangDeadline deadline; deadline.open() && held_workers.load() < others;) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        JAGE_CHECK(held_workers.load() == others);
        rn::QualityResolution asked;
        asked.settings = to;
        asked.renderer = jage::core::json::Value(jage::core::json::Object{{"msaa", jage::core::json::Value(std::int64_t{1})}, {"additional_lights", jage::core::json::Value("per_vertex")}});
        rn::QualityChange change;
        change.request(std::move(asked), {}, jage::rhi::described_pipelines_without({}), beside);
        JAGE_CHECK(change.after_frame(r, held.world, s, false, error) && error.empty());
        JAGE_CHECK(change.replays());
        open.store(true);
        jage::jobs::wait(holds);
        JAGE_CHECK(r.render_to_image(held.world, s, px, error) && error.empty() && px == held.before);
        const bool on_worker = r.step_threaded_pipelines();
        std::printf("    beside %d: the worker %s a program of the target\n", beside ? 1 : 0, on_worker ? "makes" : "was not asked for");
        JAGE_CHECK(on_worker == beside);
        for (const jage::test::HangDeadline deadline(300); deadline.open() && change.pending();) {
            JAGE_CHECK(change.after_frame(r, held.world, s, false, error) && error.empty());
            s = change.frame_settings(s);
            JAGE_CHECK(r.render_to_image(held.world, s, px, error) && error.empty());
            (void)r.step_threaded_pipelines();
            (void)jage::jobs::help_once();  // a pool of one worker has nobody else for the list
        }
        JAGE_CHECK(change.stats().commits == 1 && change.stats().warms == 1 && !change.replays());
        change.release();
    }
}

namespace {
// the Location decorations of a SPIR-V module's Output variables, sorted
std::vector<std::uint32_t> fragment_output_locations(const std::vector<std::uint8_t>& code) {
    std::vector<std::uint32_t> w(code.size() / 4);
    std::memcpy(w.data(), code.data(), w.size() * 4);
    std::vector<std::uint32_t> outputs, out;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> locations;
    for (std::size_t at = 5; at < w.size() && (w[at] >> 16) != 0; at += w[at] >> 16) {
        const std::uint32_t op = w[at] & 0xFFFFu;
        if (op == 59 && w[at + 3] == 3) outputs.push_back(w[at + 2]);
        if (op == 71 && w[at + 2] == 30) locations.emplace_back(w[at + 1], w[at + 3]);
    }
    for (const auto& [id, location] : locations) if (std::find(outputs.begin(), outputs.end(), id) != outputs.end()) out.push_back(location);
    std::sort(out.begin(), out.end());
    return out;
}
}  // namespace

// Bug: the CDLOD terrain's forward fragment wrote its velocity at location 1, which the depth form binds to the linear depth, so a
// Screen Space decal read a depth of 0 on the terrain and drew nothing; every program's forward entries keep the forms of lit.slang.
JAGE_TEST(memory, every_forward_fragment_of_the_program_table_writes_the_targets_of_its_form) {
    const jage::test::QuietDevices quiet;
    namespace sh = jage::shaders;
    const std::vector<sh::CompileRequest> library = sh::library_requests(sh::Target::Spirv);
    const std::vector<rn::Renderer::ForwardFragment> fragments = rn::Renderer::forward_fragments();
    JAGE_CHECK(fragments.size() >= rn::Renderer::kMaterialPrograms);
    for (const rn::Renderer::ForwardFragment& f : fragments) {
        const auto it = std::find_if(library.begin(), library.end(), [&](const sh::CompileRequest& r) { return jage::platform::file_name(r.source_path) == f.file; });
        JAGE_CHECK(it != library.end());
        if (it == library.end()) continue;
        sh::CompileRequest req = *it;
        req.entry = f.entry;
        req.stage = sh::Stage::Fragment;
        const sh::CompileResult plain = sh::compile(req);
        req.defines = {"JAGE_FORWARD_MOTION=1"};
        const sh::CompileResult motion = sh::compile(req);
        req.defines = {"JAGE_FORWARD_DEPTH=1"};
        const sh::CompileResult depth = sh::compile(req);
        const bool built = plain.ok && motion.ok && depth.ok;
        const bool held = built && fragment_output_locations(plain.code) == std::vector<std::uint32_t>{0} && fragment_output_locations(motion.code) == std::vector<std::uint32_t>{0, 1, 2} &&
                          fragment_output_locations(depth.code) == std::vector<std::uint32_t>{0, 1};
        if (!held) std::printf("    %s %s: %s\n", f.file.c_str(), f.entry.c_str(), built ? "outputs differ from its form" : "did not compile");
        JAGE_CHECK(held);
    }
    std::printf("    %zu forward fragments, each in three forms\n", fragments.size());
}

// Bug: the sky ending the opaques' pass in the depth form made its pipeline inside that pass, on a recording thread.
JAGE_TEST(memory, a_depth_reader_after_the_sky_finds_the_skys_pipeline_made_before_recording) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    jage::ecs::World world;
    rn::TestScene ts;
    std::string error;
    JAGE_CHECK(rn::build_test_scene(*env.renderer, world, ts, error));
    std::vector<std::uint8_t> plain, form;
    JAGE_CHECK(env.renderer->render_to_image(world, rn::test_scene_settings(), plain, error) && error.empty());
    auto reader = std::make_unique<DepthReader>(*env.device, rn::RenderPassEvent::AfterRenderingSkybox);
    DepthReader* r = reader.get();
    env.renderer->add_feature(std::move(reader));
    JAGE_CHECK(env.renderer->render_to_image(world, rn::test_scene_settings(), form, error) && error.empty());
    const rn::RenderStats& st = env.renderer->stats();
    std::printf("    pipelines made while recording: %u\n", env.renderer->late_pipelines());
    JAGE_CHECK(st.skybox && st.motion_depth && !st.velocity && st.forward_split && st.sky_with_opaques && st.forward_passes == 2);
    JAGE_CHECK(env.renderer->late_pipelines() == 0);
    // the sky's pixels: the plain frame draws the sky in its own forward pass, so an equal image has the sky drawn
    JAGE_CHECK(form == plain);
    JAGE_CHECK(r->saw_depth && !r->saw_velocity && !r->depth().empty());
    JAGE_CHECK(env.renderer->remove_feature("depth reader"));
}

// MSAA linear depth resolve: a half-covered pixel resolves to a real surface depth, never an average between near and far.
JAGE_TEST(memory, msaa_linear_depth_resolves_a_half_covered_pixel_to_a_real_surface) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    const jage::rhi::Capabilities& caps = env.device->capabilities();
    if (caps.backend == jage::rhi::Backend::Gles || caps.binding == jage::rhi::BindingModel::TextureSlots ||
        !caps.hdr_targets || !env.device->supports_format(jage::rhi::Format::R32Float, jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::Sampled)) {
        std::printf("    skipped: device keeps hardware colour resolve for MSAA linear depth\n");
        return;
    }
    std::vector<std::uint32_t> counts;
    for (const std::uint32_t s : {2u, 4u, 8u})
        if (jage::rhi::supported_samples(caps, s) == s) counts.push_back(s);
    if (counts.empty()) {
        std::printf("    skipped: device supports no MSAA sample count above 1\n");
        return;
    }
    jage::ecs::World world;
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(cam_types);
    world.get<jage::scene::Transform>(cam)->position = {0, 0, 0};
    rn::Camera* camera = world.get<rn::Camera>(cam);
    camera->fov = 60.0f;
    camera->near_plane = 0.5f;
    camera->far_plane = 100.0f;
    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity far_wall = world.create(mesh_types);
    world.get<jage::scene::Transform>(far_wall)->position = {0, 0, -20.5f};
    world.get<jage::scene::Transform>(far_wall)->scale = {60, 60, 1};
    world.get<rn::MeshRenderer>(far_wall)->mesh.id = 5000;
    world.get<rn::MeshRenderer>(far_wall)->material.id = 5001;
    const jage::ecs::Entity near_half = world.create(mesh_types);
    world.get<jage::scene::Transform>(near_half)->position = {-5.0f, 0, -5.005f};
    world.get<jage::scene::Transform>(near_half)->scale = {10, 20, 0.01f};
    world.get<rn::MeshRenderer>(near_half)->mesh.id = 5000;
    world.get<rn::MeshRenderer>(near_half)->material.id = 5001;
    world.advance_tick();
    auto reader = std::make_unique<DepthReader>(*env.device);
    DepthReader* r = reader.get();
    env.renderer->add_feature(std::move(reader));
    std::vector<std::uint8_t> image;
    std::string error;
    for (const std::uint32_t samples : counts) {
        camera->msaa = samples;
        rn::RenderSettings settings = small_settings();
        settings.width = 65;
        settings.height = 33;
        settings.msaa = samples;
        settings.post = false;
        settings.shadows = false;
        auto sample_mode = [&](rn::LinearDepthResolve mode, const char* label, float& out_edge) {
            settings.linear_depth_resolve = mode;
            JAGE_CHECK(env.renderer->render_to_image(world, settings, image, error) && error.empty());
            const std::vector<float> depth = r->depth();
            JAGE_CHECK(depth.size() == 65u * 33u);
            if (depth.size() != 65u * 33u) return;
            const std::size_t row = 16u * 65u;
            const float left = depth[row + 16u];
            out_edge = depth[row + 32u];
            const float right = depth[row + 48u];
            std::printf("    %ux MSAA linear depth (%s): left=%.4f edge=%.4f right=%.4f\n", samples, label, static_cast<double>(left), static_cast<double>(out_edge), static_cast<double>(right));
            JAGE_CHECK(std::abs(left - 5.0f) < 0.05f);
            JAGE_CHECK(std::abs(right - 20.0f) < 0.05f);
            for (std::uint32_t x = 0; x < 65u; ++x) {
                const float d = depth[row + x];
                JAGE_CHECK(std::abs(d - 5.0f) < 0.05f || std::abs(d - 20.0f) < 0.05f);
            }
        };
        float edge_nearest = 0.0f, edge_farthest = 0.0f, edge_sample0 = 0.0f;
        sample_mode(rn::LinearDepthResolve::Nearest, "nearest", edge_nearest);
        sample_mode(rn::LinearDepthResolve::Farthest, "farthest", edge_farthest);
        sample_mode(rn::LinearDepthResolve::Sample0, "sample0", edge_sample0);
        JAGE_CHECK(std::abs(edge_nearest - 5.0f) < 0.05f);
        JAGE_CHECK(std::abs(edge_farthest - 20.0f) < 0.05f);
        JAGE_CHECK(std::abs(edge_sample0 - 5.0f) < 0.05f || std::abs(edge_sample0 - 20.0f) < 0.05f);
    }
    JAGE_CHECK(env.renderer->late_pipelines() == 0);
    JAGE_CHECK(env.renderer->remove_feature("depth reader"));
}

// Bug: a form the shader pack lacks fell back to the colour-only fragment with the targets beside the colour unmasked, whose
// values the fragment never wrote; the fallback leaves the linear depth as cleared, the far plane everywhere.
JAGE_TEST(memory, a_depth_form_the_pack_lacks_leaves_the_linear_depth_as_cleared) {
    const jage::test::QuietDevices quiet;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    const jage::test::TempDir base_tmp_1("memory-pack", false);
    const std::string& base = base_tmp_1.path();
    const std::string pack = p::join(base, "pack"), log = p::join(base, "requests.txt");
    JAGE_CHECK(p::create_directories(pack));
    std::vector<float> drawn;
    {
        Env env;
        if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) { (void)p::remove_directory(base); return; }
        jage::ecs::World world;
        rn::TestScene ts;
        std::string error;
        JAGE_CHECK(rn::build_test_scene(*env.renderer, world, ts, error));
        auto reader = std::make_unique<DepthReader>(*env.device);
        DepthReader* r = reader.get();
        env.renderer->add_feature(std::move(reader));
        sh::set_request_log(log);
        std::vector<std::uint8_t> image;
        JAGE_CHECK(env.renderer->render_to_image(world, rn::test_scene_settings(), image, error) && error.empty());
        sh::set_request_log("");
        drawn = r->depth();
    }
    // every depth form of the frame answers from the pack as a stage that did not compile when the game was built
    std::string text;
    JAGE_CHECK(p::read_text(log, text));
    std::size_t failed = 0;
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        if (line.find("JAGE_FORWARD_DEPTH=1") != std::string::npos && p::write_file(p::join(pack, line.substr(0, line.find('\t')) + ".bin"), sh::failed_entry("the depth form did not compile when the game was built"))) ++failed;
        at = end + 1;
    }
    JAGE_CHECK(failed > 0);
    sh::set_precompiled_directory(pack);
    {
        Env env;
        jage::ecs::World world;
        rn::TestScene ts;
        std::string error;
        JAGE_CHECK(env.ok() && rn::build_test_scene(*env.renderer, world, ts, error));
        auto reader = std::make_unique<DepthReader>(*env.device);
        DepthReader* r = reader.get();
        env.renderer->add_feature(std::move(reader));
        std::vector<std::uint8_t> image;
        JAGE_CHECK(env.renderer->render_to_image(world, rn::test_scene_settings(), image, error));
        const std::vector<float> cleared = r->depth();
        const float far = drawn.empty() ? 0.0f : *std::max_element(drawn.begin(), drawn.end());
        const std::size_t written = static_cast<std::size_t>(std::count_if(cleared.begin(), cleared.end(), [far](float d) { return d != far; }));
        JAGE_CHECK(!cleared.empty() && written == 0);
        std::printf("    %zu depth forms missing, %zu pixels not the far plane %.3f\n", failed, written, static_cast<double>(far));
    }
    sh::set_precompiled_directory("");
    JAGE_CHECK(p::remove_directory(base));
}

// The census makes every forward and sky pipeline the run made in each form a frame binds: a reader that appears in play makes none.
JAGE_TEST(memory, the_census_makes_the_forward_pipelines_in_every_form) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    ShadowKeyErrors key_errors;
    jage::ecs::World world;
    rn::TestScene ts;
    std::string error;
    JAGE_CHECK(rn::build_test_scene(*env.renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> image;
    JAGE_CHECK(env.renderer->render_to_image(world, settings, image, error) && error.empty());
    settings.forward_targets = rn::ForwardTargets::Motion;
    JAGE_CHECK(env.renderer->census(settings, rn::ShaderCensus{}) > 0);
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    for (const rn::ForwardTargets t : {rn::ForwardTargets::Depth, rn::ForwardTargets::Motion}) {
        settings.forward_targets = t;
        JAGE_CHECK(env.renderer->render_to_image(world, settings, image, error) && error.empty());
    }
    const std::vector<std::string> made = made_pipelines();
    jage::rhi::note_objects(false);
    std::size_t forward = 0;
    for (const std::string& n : made) if (n.starts_with("renderer-")) { ++forward; std::printf("    made in play: %s\n", n.c_str()); }
    JAGE_CHECK(forward == 0 && key_errors.count == 0);
}

JAGE_TEST(memory, an_explicit_upscaler_in_a_locked_tier_adds_only_one_sample_motion) {
    const jage::test::QuietDevices quiet;
    std::size_t added[2] = {};
    for (const std::uint8_t samples : {std::uint8_t{1}, std::uint8_t{4}}) {
        Env env;
        if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
        if (!rn::upscaler_refusal(env.device->capabilities(), rn::UpscalerBackend::Fsr).empty()) return;
        rn::RenderSettings settings = small_settings();
        settings.aa_method = rn::AaMethod::None;
        settings.msaa = samples;
        std::string error;
        std::vector<std::uint8_t> image;
        JAGE_CHECK(env.renderer->render_to_image(env.world, settings, image, error) && error.empty());
        rn::ShaderCensus census;
        census.temporal_unlocked = false;
        JAGE_CHECK(env.renderer->census(settings, census) > 0);
        env.renderer->hold_census_form();
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        settings.upscaler = rn::UpscalerBackend::Fsr;
        (void)env.renderer->census(settings, census);
        for (const auto& n : made_pipelines()) if (n.starts_with("renderer-")) ++added[samples == 4 ? 1 : 0];
        (void)jage::rhi::take_noted_objects();
        JAGE_CHECK(env.renderer->render_to_image(env.world, settings, image, error) && error.empty());
        const auto created = made_pipelines();
        jage::rhi::note_objects(false);
        std::size_t missing = 0, kernels = 0;
        for (const auto& name : created) {
            if (name == "renderer-fsr") ++kernels;
            else if (name.starts_with("renderer-") && name != "renderer-post") {
                std::printf("    missed forward pipeline %s\n", name.c_str());
                ++missing;
            }
        }
        std::printf("    %u samples, %zu missing forward pipelines, %zu FSR kernels\n", static_cast<unsigned>(samples), missing, kernels);
        JAGE_CHECK(missing == 0);
        JAGE_CHECK(env.renderer->upscaler_status().active == rn::UpscalerBackend::Fsr);
    }
    std::printf("    added for the upscaler at one and four samples %zu %zu\n", added[0], added[1]);
    JAGE_CHECK(added[0] > 0 && added[1] == added[0]);
}

JAGE_TEST(memory, a_game_can_select_fsr_with_both_player_choices_locked) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    const auto& caps = env.device->capabilities();
    if (!rn::temporal_capable(caps) || !rn::upscaler_refusal(caps, rn::UpscalerBackend::Fsr).empty() || env.renderer->low_profile()) return;
    namespace json = jage::core::json;
    const json::Value project(json::Object{});
    const json::Value game(json::Object{{"render.upscaler", json::Value("fsr")}});
    const json::Value player(json::Object{{"render.upscaler", json::Value("none")}, {"aa.method", json::Value("temporal")}});
    const std::string locks[] = {"aa.method", "render.upscaler"};
    rn::QualityRequest q;
    q.tier = "high";
    q.project_settings = &project;
    q.locked_keys = locks;
    q.player_keys = &player;
    q.capabilities = &caps;
    rn::RenderSettings settings = small_settings();
    settings.msaa = 4;
    settings.aa_method = rn::AaMethod::None;
    std::string error;
    std::vector<std::uint8_t> image;
    JAGE_CHECK(env.renderer->render_to_image(env.world, settings, image, error) && error.empty());
    const auto census = rn::shader_census_from_json(project);
    JAGE_CHECK(env.renderer->census(settings, census) > 0);
    env.renderer->hold_census_form();
    q.game_keys = &game;
    const auto resolved = rn::resolve_quality(q);
    JAGE_CHECK(resolved.settings.upscaler == rn::UpscalerBackend::Fsr && resolved.settings.aa_method != rn::AaMethod::Temporal);
    settings.upscaler = resolved.settings.upscaler;
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    JAGE_CHECK(env.renderer->render_to_image(env.world, settings, image, error) && error.empty());
    const auto made = made_pipelines();
    jage::rhi::note_objects(false);
    std::size_t missing = 0;
    for (const auto& n : made) if (n.starts_with("renderer-") && n != "renderer-post" && n != "renderer-fsr") {
        std::printf("    missed forward pipeline %s\n", n.c_str());
        ++missing;
    }
    JAGE_CHECK(missing == 0 && env.renderer->upscaler_status().active == rn::UpscalerBackend::Fsr);
}

JAGE_TEST(memory, an_unlocked_temporal_method_is_in_the_pack_without_a_temporal_census_frame) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    if (!rn::temporal_capable(env.device->capabilities())) return;
    rn::RenderSettings settings = small_settings();
    settings.aa_method = rn::AaMethod::None;
    settings.msaa = 4;
    std::string error;
    std::vector<std::uint8_t> image;
    JAGE_CHECK(env.renderer->render_to_image(env.world, settings, image, error) && error.empty());
    rn::ShaderCensus census;
    census.temporal_unlocked = true;
    census.content_known = true;  // of a game that has what the frame draws, no other content's pipelines
    census.content_components = {"Camera", "Light", "MeshRenderer"};
    JAGE_CHECK(env.renderer->census(settings, census) > 0);
    env.renderer->hold_census_form();
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    settings.aa_method = rn::AaMethod::Temporal;
    ShadowKeyErrors key_errors;
    JAGE_CHECK(env.renderer->render_to_image(env.world, settings, image, error) && error.empty());
    const std::vector<std::string> made = made_pipelines();
    jage::rhi::note_objects(false);
    std::size_t forward = 0;
    for (const std::string& n : made) if (n.starts_with("renderer-") && n != "renderer-post") { ++forward; std::printf("    temporal pipeline made in play: %s\n", n.c_str()); }
    JAGE_CHECK(env.renderer->stats().aa_method == static_cast<std::uint32_t>(rn::AaMethod::Temporal));
    JAGE_CHECK(forward == 0 && key_errors.count == 0);
}

// The one-sample colour and depth forms, which no temporal frame draws, would show as extra pipelines under MSAA 4: at one sample the base has them.
JAGE_TEST(memory, an_unlocked_temporal_method_adds_only_the_forms_its_frames_draw) {
    const jage::test::QuietDevices quiet;
    std::size_t added[2] = {0, 0};
    for (const std::uint8_t samples : {std::uint8_t{1}, std::uint8_t{4}}) {
        Env env;
        if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
        if (!rn::temporal_capable(env.device->capabilities())) return;
        rn::RenderSettings settings = small_settings();
        settings.aa_method = rn::AaMethod::None;
        settings.msaa = samples;
        std::string error;
        std::vector<std::uint8_t> image;
        JAGE_CHECK(env.renderer->render_to_image(env.world, settings, image, error) && error.empty());
        rn::ShaderCensus census;
        JAGE_CHECK(env.renderer->census(settings, census) > 0);
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        census.temporal_unlocked = true;
        (void)env.renderer->census(settings, census);
        for (const std::string& n : made_pipelines()) if (n.starts_with("renderer-")) ++added[samples == 4 ? 1 : 0];
        jage::rhi::note_objects(false);
    }
    std::printf("    pipelines the unlocked method adds: %zu beside one sample, %zu beside four\n", added[0], added[1]);
    JAGE_CHECK(added[0] > 0 && added[1] == added[0]);
}

// A project with an alpha-clipped shadow caster (layout 0 and a custom packed layout) not drawn during census frames:
// the census lists its generic shadow caster pipelines, so a start that makes the list ahead builds none in play.
JAGE_TEST(memory, the_census_lists_shadow_clip_pipelines_for_alpha_clipped_casters_entering_in_play) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    // A custom packed vertex layout (position + normal + uv0, 32 bytes) registered in MeshStore before census.
    auto make_packed_layout = [] {
        rn::GpuVertexLayout vl;
        vl.stride = 32;
        vl.position = {r::VertexFormat::Float3, 0, true};
        vl.normal = {r::VertexFormat::Float3, 12, true};
        vl.uv0 = {r::VertexFormat::Float2, 24, true};
        return vl;
    };
    auto add_packed_mesh = [&](rn::Renderer& renderer, std::uint64_t id, r::BufferHandle& vb_out) {
        const std::uint32_t lid = renderer.meshes().add_layout(make_packed_layout());
        struct V { float px, py, pz, nx, ny, nz, u, v; };
        static constexpr V verts[4] = {
            {-0.5f, -0.5f, 0, 0, 0, 1, 0, 0}, {0.5f, -0.5f, 0, 0, 0, 1, 1, 0},
            {0.5f, 0.5f, 0, 0, 0, 1, 1, 1}, {-0.5f, 0.5f, 0, 0, 0, 1, 0, 1}};
        static constexpr std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        vb_out = renderer.meshes().upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts), sizeof verts));
        const rn::MeshStore::RuntimeLod lod{idx, 1.0f};
        const std::uint32_t mi = renderer.meshes().set_runtime(0, "clip-packed-quad", vb_out, 4, std::span<const rn::MeshStore::RuntimeLod>(&lod, 1), {-0.5f, -0.5f, -0.1f}, {0.5f, 0.5f, 0.1f});
        renderer.meshes().set_runtime_layout(mi, lid);
        renderer.bind_mesh(id, mi);
        return lid;
    };
    // 1. Census run: no shadow caster drawn in a cascade; alpha-clipped Lit material and custom layout exist in the stores.
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        JAGE_CHECK(renderer.meshes().add_layout(make_packed_layout()) == 1u);
        rn::MaterialAsset clipped;
        clipped.name = "ClipCaster";
        clipped.shader = "Lit";
        clipped.surface.alpha_clip = true;
        clipped.surface.cutoff = 0.5f;
        std::vector<std::string> issues;
        const std::uint32_t m_clip = rn::add_material_asset(renderer.materials(), renderer.textures(), "clip-caster", clipped, {}, issues);
        JAGE_CHECK(m_clip != 0xFFFFFFFFu);
        jage::ecs::World census_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = census_world.create(cam_types);
        census_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        census_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.shadows = true;
        std::vector<std::uint8_t> image;
        JAGE_CHECK(renderer.render_to_image(census_world, settings, image, error) && error.empty());
        JAGE_CHECK(renderer.census(settings, listed_alone()) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    // 2. Play run on a fresh device that knows the list: draw layout-0 and layout-1 alpha-clipped casters in a shadow cascade.
    {
        const std::unique_ptr<ListedDevice> dev = ListedDevice::create("renderer-memory-play", list);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t listed = r::pipeline_list_size(list);
        JAGE_CHECK(listed > 0);
        jage::ecs::World donor;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, donor, ts, error));
        rn::MaterialAsset clipped;
        clipped.name = "ClipCaster";
        clipped.shader = "Lit";
        clipped.surface.alpha_clip = true;
        clipped.surface.cutoff = 0.5f;
        std::vector<std::string> issues;
        const std::uint32_t m_clip = rn::add_material_asset(renderer.materials(), renderer.textures(), "clip-caster", clipped, {}, issues);
        r::BufferHandle packed_vb;
        renderer.bind_mesh(6000, ts.mesh_cube);
        JAGE_CHECK(add_packed_mesh(renderer, 6002, packed_vb) == 1u);
        renderer.bind_material(6001, m_clip);
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = play_world.create(light_types);
        play_world.get<jage::scene::Transform>(sun)->position = {0, 4, 2};
        rn::Light* l = play_world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*l, 1);
        l->shadows = true;
        const jage::ecs::TypeId cube_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity c0 = play_world.create(cube_types);
        play_world.get<jage::scene::Transform>(c0)->position = {-0.8f, 0.5f, -1};
        play_world.get<rn::MeshRenderer>(c0)->mesh.id = 6000;
        play_world.get<rn::MeshRenderer>(c0)->material.id = 6001;
        const jage::ecs::Entity c1 = play_world.create(cube_types);
        play_world.get<jage::scene::Transform>(c1)->position = {0.8f, 0.5f, -1};
        play_world.get<rn::MeshRenderer>(c1)->mesh.id = 6002;
        play_world.get<rn::MeshRenderer>(c1)->material.id = 6001;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.shadows = true;
        std::vector<std::uint8_t> image;
        (void)dev->unlisted();  // what the start made
        ShadowKeyErrors key_errors;
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = dev->unlisted();
        std::size_t shadow_made = 0;
        for (const std::string& n : made) {
            if (n.starts_with("renderer-shadow")) { ++shadow_made; std::printf("    shadow pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    listed %zu pipelines, shadow draws %u, total pipelines built in play: %zu (shadow: %zu, key errors: %d)\n", listed, renderer.stats().shadow_draws, made.size(), shadow_made, key_errors.count);
        if (packed_vb.valid()) dev->destroy(packed_vb);
        JAGE_CHECK(renderer.stats().shadow_draws >= 2 && shadow_made == 0 && key_errors.count == 0);
    }
}

// An impostor not drawn during census frames: the census lists its shadow caster pipeline under impostor_variant(),
// not the raw material record variant, so entering a shadow cascade in play builds no shadow pipeline.
JAGE_TEST(memory, the_census_lists_impostor_shadow_pipelines_with_impostor_variant) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    namespace a = jage::assets;
    a::ImpostorBlob blob;
    blob.settings.frames = 2;
    blob.settings.frame_size = 16;
    blob.frame_width = blob.frame_height = 16;
    blob.atlas_width = blob.atlas_height = blob.atlas_size = 32;
    blob.radius = 1;
    blob.covered_texels = 32 * 32;
    for (std::uint32_t i = 0; i < 32 * 32; ++i) {
        const std::uint8_t px[4] = {200, 100, 50, 255}, n[4] = {255, 128, 128, 255};
        for (int k = 0; k < 4; ++k) { blob.albedo.push_back(px[k]); blob.normal.push_back(n[k]); }
        blob.depth.push_back(128);
    }
    for (std::uint32_t i = 0; i < 16 * 16; ++i) {
        const std::uint8_t s[4] = {0, 128, 0, 255};
        for (int k = 0; k < 4; ++k) blob.surface.push_back(s[k]);
    }
    a::ImpostorTextures textures;
    std::string enc_err;
    JAGE_CHECK(a::encode_impostor_textures(blob, jage::shaders::default_profile(), textures, enc_err));
    // 1. Census run: impostor bound in material store, never drawn in a shadow cascade.
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-impostor-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        const std::uint32_t m_imp = renderer.add_impostor("impostor/census-test", blob, textures);
        JAGE_CHECK(m_imp != 0xFFFFFFFFu);
        jage::ecs::World census_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = census_world.create(cam_types);
        census_world.get<jage::scene::Transform>(cam)->position = {0, 2, 16};
        census_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.shadows = true;
        settings.shadow_levels = 1;
        settings.shadow_distance = 40;
        std::vector<std::uint8_t> image;
        JAGE_CHECK(renderer.render_to_image(census_world, settings, image, error) && error.empty());
        JAGE_CHECK(renderer.census(settings, rn::ShaderCensus{}) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    // 2. Play run on a fresh device: replay list, then draw an impostor casting into a shadow cascade.
    {
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-impostor-play", true);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t replayed = r::replay_pipelines(*dev, list);
        JAGE_CHECK(replayed > 0);
        constexpr std::uint64_t kMesh = 7000, kMat = 7001;
        const std::uint32_t mesh = renderer.meshes().add_primitive("impostor-play/cube", rn::make_cube(1));
        const std::uint32_t m_imp = renderer.add_impostor("impostor/census-test", blob, textures);
        JAGE_CHECK(m_imp != 0xFFFFFFFFu);
        rn::Impostor imp_comp;
        imp_comp.screen_fraction = 1.0f;
        renderer.bind_mesh(kMesh, mesh);
        renderer.bind_material(kMat, renderer.materials().default_material());
        renderer.bind_impostor(rn::impostor_key(kMesh, kMat, imp_comp), m_imp);
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 2, 16};
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = play_world.create(light_types);
        play_world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-50, 30, 0);
        rn::Light* l = play_world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*l, 2);
        l->shadows = true;
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<jage::scene::Transform>(obj)->position = {0, 0.5f, 0};
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = kMesh;
        play_world.get<rn::MeshRenderer>(obj)->material.id = kMat;
        *play_world.get<rn::Impostor>(obj) = imp_comp;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.shadows = true;
        settings.shadow_levels = 1;
        settings.shadow_distance = 40;
        std::vector<std::uint8_t> image;
        r::note_objects(true);
        (void)r::take_noted_objects();
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = made_pipelines();
        r::note_objects(false);
        std::size_t shadow_made = 0;
        for (const std::string& n : made) {
            if (n.starts_with("renderer-shadow")) { ++shadow_made; std::printf("    shadow pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    replayed %zu pipelines, impostor shadow draws %u, total pipelines built in play: %zu (shadow: %zu)\n", replayed, renderer.stats().impostor_shadow_draws, made.size(), shadow_made);
        JAGE_CHECK(renderer.stats().impostor_shadow_draws >= 1 && shadow_made == 0);
    }
}

// Occlusion prepass: an opaque Lit occluder bound in the census but not drawn during census frames has its occlusion
// prepass pipeline listed by material_pass_keys, so entering play with occlusion on builds no renderer-occlusion-prepass.
JAGE_TEST(memory, the_census_lists_occlusion_prepass_pipelines_for_unseen_occluders) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-occ-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (rn::refusal_test::skips(*dev, "culling.occlusion")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::MaterialAsset occ_mat;
        occ_mat.name = "UnseenOccluder";
        occ_mat.shader = "Lit";
        occ_mat.surface.metallic = 0.5f;
        std::vector<std::string> issues;
        JAGE_CHECK(rn::add_material_asset(renderer.materials(), renderer.textures(), "unseen-occluder", occ_mat, {}, issues) != 0xFFFFFFFFu);
        jage::ecs::World census_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = census_world.create(cam_types);
        census_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        census_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.occlusion = rn::Occlusion::On;
        settings.indirect = true;
        std::vector<std::uint8_t> image;
        JAGE_CHECK(renderer.render_to_image(census_world, settings, image, error) && error.empty());
        JAGE_CHECK(renderer.census(settings, rn::ShaderCensus{}) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-occ-play", true);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t replayed = r::replay_pipelines(*dev, list);
        JAGE_CHECK(replayed > 0);
        const std::uint32_t mesh = renderer.meshes().add_primitive("occ-cube", rn::make_cube(1));
        rn::MaterialAsset occ_mat;
        occ_mat.name = "UnseenOccluder";
        occ_mat.shader = "Lit";
        occ_mat.surface.metallic = 0.5f;
        std::vector<std::string> issues;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "unseen-occluder", occ_mat, {}, issues);
        renderer.bind_mesh(8100, mesh);
        renderer.bind_material(8101, mat);
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        play_world.get<rn::Camera>(cam)->occlusion_culling = true;
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<jage::scene::Transform>(obj)->position = {0, 0.5f, -1};
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 8100;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 8101;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.occlusion = rn::Occlusion::On;
        settings.indirect = true;
        std::vector<std::uint8_t> image;
        r::note_objects(true);
        (void)r::take_noted_objects();
        ShadowKeyErrors key_errors;
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = made_pipelines();
        r::note_objects(false);
        std::size_t occ_made = 0;
        for (const std::string& n : made) {
            if (n == "renderer-occlusion-prepass") { ++occ_made; std::printf("    occlusion pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    [occlusion] replayed %zu, prepass draws %u, occlusion built in play: %zu (total: %zu, key errors: %d)\n", replayed, renderer.stats().occlusion_prepass_draws, occ_made, made.size(), key_errors.count);
        JAGE_CHECK(renderer.stats().occlusion_prepass_draws >= 1 && occ_made == 0 && key_errors.count == 0);
    }
}

static void check_unseen_toon(float width, bool transparent) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-outline-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::MaterialAsset toon;
        toon.name = "UnseenToon";
        toon.shader = "Toon";
        toon.surface.outline_width = width;
        if (transparent) toon.surface.surface = rn::SurfaceType::Transparent;
        std::vector<std::string> issues;
        JAGE_CHECK(rn::add_material_asset(renderer.materials(), renderer.textures(), "unseen-toon", toon, {}, issues) != 0xFFFFFFFFu);
        jage::ecs::World census_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = census_world.create(cam_types);
        census_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        census_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        std::vector<std::uint8_t> image;
        JAGE_CHECK(renderer.render_to_image(census_world, settings, image, error) && error.empty());
        JAGE_CHECK(renderer.census(settings, listed_alone()) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        const std::unique_ptr<ListedDevice> dev = ListedDevice::create("renderer-memory-outline-play", list);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t listed = r::pipeline_list_size(list);
        JAGE_CHECK(listed > 0);
        const std::uint32_t mesh = renderer.meshes().add_primitive("toon-cube", rn::make_cube(1));
        rn::MaterialAsset toon;
        toon.name = "UnseenToon";
        toon.shader = "Toon";
        toon.surface.outline_width = 0.05f;
        if (transparent) toon.surface.surface = rn::SurfaceType::Transparent;
        std::vector<std::string> issues;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "unseen-toon", toon, {}, issues);
        renderer.bind_mesh(8200, mesh);
        renderer.bind_material(8201, mat);
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<jage::scene::Transform>(obj)->position = {0, 0.5f, -1};
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 8200;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 8201;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        std::vector<std::uint8_t> image;
        (void)dev->unlisted();  // what the start made
        ShadowKeyErrors key_errors;
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = dev->unlisted();
        std::size_t toon_made = 0;
        for (const std::string& n : made) {
            if (n == "renderer-Toon") { ++toon_made; std::printf("    outline pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    [outline] listed %zu, draws %u, toon built in play: %zu (total: %zu, key errors: %d)\n", listed, renderer.stats().draws, toon_made, made.size(), key_errors.count);
        JAGE_CHECK(renderer.stats().draws >= 2 && renderer.stats().outline_draws == 1 && toon_made == 0 && key_errors.count == 0);
    }
}

JAGE_TEST(memory, the_census_lists_outline_pipelines_for_unseen_toon_materials) {
    check_unseen_toon(0.05f, false);
    check_unseen_toon(0, false);
    check_unseen_toon(0, true);
}

// Motion pass: when motion vectors are enabled in the tier's settings, an unseen material has its kFormMotion pipeline
// listed directly by material_pass_keys without relying on a census frame having drawn it first.
JAGE_TEST(memory, the_census_lists_motion_pipelines_for_unseen_materials_when_velocity_is_enabled) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-motion-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::MaterialAsset mot_mat;
        mot_mat.name = "UnseenMotion";
        mot_mat.shader = "Lit";
        mot_mat.surface.metallic = 0.25f;
        std::vector<std::string> issues;
        JAGE_CHECK(rn::add_material_asset(renderer.materials(), renderer.textures(), "unseen-motion", mot_mat, {}, issues) != 0xFFFFFFFFu);
        rn::RenderSettings settings = small_settings();
        settings.forward_targets = rn::ForwardTargets::Motion;
        // Census directly without drawing a motion frame first; make_material_pipelines alone must list kFormMotion.
        JAGE_CHECK(renderer.census(settings, rn::ShaderCensus{}) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-motion-play", true);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t replayed = r::replay_pipelines(*dev, list);
        JAGE_CHECK(replayed > 0);
        const std::uint32_t mesh = renderer.meshes().add_primitive("mot-cube", rn::make_cube(1));
        rn::MaterialAsset mot_mat;
        mot_mat.name = "UnseenMotion";
        mot_mat.shader = "Lit";
        mot_mat.surface.metallic = 0.25f;
        std::vector<std::string> issues;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "unseen-motion", mot_mat, {}, issues);
        renderer.bind_mesh(8300, mesh);
        renderer.bind_material(8301, mat);
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<jage::scene::Transform>(obj)->position = {0, 0.5f, -1};
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 8300;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 8301;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.forward_targets = rn::ForwardTargets::Motion;
        std::vector<std::uint8_t> image;
        r::note_objects(true);
        (void)r::take_noted_objects();
        ShadowKeyErrors key_errors;
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = made_pipelines();
        r::note_objects(false);
        std::size_t lit_made = 0;
        for (const std::string& n : made) {
            if (n == "renderer-Lit") { ++lit_made; std::printf("    motion pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    [motion] replayed %zu, velocity %d, lit built in play: %zu (total: %zu, key errors: %d)\n", replayed, renderer.stats().velocity ? 1 : 0, lit_made, made.size(), key_errors.count);
        JAGE_CHECK(renderer.stats().velocity && lit_made == 0 && key_errors.count == 0);
    }
}

// Depth-normals layers: when a feature requests rendering layers in its census (even if inactive during the census frame),
// material_pass_keys lists the layers depth-normals pipeline so activating it in play builds no renderer-depth-normals.
JAGE_TEST(memory, the_census_lists_depth_normals_layers_pipelines_for_unseen_materials) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-dn-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::DecalSettings ds;
        ds.technique = rn::DecalSettings::Technique::ScreenSpace;
        ds.decal_layers = true;
        auto feat = std::make_unique<rn::DecalFeature>(ds);
        feat->active = false;  // census reports rendering_layers even when the census frame did not run the feature
        renderer.add_feature(std::move(feat));
        rn::MaterialAsset dn_mat;
        dn_mat.name = "UnseenDnLayers";
        dn_mat.shader = "Lit";
        dn_mat.surface.metallic = 0.75f;
        std::vector<std::string> issues;
        JAGE_CHECK(rn::add_material_asset(renderer.materials(), renderer.textures(), "unseen-dn-layers", dn_mat, {}, issues) != 0xFFFFFFFFu);
        jage::ecs::World census_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = census_world.create(cam_types);
        census_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        census_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        std::vector<std::uint8_t> image;
        JAGE_CHECK(renderer.render_to_image(census_world, settings, image, error) && error.empty());
        JAGE_CHECK(renderer.census(settings, listed_alone()) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        const std::unique_ptr<ListedDevice> dev = ListedDevice::create("renderer-memory-dn-play", list);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t listed = r::pipeline_list_size(list);
        JAGE_CHECK(listed > 0);
        rn::DecalSettings ds;
        ds.technique = rn::DecalSettings::Technique::ScreenSpace;
        ds.decal_layers = true;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(ds));
        const std::uint32_t mesh = renderer.meshes().add_primitive("dn-cube", rn::make_cube(1));
        rn::MaterialAsset dn_mat;
        dn_mat.name = "UnseenDnLayers";
        dn_mat.shader = "Lit";
        dn_mat.surface.metallic = 0.75f;
        std::vector<std::string> issues;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "unseen-dn-layers", dn_mat, {}, issues);
        renderer.bind_mesh(8400, mesh);
        renderer.bind_material(8401, mat);
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<jage::scene::Transform>(obj)->position = {0, 0.5f, -1};
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 8400;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 8401;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        std::vector<std::uint8_t> image;
        (void)dev->unlisted();  // what the start made
        ShadowKeyErrors key_errors;
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = dev->unlisted();
        std::size_t dn_made = 0;
        for (const std::string& n : made) {
            if (n == "renderer-depth-normals") { ++dn_made; std::printf("    depth-normals layers pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    [depth-normals layers] listed %zu, prepass_layers %d, dn built in play: %zu (total: %zu, key errors: %d)\n", listed, renderer.stats().prepass_layers ? 1 : 0, dn_made, made.size(), key_errors.count);
        JAGE_CHECK(renderer.stats().prepass_layers && dn_made == 0 && key_errors.count == 0);
    }
}

// Secondary mesh layout: a second vertex layout registered in MeshStore while census drew the program only at layout 0.
// Both census and creation-time checks read one shared layout set, so drawing layout 1 in play builds no material pipeline.
JAGE_TEST(memory, the_census_lists_material_pipelines_for_secondary_mesh_layouts) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    auto make_packed_layout = [] {
        rn::GpuVertexLayout vl;
        vl.stride = 32;
        vl.position = {r::VertexFormat::Float3, 0, true};
        vl.normal = {r::VertexFormat::Float3, 12, true};
        vl.uv0 = {r::VertexFormat::Float2, 24, true};
        return vl;
    };
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-layout-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        JAGE_CHECK(renderer.meshes().add_layout(make_packed_layout()) == 1u);
        const std::uint32_t cube_mesh = renderer.meshes().add_primitive("layout0-cube", rn::make_cube(1));
        renderer.bind_mesh(8500, cube_mesh);
        renderer.bind_material(8501, renderer.materials().default_material());
        jage::ecs::World census_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = census_world.create(cam_types);
        census_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = census_world.create(obj_types);
        census_world.get<jage::scene::Transform>(obj)->position = {0, 0.5f, -1};
        census_world.get<rn::MeshRenderer>(obj)->mesh.id = 8500;
        census_world.get<rn::MeshRenderer>(obj)->material.id = 8501;
        census_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        std::vector<std::uint8_t> image;
        JAGE_CHECK(renderer.render_to_image(census_world, settings, image, error) && error.empty());
        JAGE_CHECK(renderer.census(settings, listed_alone()) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        const std::unique_ptr<ListedDevice> dev = ListedDevice::create("renderer-memory-layout-play", list);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t listed = r::pipeline_list_size(list);
        JAGE_CHECK(listed > 0);
        const std::uint32_t lid = renderer.meshes().add_layout(make_packed_layout());
        JAGE_CHECK(lid == 1u);
        struct V { float px, py, pz, nx, ny, nz, u, v; };
        static constexpr V verts[4] = {
            {-0.5f, -0.5f, 0, 0, 0, 1, 0, 0}, {0.5f, -0.5f, 0, 0, 0, 1, 1, 0},
            {0.5f, 0.5f, 0, 0, 0, 1, 1, 1}, {-0.5f, 0.5f, 0, 0, 0, 1, 0, 1}};
        static constexpr std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        const r::BufferHandle packed_vb = renderer.meshes().upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts), sizeof verts));
        const rn::MeshStore::RuntimeLod lod{idx, 1.0f};
        const std::uint32_t mi = renderer.meshes().set_runtime(0, "layout1-quad", packed_vb, 4, std::span<const rn::MeshStore::RuntimeLod>(&lod, 1), {-0.5f, -0.5f, -0.1f}, {0.5f, 0.5f, 0.1f});
        renderer.meshes().set_runtime_layout(mi, lid);
        renderer.bind_mesh(8502, mi);
        renderer.bind_material(8501, renderer.materials().default_material());
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<jage::scene::Transform>(obj)->position = {0, 0.5f, -1};
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 8502;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 8501;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        std::vector<std::uint8_t> image;
        (void)dev->unlisted();  // what the start made
        ShadowKeyErrors key_errors;
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = dev->unlisted();
        std::size_t lit_made = 0;
        for (const std::string& n : made) {
            if (n == "renderer-Lit" || n == "renderer-depth-normals") { ++lit_made; std::printf("    layout-1 pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    [layout 1] listed %zu, draws %u, material built in play: %zu (total: %zu, key errors: %d)\n", listed, renderer.stats().draws, lit_made, made.size(), key_errors.count);
        if (packed_vb.valid()) dev->destroy(packed_vb);
        JAGE_CHECK(renderer.stats().draws >= 1 && lit_made == 0 && key_errors.count == 0);
    }
}

// Global pass enumerator: DecalFeature census lists DBuffer, Emissive and ScreenSpace decal pipelines across tier samples.
JAGE_TEST(memory, the_census_lists_decal_pipelines_for_dbuffer_and_screen_space) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    for (const rn::DecalSettings::Technique tech : {rn::DecalSettings::Technique::DBuffer, rn::DecalSettings::Technique::ScreenSpace}) {
        std::vector<std::uint8_t> list;
        rn::DecalSettings ds;
        ds.technique = tech;
        ds.surface_data = rn::DecalSettings::SurfaceData::AlbedoNormalMAOS;
        {
            r::record_pipelines(true);
            std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-decal-census", true);
            if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
            if (!jage::jobs::started()) jage::jobs::start();
            rn::Renderer renderer(*dev);
            std::string error;
            JAGE_CHECK(renderer.init(error) && error.empty());
            renderer.add_feature(std::make_unique<rn::DecalFeature>(ds));
            rn::RenderSettings settings = small_settings();
            settings.msaa = 4;
            JAGE_CHECK(renderer.census(settings, rn::ShaderCensus{}) > 0);
            list = list_of_build(renderer);
            r::record_pipelines(false);
        }
        {
            std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-decal-play", true);
            JAGE_CHECK(dev != nullptr);
            if (!dev) return;
            rn::Renderer renderer(*dev);
            std::string error;
            JAGE_CHECK(renderer.init(error) && error.empty());
            take_forms(renderer, list);
            const std::size_t replayed = r::replay_pipelines(*dev, list);
            JAGE_CHECK(replayed > 0);
            renderer.add_feature(std::make_unique<rn::DecalFeature>(ds));
            const std::uint32_t mesh = renderer.meshes().add_primitive("decal-floor", rn::make_cube(1));
            rn::MaterialAsset floor_mat;
            floor_mat.name = "DecalFloor";
            floor_mat.shader = "Lit";
            std::vector<std::string> issues;
            const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "decal-floor", floor_mat, {}, issues);
            rn::MaterialAsset decal_mat;
            decal_mat.name = "PlayDecal";
            decal_mat.shader = "Decal";
            decal_mat.decal.base_color = {1, 0, 0, 1};
            decal_mat.decal.emission_color = {0.2f, 0.2f, 0.2f, 1};
            const std::uint32_t dmat = rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), "play-decal", decal_mat, {}, issues);
            renderer.bind_mesh(8500, mesh);
            renderer.bind_material(8501, mat);
            renderer.bind_decal_material(8502, dmat);
            jage::ecs::World play_world;
            const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
            const jage::ecs::Entity cam = play_world.create(cam_types);
            play_world.get<jage::scene::Transform>(cam)->position = {0, 2, 4};
            const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const jage::ecs::Entity floor = play_world.create(obj_types);
            play_world.get<jage::scene::Transform>(floor)->position = {0, 0, 0};
            play_world.get<jage::scene::Transform>(floor)->scale = {6, 0.2f, 6};
            play_world.get<rn::MeshRenderer>(floor)->mesh.id = 8500;
            play_world.get<rn::MeshRenderer>(floor)->material.id = 8501;
            const jage::ecs::TypeId proj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::DecalProjector>()};
            const jage::ecs::Entity proj = play_world.create(proj_types);
            play_world.get<jage::scene::Transform>(proj)->position = {0, 0.5f, 0};
            play_world.get<jage::scene::Transform>(proj)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
            play_world.get<rn::DecalProjector>(proj)->material.id = 8502;
            play_world.get<rn::DecalProjector>(proj)->size = {2, 2, 2};
            play_world.advance_tick();
            rn::RenderSettings settings = small_settings();
            settings.msaa = 4;
            std::vector<std::uint8_t> image;
            r::note_objects(true);
            (void)r::take_noted_objects();
            JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
            const std::vector<std::string> made = made_pipelines();
            r::note_objects(false);
            std::size_t decal_made = 0;
            for (const std::string& n : made) {
                if (n.starts_with("renderer-decal-")) { ++decal_made; std::printf("    decal pipeline built in play: %s\n", n.c_str()); }
            }
            const char* label = tech == rn::DecalSettings::Technique::DBuffer ? "dbuffer" : "screen-space";
            std::printf("    [decals %s] replayed %zu, decals %u, decal built in play: %zu\n", label, replayed, renderer.stats().decals, decal_made);
            JAGE_CHECK(renderer.stats().decals >= 1 && decal_made == 0);
        }
    }
}

// Global pass enumerator: census lists skinning compute and skinned velocity pipelines so skinning in play builds none.
JAGE_TEST(memory, the_census_lists_skinning_pipelines) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-skin-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::RenderSettings settings = small_settings();
        JAGE_CHECK(renderer.census(settings, listed_alone()) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        const std::unique_ptr<ListedDevice> dev = ListedDevice::create("renderer-memory-skin-play", list);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t listed = r::pipeline_list_size(list);
        JAGE_CHECK(listed > 0);
        const jage::assets::MeshPrimitive cube = rn::make_cube(1);
        const std::uint32_t mesh = renderer.meshes().add_primitive("skin-cube", cube);
        jage::assets::MeshBlob blob;
        jage::assets::LodLevel lod;
        lod.mesh = cube;
        lod.mesh.joints.assign(lod.mesh.positions.size() * 4, 0);
        lod.mesh.weights.assign(lod.mesh.positions.size() * 4, 0.0f);
        for (std::size_t v = 0; v < lod.mesh.positions.size(); ++v) lod.mesh.weights[v * 4] = 1.0f;
        blob.lods.push_back(std::move(lod));
        const jage::assets::Mat4 inverse_bind[1] = {};
        renderer.bind_mesh(8600, mesh);
        JAGE_CHECK(renderer.bind_skin(8600, blob, inverse_bind));
        renderer.bind_material(8601, renderer.materials().default_material());
        renderer.set_pose_source([](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) { if (bones.empty()) return false; bones[0] = rn::Mat4::translation(0.1f, 0, 0); return true; });
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::SkinnedMesh>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 8600;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 8601;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        std::vector<std::uint8_t> image;
        (void)dev->unlisted();  // what the start made
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = dev->unlisted();
        std::size_t skin_made = 0;
        for (const std::string& n : made) {
            if (n == "renderer-skinning" || n == "renderer-skinned-velocity") { ++skin_made; std::printf("    skinning pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    [skinning] listed %zu, dispatches %u, skin built in play: %zu\n", listed, renderer.skin_stats().dispatches, skin_made);
        JAGE_CHECK(renderer.skin_stats().dispatches >= 1 && skin_made == 0);
    }
}

// The census of a GL pack on a host without vertex capture (TargetLimits::Gles30): the skinning capture pipeline enters the list unmade
// with its vertex entry, and no compute skinning pipeline does.
JAGE_TEST(memory, a_gles30_census_lists_the_skinning_capture_pipeline) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    r::record_pipelines(true);
    r::DeviceDesc dd;
    dd.prefer_native = true;
    dd.name = "renderer-memory-gles30-census";
    dd.target_limits = r::TargetLimits::Gles30;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (dev != nullptr && dev->capabilities().backend == r::Backend::Null) dev.reset();
    if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
    if (!jage::jobs::started()) jage::jobs::start();
    const r::Capabilities& caps = dev->capabilities();
    JAGE_CHECK(!caps.compute && !caps.compute_buffers && (caps.vertex_capture || caps.vertex_capture_described));
    std::vector<std::uint8_t> list;
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::RenderSettings settings = small_settings();
        JAGE_CHECK(renderer.census(settings, rn::ShaderCensus{}) > 0);
        list = r::recorded_pipelines();
    }
    r::record_pipelines(false);
    std::size_t capture = 0, compute_skin = 0;
    for (const r::ListedPipeline& p : r::describe_pipeline_list(list)) {
        if (!p.compute && p.first_entry == "vsSkin" && p.second_key == 0) ++capture;
        if (p.compute && p.first_entry == "csSkin") ++compute_skin;
    }
    std::printf("    gles30 census: %zu capture pipelines with vsSkin, %zu compute skinning pipelines\n", capture, compute_skin);
    JAGE_CHECK(capture == 1 && compute_skin == 0);
}

// A gles30 census requests no depth_resolve.slang shader or R32F resolve pipeline, while vulkan-core keeps it.
JAGE_TEST(memory, a_gles30_census_omits_msaa_depth_resolve_while_vulkan_core_keeps_it) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    const jage::test::TempDir dir("memory-depth-resolve-census");
    auto run_for = [&](r::TargetLimits limits, const char* tag, std::size_t& req_hits, std::size_t& pipe_hits, bool& supported) -> bool {
        req_hits = pipe_hits = 0;
        supported = false;
        const std::string log = p::join(dir.path(), std::string(tag) + ".log");
        r::record_pipelines(true);
        r::DeviceDesc dd;
        dd.prefer_native = true;
        const std::string dev_name = std::string("renderer-memory-depth-resolve-") + tag;
        dd.name = dev_name;
        dd.target_limits = limits;
        std::unique_ptr<r::Device> dev = r::create_device(dd);
        if (dev != nullptr && dev->capabilities().backend == r::Backend::Null) dev.reset();
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return false; }
        if (!jage::jobs::started()) jage::jobs::start();
        const r::Capabilities& caps = dev->capabilities();
        supported = rn::msaa_depth_resolve_capable(caps) && dev->supports_format(r::Format::R32Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
        std::vector<std::uint8_t> list;
        sh::set_request_log(log);
        {
            rn::Renderer renderer(*dev);
            std::string error;
            JAGE_CHECK(renderer.init(error) && error.empty());
            rn::RenderSettings settings = small_settings();
            JAGE_CHECK(renderer.census(settings, rn::ShaderCensus{}) > 0);
            list = r::recorded_pipelines();
        }
        sh::set_request_log("");
        r::record_pipelines(false);
        std::string text;
        if (p::read_text(log, text)) {
            for (std::size_t at = 0; (at = text.find("depth_resolve.slang", at)) != std::string::npos; at += 19) ++req_hits;
        }
        for (const r::ListedPipeline& lp : r::describe_pipeline_list(list)) {
            if (!lp.compute && lp.second_entry == "fsResolveLinearDepth") ++pipe_hits;
        }
        return true;
    };
    std::size_t gl_req = 0, gl_pipe = 0, vk_req = 0, vk_pipe = 0;
    bool gl_supported = false, vk_supported = false;
    if (!run_for(r::TargetLimits::Gles30, "gles30", gl_req, gl_pipe, gl_supported)) return;
    if (!run_for(r::TargetLimits::VulkanCore, "vulkan-core", vk_req, vk_pipe, vk_supported)) return;
    std::printf("    gles30 census: %zu depth_resolve requests, %zu resolve pipelines; vulkan-core: %zu requests, %zu pipelines\n", gl_req, gl_pipe, vk_req, vk_pipe);
    JAGE_CHECK(!gl_supported && gl_req == 0 && gl_pipe == 0);
    if (vk_supported) JAGE_CHECK(vk_req > 0 && vk_pipe == 1);
}

// Bug: every device of texture slots kept the hardware resolve of the R32F linear depth, which WebGPU refuses; the GL classes keep theirs.
JAGE_TEST(memory, webgpu_resolves_the_multisampled_linear_depth_by_a_pass_and_the_gl_classes_do_not) {
    namespace r = jage::rhi;
    const auto capable = [](r::DeviceClass cls) {
        r::Capabilities caps;
        r::apply_class_capabilities(caps, cls, {});
        return rn::msaa_depth_resolve_capable(caps);
    };
    JAGE_CHECK(capable(r::DeviceClass::WebGpu) && capable(r::DeviceClass::Heap) && capable(r::DeviceClass::Vk11));
    JAGE_CHECK(!capable(r::DeviceClass::Gl30) && !capable(r::DeviceClass::Gl31) && !capable(r::DeviceClass::Gl32));
}

// Global pass enumerator: census lists camera background and skybox pipelines across tier sample counts and forward forms.
JAGE_TEST(memory, the_census_lists_camera_background_and_skybox_pipelines) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-bg-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::RenderSettings settings = small_settings();
        settings.msaa = 4;
        settings.forward_targets = rn::ForwardTargets::Motion;
        JAGE_CHECK(renderer.census(settings, rn::ShaderCensus{}) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-bg-play", true);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t replayed = r::replay_pipelines(*dev, list);
        JAGE_CHECK(replayed > 0);
        struct ClearBg { ~ClearBg() { rn::register_camera_background_source(nullptr); } } clear_bg;
        rn::register_camera_background_source([](jage::ecs::World&, jage::ecs::Entity, rn::CameraBackground& out) {
            static const std::uint8_t kGrey[16] = {128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128};
            out.width = 4; out.height = 4; out.image = 1;
            out.luminance = kGrey;
            return true;
        });
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.forward_targets = rn::ForwardTargets::Motion;
        std::vector<std::uint8_t> image;
        r::note_objects(true);
        (void)r::take_noted_objects();
        for (const std::uint32_t msaa : {1u, 4u}) {
            settings.msaa = msaa;
            JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        }
        rn::register_camera_background_source(nullptr);
        for (const std::uint32_t msaa : {1u, 4u}) {
            settings.msaa = msaa;
            JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        }
        const std::vector<std::string> made = made_pipelines();
        r::note_objects(false);
        std::size_t bg_sky_made = 0;
        for (const std::string& n : made) {
            if (n == "renderer-camera-background" || n == "renderer-skybox") { ++bg_sky_made; std::printf("    bg/skybox pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    [bg/skybox] replayed %zu, bg frames %llu, bg/skybox built in play: %zu\n", replayed, static_cast<unsigned long long>(renderer.background_stats().frames), bg_sky_made);
        JAGE_CHECK(renderer.background_stats().frames >= 2 && bg_sky_made == 0);
    }
}

// Global pass enumerator: AmbientOcclusionFeature, FullscreenFeature and depth pyramid pipelines are listed in census.
JAGE_TEST(memory, the_census_lists_post_feature_and_ao_pipelines) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    rn::FullscreenFeatureDesc fsd;
    fsd.name = "test-copy-alpha";
    fsd.shader = "scene_copy.slang";
    fsd.entry = "fsCopy";
    fsd.event = rn::RenderPassEvent::AfterRenderingOpaques;
    fsd.blend = true;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-post-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::AmbientOcclusionSettings ao;
        ao.temporal = false;
        renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
        renderer.add_feature(std::make_unique<rn::FullscreenFeature>(fsd));
        rn::RenderSettings settings = small_settings();
        settings.msaa = 4;
        JAGE_CHECK(renderer.census(settings, listed_alone()) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        const std::unique_ptr<ListedDevice> dev = ListedDevice::create("renderer-memory-post-play", list);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t listed = r::pipeline_list_size(list);
        JAGE_CHECK(listed > 0);
        rn::AmbientOcclusionSettings ao;
        ao.temporal = false;
        renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
        renderer.add_feature(std::make_unique<rn::FullscreenFeature>(fsd));
        const std::uint32_t mesh = renderer.meshes().add_primitive("ao-cube", rn::make_cube(1));
        renderer.bind_mesh(8700, mesh);
        renderer.bind_material(8701, renderer.materials().default_material());
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 8700;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 8701;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.msaa = 4;
        std::vector<std::uint8_t> image;
        (void)dev->unlisted();  // what the start made
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = dev->unlisted();
        std::size_t post_made = 0;
        for (const std::string& n : made) {
            if (n.starts_with("fullscreen-") || n.starts_with("renderer-depth-pyramid-")) { ++post_made; std::printf("    post/pyramid pipeline built in play: %s\n", n.c_str()); }
        }
        std::printf("    [post/ao] listed %zu, feature passes %u, post/pyramid built in play: %zu\n", listed, renderer.stats().feature_passes, post_made);
        JAGE_CHECK(renderer.stats().feature_passes >= 2 && post_made == 0);
    }
}

// Global pass enumerator: census lists sky tables, scene clipmap and GPU cull compute pipelines.
JAGE_TEST(memory, the_census_lists_sky_table_clipmap_and_gpu_cull_pipelines) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-compute-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::RenderSettings settings = small_settings();
        settings.indirect = true;
        settings.cull_stage = rn::CullStage::Gpu;
        settings.scene_clipmap = rn::SceneClipmapTier::Low;
        settings.dynamic_gi = true;
        JAGE_CHECK(renderer.census(settings, rn::ShaderCensus{}) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-compute-play", true);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t replayed = r::replay_pipelines(*dev, list);
        JAGE_CHECK(replayed > 0);
        const std::uint32_t mesh = renderer.meshes().add_primitive("cull-cube", rn::make_cube(1));
        renderer.bind_mesh(8800, mesh);
        renderer.bind_material(8801, renderer.materials().default_material());
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 8800;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 8801;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.indirect = true;
        settings.cull_stage = rn::CullStage::Gpu;
        settings.scene_clipmap = rn::SceneClipmapTier::Low;
        settings.dynamic_gi = true;
        std::vector<std::uint8_t> image;
        r::note_objects(true);
        (void)r::take_noted_objects();
        JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        const std::vector<std::string> made = made_pipelines();
        r::note_objects(false);
        std::size_t compute_made = 0;
        for (const std::string& n : made) {
            if (n.find("sky-tables") != std::string::npos || n.starts_with("cs") || n.starts_with("cull_")) {
                ++compute_made;
                std::printf("    compute pipeline built in play: %s\n", n.c_str());
            }
        }
        std::printf("    [sky/clipmap/cull] replayed %zu, gpu_cull %d, compute built in play: %zu\n", replayed, renderer.stats().gpu_cull ? 1 : 0, compute_made);
        // a device without the GPU stage culls on the CPU and still builds no compute pipeline in play
        const std::string refused = rn::feature_refusal(dev->capabilities(), "culling.stage");
        if (!refused.empty()) std::printf("    %s: the off state, nothing built in play\n", refused.c_str());
        JAGE_CHECK(renderer.stats().gpu_cull == refused.empty() && compute_made == 0);
    }
}

// Global pass enumerator: census covers every device-supported MSAA count (1, 2, 4, 8) independent of the tier's msaa,
// so raising or lowering aa.msaa at run time builds 0 global pipelines in play.
JAGE_TEST(memory, the_census_lists_global_pipelines_for_every_supported_msaa_count) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    std::uint32_t max_msaa = 1, census_msaa = 1;
    rn::FullscreenFeatureDesc fsd;
    fsd.name = "test-msaa-copy";
    fsd.shader = "scene_copy.slang";
    fsd.entry = "fsCopy";
    fsd.event = rn::RenderPassEvent::AfterRenderingOpaques;
    fsd.blend = true;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-msaa-census", true);
        if (!jage::test::require_graphics_device(dev, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        max_msaa = r::supported_samples(dev->capabilities(), 8);
        census_msaa = max_msaa >= 8 ? 4u : (max_msaa >= 4 ? 2u : 1u);
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        renderer.add_feature(std::make_unique<rn::FullscreenFeature>(fsd));
        rn::RenderSettings settings = small_settings();
        settings.msaa = census_msaa;
        settings.forward_targets = rn::ForwardTargets::Motion;
        JAGE_CHECK(renderer.census(settings, listed_alone()) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }
    {
        const std::unique_ptr<ListedDevice> dev = ListedDevice::create("renderer-memory-msaa-play", list);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        const std::size_t listed = r::pipeline_list_size(list);
        JAGE_CHECK(listed > 0);
        renderer.add_feature(std::make_unique<rn::FullscreenFeature>(fsd));
        struct ClearBg { ~ClearBg() { rn::register_camera_background_source(nullptr); } } clear_bg;
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        play_world.get<rn::Camera>(cam)->msaa = 8;
        play_world.advance_tick();
        rn::RenderSettings settings = small_settings();
        settings.forward_targets = rn::ForwardTargets::Motion;
        std::vector<std::uint8_t> image;
        (void)dev->unlisted();  // what the start made
        for (const std::uint32_t play_msaa : {8u, 2u}) {
            settings.msaa = play_msaa;
            rn::register_camera_background_source([](jage::ecs::World&, jage::ecs::Entity, rn::CameraBackground& out) {
                static const std::uint8_t kGrey[16] = {128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128};
                out.width = 4; out.height = 4; out.image = 1;
                out.luminance = kGrey;
                return true;
            });
            JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
            rn::register_camera_background_source(nullptr);
            JAGE_CHECK(renderer.render_to_image(play_world, settings, image, error) && error.empty());
        }
        const std::vector<std::string> made = dev->unlisted();
        std::size_t global_made = 0;
        for (const std::string& n : made) {
            if (n == "renderer-camera-background" || n == "renderer-skybox" || n.starts_with("fullscreen-")) {
                ++global_made;
                std::printf("    msaa global pipeline built in play: %s\n", n.c_str());
            }
        }
        std::printf("    [msaa-all-counts] device max_msaa %u, census_msaa %u, played 8 (eff %u) and 2, listed %zu, global built in play: %zu\n",
                    max_msaa, census_msaa, max_msaa, listed, global_made);
        JAGE_CHECK(global_made == 0);
    }
}

namespace {
// The native device, counting the query pools alive.
class QueryPoolCountingDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    QueryPoolCountingDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "query-pool-counting"), caps_(std::move(caps)) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    jage::rhi::QueryPoolHandle create_query_pool(std::uint32_t n) override {
        const jage::rhi::QueryPoolHandle h = ForwardingDevice::create_query_pool(n);
        if (h.valid()) { ++alive; ++made; }
        return h;
    }
    void destroy(jage::rhi::QueryPoolHandle h) override { --alive; ForwardingDevice::destroy(h); }
    using ForwardingDevice::destroy;
    int alive = 0, made = 0;

private:
    jage::rhi::Capabilities caps_;
};
}  // namespace

// The skinning pass takes GPU timestamps only while a profiler consumer is attached: no query pool without one, none left after it detaches.
JAGE_TEST(memory, skinning_makes_no_query_pool_without_a_profiler_consumer) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> native = jage::test::try_create_native_device("renderer-memory-skin-timing", true);
    if (!jage::test::require_graphics_device(native, "renderer memory")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    JAGE_CHECK(jage::core::profiler_consumers() == 0);
    const r::Capabilities caps = native->capabilities();
    QueryPoolCountingDevice dev(std::move(native), caps);
    {
        rn::Renderer renderer(dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        const jage::assets::MeshPrimitive cube = rn::make_cube(1);
        const std::uint32_t mesh = renderer.meshes().add_primitive("skin-cube", cube);
        jage::assets::MeshBlob blob;
        jage::assets::LodLevel lod;
        lod.mesh = cube;
        lod.mesh.joints.assign(lod.mesh.positions.size() * 4, 0);
        lod.mesh.weights.assign(lod.mesh.positions.size() * 4, 0.0f);
        for (std::size_t v = 0; v < lod.mesh.positions.size(); ++v) lod.mesh.weights[v * 4] = 1.0f;
        blob.lods.push_back(std::move(lod));
        const jage::assets::Mat4 inverse_bind[1] = {};
        renderer.bind_mesh(8700, mesh);
        JAGE_CHECK(renderer.bind_skin(8700, blob, inverse_bind));
        renderer.bind_material(8701, renderer.materials().default_material());
        renderer.set_pose_source([](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) { if (bones.empty()) return false; bones[0] = rn::Mat4::translation(0.1f, 0, 0); return true; });
        jage::ecs::World world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(cam_types);
        world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const rn::RenderSettings settings = small_settings();
        std::vector<std::uint8_t> image;
        const auto frames = [&](int n) {
            for (int i = 0; i < n; ++i) {
                world.advance_tick();
                JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && error.empty());
            }
        };
        // what the frame times without skinning (the sky tables' own graph), then the skinned cube beside it
        frames(3);
        const int made = dev.made, alive = dev.alive;
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::SkinnedMesh>()};
        const jage::ecs::Entity obj = world.create(obj_types);
        world.get<rn::MeshRenderer>(obj)->mesh.id = 8700;
        world.get<rn::MeshRenderer>(obj)->material.id = 8701;
        // the GPU time is a measurement or absent: no skin-gpu-ns sample and no gpu_ns in a frame nobody timed
        const auto untimed = [&](const char* when) {
            const std::int64_t sample = jage::core::latest_value("skin-gpu-ns", true);
            std::printf("    %s: skin-gpu-ns %lld (-1: none), gpu_ns %lld\n", when, static_cast<long long>(sample), static_cast<long long>(renderer.skin_stats().gpu_ns));
            JAGE_CHECK(sample == -1 && renderer.skin_stats().gpu_ns == 0 && !renderer.skin_stats().gpu_measured);
        };
        jage::core::reset();
        frames(3);
        std::printf("    without a consumer: %u dispatches, %d query pools made by the skinned frames (%d before them)\n", renderer.skin_stats().dispatches, dev.made - made, made);
        JAGE_CHECK(renderer.skin_stats().dispatches >= 1 && dev.made == made && renderer.skin_stats().timed_frames == 0);
        untimed("before any consumer");
        {
            const jage::core::ProfilerConsumer consumer;
            frames(4);
            std::printf("    with a consumer: %d query pools made, %d alive, %llu skinning frames timed\n", dev.made - made, dev.alive, static_cast<unsigned long long>(renderer.skin_stats().timed_frames));
            if (caps.timestamps) JAGE_CHECK(dev.alive > alive && renderer.skin_stats().timed_frames >= 1 && jage::core::latest_value("skin-gpu-ns", true) >= 0 && renderer.skin_stats().gpu_measured);
            else std::printf("    the device takes no timestamps: nothing to time\n");
        }
        jage::core::reset();
        frames(1);
        std::printf("    after the consumer detached: %d query pools alive, %d without skinning\n", dev.alive, alive);
        JAGE_CHECK(dev.alive == alive);
        untimed("after the consumer detached");
        // jage play's GPU time options time the pass without a consumer
        renderer.time_skinning(true);
        frames(4);
        std::printf("    timed by the renderer's switch: %d query pools alive, gpu_measured %d\n", dev.alive, renderer.skin_stats().gpu_measured ? 1 : 0);
        if (caps.timestamps) JAGE_CHECK(dev.alive > alive && renderer.skin_stats().gpu_measured);
        renderer.time_skinning(false);
        jage::core::reset();
        frames(1);
        JAGE_CHECK(dev.alive == alive);
        untimed("after the switch went off");
    }
    dev.wait_idle();
}

namespace {
// The atlas side as the shadow pass found it before: packing the views at every power of two from 256 until they fit.
bool reference_pack(std::vector<rn::ShadowView> views, std::uint32_t side) {
    std::vector<std::size_t> order(views.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return views[a].size > views[b].size; });
    std::uint64_t cursor = 0;
    for (const std::size_t i : order) {
        const std::uint64_t size = views[i].size;
        if (size == 0 || size > side || cursor + size * size > static_cast<std::uint64_t>(side) * side) return false;
        cursor += size * size;
    }
    return true;
}
std::uint32_t reference_side(const std::vector<rn::ShadowView>& views, std::uint32_t atlas) {
    std::uint32_t needed = 256;
    while (needed < atlas && !reference_pack(views, needed)) needed *= 2;
    return std::min(needed, atlas);
}
}  // namespace

// The atlas side computed from the tile sizes equals the packing loop's, over the views the shadow pass makes (cascades, spot and point
// lights at every tile level, every cap) and the limits (no view, an empty tile, a tile over the cap), and allocates nothing.
JAGE_TEST(memory, the_shadow_atlas_side_equals_the_packing_loops_without_packing) {
    const jage::test::QuietDevices quiet;
    namespace sa = rn::shadow_atlas;
    const std::uint32_t caps[] = {128, 256, 512, 1024, 2048, 4096, 8192, 16384};
    std::size_t cases = 0, differ = 0, fit_differ = 0;
    std::uint64_t allocations = 0;
    std::uint32_t seed = 12345;
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    const auto check = [&](const std::vector<rn::ShadowView>& views, std::uint32_t cap) {
        ++cases;
        jage::test_alloc::start();
        const std::uint32_t side = sa::side(views, cap, false);
        allocations += jage::test_alloc::stop().thread_count;
        const std::uint32_t want = reference_side(views, cap);
        if (side != want && differ++ < 5) std::printf("    %zu views, cap %u: side %u, the loop's %u\n", views.size(), cap, side, want);
        for (std::uint32_t s = 128; s <= 32768; s *= 2) {
            jage::test_alloc::start();
            const bool fits = sa::fits(views, s);
            allocations += jage::test_alloc::stop().thread_count;
            if (fits != reference_pack(views, s)) ++fit_differ;
        }
    };
    for (const std::uint32_t cap : caps) {
        for (std::uint32_t cascades = 0; cascades <= 4; ++cascades) {
            for (int form = 0; form < 3; ++form) {  // quarter tiles, the first doubled, the sun floor
                if (form == 2 && cascades > 2) continue;
                for (std::uint32_t spots = 0; spots <= 8; ++spots) {
                    for (std::uint32_t points = 0; points <= 4; ++points) {
                        for (std::uint32_t level = 0; level <= 4; ++level) {  // 4: each light its own level from 0 to 3
                            std::vector<rn::ShadowView> views;
                            for (std::uint32_t c = 0; c < cascades; ++c) {
                                rn::ShadowView v;
                                v.size = form == 2 ? std::min(rn::kSunShadowFloorTexels, cap / 2) : form == 1 && c == 0 ? cap / 2 : cap / 4;
                                views.push_back(v);
                            }
                            for (std::uint32_t i = 0; i < spots + points; ++i) {
                                const std::uint32_t l = level == 4 ? next() % 4 : level;
                                rn::ShadowView v;
                                v.kind = i < spots ? 2 : 1;
                                v.size = (cap / 8) >> l;
                                for (int f = 0; f < (i < spots ? 1 : 6); ++f) views.push_back(v);
                            }
                            check(views, cap);
                        }
                    }
                }
            }
        }
        check({}, cap);
        std::vector<rn::ShadowView> limits(3);
        limits[0].size = cap / 4;
        limits[1].size = 0;
        limits[2].size = 1;
        check(limits, cap);
        limits[1].size = cap * 2;
        check(limits, cap);
        limits[1].size = cap;
        check(limits, cap);
        for (int r = 0; r < 200; ++r) {  // tiles of any power of two up to the cap, also of more area than the cap's
            std::vector<rn::ShadowView> any(1 + next() % 40);
            for (rn::ShadowView& v : any) v.size = 1u << (next() % 15);
            check(any, cap);
        }
    }
    std::printf("    %zu cases: %zu sides and %zu fits differ from the loop's, %llu allocations\n", cases, differ, fit_differ, static_cast<unsigned long long>(allocations));
    JAGE_CHECK(differ == 0 && fit_differ == 0);
    if (jage::test_alloc::counts()) JAGE_CHECK(allocations == 0);
    else std::printf("    allocations not counted: %s\n", jage::test_alloc::not_counted());
}

// CPU-only census derives Lit texture variant bits without uploading textures; when a resolved texture fails at GPU bind,
// non-zero fallback textures fill the slots so handle 0 is never sampled and 0 pipelines are built in play.
JAGE_TEST(memory, census_texture_variant_flags_match_gpu_bind_and_fallback_textures_avoid_handle_zero) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    rn::MaterialAsset asset;
    asset.shader = "Lit";
    asset.textures["_BumpMap"] = "textures/missing_normal.png";
    asset.textures["_MetallicGlossMap"] = "textures/missing_metal.png";
    asset.textures["_ParallaxMap"] = "textures/missing_parallax.png";
    asset.textures["_DetailAlbedoMap"] = "textures/missing_detail_albedo.png";
    const rn::MaterialTextureResolver resolves = [](const std::string& ref) { return !ref.empty(); };
    const rn::MaterialTextureLoader failing_load = [](const std::string&, jage::assets::Image&) { return false; };
    std::vector<std::uint8_t> recorded;
    std::uint32_t census_bits = 0;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-texvar-census", true);
        if (!jage::test::require_graphics_device(dev, "census texture variant flags")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        const std::size_t tex_before = renderer.textures().count();
        std::vector<std::string> issues;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "census/normal-metal", asset, failing_load, issues, {}, {}, {}, false, resolves, true);
        JAGE_CHECK(renderer.textures().count() == tex_before);
        const rn::GpuMaterial* rec = renderer.materials().record(mat);
        JAGE_CHECK(rec != nullptr && rec->bump_map == 0 && rec->metallic_gloss_map == 0 && rec->parallax_map == 0 && rec->detail_albedo_map == 0);
        census_bits = rn::lit_material_bits(*rec);
        const std::uint32_t want_bits = rn::kLitNormalMap | rn::kLitMaps | rn::kLitParallax | rn::kLitDetail;
        JAGE_CHECK((census_bits & want_bits) == want_bits);
        JAGE_CHECK(renderer.census(small_settings(), listed_alone()) > 0);
        recorded = list_of_build(renderer);
        r::record_pipelines(false);
        JAGE_CHECK(!recorded.empty());
    }
    {
        const std::unique_ptr<ListedDevice> dev = ListedDevice::create("renderer-memory-texvar-play", recorded);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, recorded);
        const std::size_t listed = r::pipeline_list_size(recorded);
        JAGE_CHECK(listed > 0);
        std::vector<std::string> issues;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "play/normal-metal", asset, failing_load, issues, {}, {}, {}, false, resolves, false);
        const rn::GpuMaterial* rec = renderer.materials().record(mat);
        const std::uint32_t flat_n = renderer.textures().fallback_flat_normal();
        const std::uint32_t white = renderer.textures().fallback_white();
        const std::uint32_t grey = renderer.textures().fallback_mid_grey();
        JAGE_CHECK(flat_n != 0 && white != 0 && grey != 0 && grey != white && grey != flat_n);
        JAGE_CHECK(rec != nullptr && rec->bump_map == flat_n && rec->metallic_gloss_map == white);
        JAGE_CHECK(rec->parallax_map == grey && rec->detail_albedo_map == grey);
        JAGE_CHECK(rn::lit_material_bits(*rec) == census_bits);
        const std::uint32_t mesh = renderer.meshes().add_primitive("box", rn::make_cube(1));
        renderer.bind_mesh(9100, mesh);
        renderer.bind_material(9101, mat);
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 9100;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 9101;
        play_world.advance_tick();
        std::vector<std::uint8_t> image;
        ShadowKeyErrors key_errors;
        (void)dev->unlisted();  // what the start made
        JAGE_CHECK(renderer.render_to_image(play_world, small_settings(), image, error) && error.empty());
        const std::vector<std::string> made = dev->unlisted();
        std::printf("    [texture-variant-fallback] listed %zu, built in play: %zu, key errors: %d\n", listed, made.size(), key_errors.count);
        JAGE_CHECK(made.empty() && key_errors.count == 0);
    }
}

// set_census_material_layouts governs both census pipeline enumeration and creation-time key checks for secondary layouts.
JAGE_TEST(memory, set_census_material_layouts_governs_census_and_creation_checks) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    auto make_packed_layout = [] {
        rn::GpuVertexLayout vl;
        vl.stride = 32;
        vl.position = {r::VertexFormat::Float3, 0, true};
        vl.normal = {r::VertexFormat::Float3, 12, true};
        vl.uv0 = {r::VertexFormat::Float2, 24, true};
        return vl;
    };
    std::vector<std::uint8_t> recorded;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-setlay-census", true);
        if (!jage::test::require_graphics_device(dev, "set_census_material_layouts")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        const std::uint32_t layout1 = renderer.meshes().add_layout(make_packed_layout());
        JAGE_CHECK(layout1 == 1);
        rn::GpuMaterial m0{}, m1{};
        m1.base_color[0] = 0.25f;
        const std::uint32_t mat0 = renderer.materials().add("census/layout-0", m0, "Lit", false, false);
        const std::uint32_t mat1 = renderer.materials().add("census/layout-0-1", m1, "Lit", false, false);
        const std::array<std::uint32_t, 1> only0{0u};
        const std::array<std::uint32_t, 2> both{0u, layout1};
        renderer.set_census_material_layouts(mat0, only0);
        renderer.set_census_material_layouts(mat1, both);
        JAGE_CHECK(renderer.census(small_settings(), listed_alone()) > 0);
        recorded = list_of_build(renderer);
        r::record_pipelines(false);
        JAGE_CHECK(!recorded.empty());
    }
    {
        const std::unique_ptr<ListedDevice> dev = ListedDevice::create("renderer-memory-setlay-play", recorded);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, recorded);
        const std::size_t listed = r::pipeline_list_size(recorded);
        JAGE_CHECK(listed > 0);
        const std::uint32_t layout1 = renderer.meshes().add_layout(make_packed_layout());
        JAGE_CHECK(layout1 == 1);
        rn::GpuMaterial m1{};
        m1.base_color[0] = 0.25f;
        const std::uint32_t mat1 = renderer.materials().add("play/layout-0-1", m1, "Lit", false, false);
        const std::array<std::uint32_t, 2> both{0u, layout1};
        renderer.set_census_material_layouts(mat1, both);
        struct V { float px, py, pz, nx, ny, nz, u, v; };
        static constexpr V verts[4] = {
            {-0.5f, -0.5f, 0, 0, 0, 1, 0, 0}, {0.5f, -0.5f, 0, 0, 0, 1, 1, 0},
            {0.5f, 0.5f, 0, 0, 0, 1, 1, 1}, {-0.5f, 0.5f, 0, 0, 0, 1, 0, 1}};
        static constexpr std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        const r::BufferHandle vb = renderer.meshes().upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts), sizeof verts));
        const rn::MeshStore::RuntimeLod lod{idx, 1.0f};
        const std::uint32_t mesh = renderer.meshes().set_runtime(0, "alt-quad", vb, 4, std::span<const rn::MeshStore::RuntimeLod>(&lod, 1), {-0.5f, -0.5f, -0.1f}, {0.5f, 0.5f, 0.1f});
        renderer.meshes().set_runtime_layout(mesh, layout1);
        renderer.bind_mesh(9200, mesh);
        renderer.bind_material(9201, mat1);
        jage::ecs::World play_world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = play_world.create(cam_types);
        play_world.get<jage::scene::Transform>(cam)->position = {0, 0.5f, 3};
        const jage::ecs::TypeId obj_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity obj = play_world.create(obj_types);
        play_world.get<rn::MeshRenderer>(obj)->mesh.id = 9200;
        play_world.get<rn::MeshRenderer>(obj)->material.id = 9201;
        play_world.advance_tick();
        std::vector<std::uint8_t> image;
        ShadowKeyErrors key_errors;
        (void)dev->unlisted();  // what the start made
        JAGE_CHECK(renderer.render_to_image(play_world, small_settings(), image, error) && error.empty());
        const std::vector<std::string> made = dev->unlisted();
        if (vb.valid()) dev->destroy(vb);
        std::printf("    [set-census-material-layouts] listed %zu, built in play: %zu, key errors: %d\n", listed, made.size(), key_errors.count);
        JAGE_CHECK(made.empty() && key_errors.count == 0);
    }
}

// gpu_vertex_layout_hash is stable across registration order and ignores absent slot fields; MeshStore::resolve_layout_hash maps it to the store-local id.
JAGE_TEST(memory, vertex_layout_hash_is_stable_across_registration_order) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    rn::GpuVertexLayout layout_a;
    layout_a.stride = 32;
    layout_a.position = {r::VertexFormat::Float3, 0, true};
    layout_a.normal = {r::VertexFormat::Float3, 12, true};
    layout_a.uv0 = {r::VertexFormat::Float2, 24, true};

    rn::GpuVertexLayout layout_a_absent_noise = layout_a;
    layout_a_absent_noise.tangent = {r::VertexFormat::Float4, 99, false};
    layout_a_absent_noise.uv1 = {r::VertexFormat::Half2, 44, false};

    rn::GpuVertexLayout layout_b;
    layout_b.stride = 20;
    layout_b.position = {r::VertexFormat::Half4, 0, true};
    layout_b.normal = {r::VertexFormat::Byte4Norm, 8, true};
    layout_b.color = {r::VertexFormat::UByte4Norm, 12, true};
    layout_b.uv0 = {r::VertexFormat::Half2, 16, true};

    const std::uint64_t hash_a = rn::gpu_vertex_layout_hash(layout_a);
    const std::uint64_t hash_b = rn::gpu_vertex_layout_hash(layout_b);
    JAGE_CHECK(hash_a == 0xf5ef90d10e403b57ull && hash_b != 0 && hash_a != hash_b);
    JAGE_CHECK(rn::gpu_vertex_layout_hash(layout_a_absent_noise) == hash_a);
    JAGE_CHECK(rn::gpu_vertex_layout_hash(rn::GpuVertexLayout{}) == jage::core::kStandardVertexLayoutHash);

    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-layout-hash", true);
    if (!jage::test::require_graphics_device(dev, "vertex_layout_hash")) return;
    rn::MeshStore store_ab(*dev);
    JAGE_CHECK(store_ab.add_layout(layout_a) == 1u);
    JAGE_CHECK(store_ab.add_layout(layout_b) == 2u);
    rn::MeshStore store_ba(*dev);
    JAGE_CHECK(store_ba.add_layout(layout_b) == 1u);
    JAGE_CHECK(store_ba.add_layout(layout_a) == 2u);

    JAGE_CHECK(store_ab.resolve_layout_hash(0u) == 0u && store_ba.resolve_layout_hash(0u) == 0u);
    JAGE_CHECK(store_ab.resolve_layout_hash(hash_a) == 1u && store_ba.resolve_layout_hash(hash_a) == 2u);
    JAGE_CHECK(store_ab.resolve_layout_hash(hash_b) == 2u && store_ba.resolve_layout_hash(hash_b) == 1u);
    JAGE_CHECK(*store_ab.layout(store_ab.resolve_layout_hash(hash_a)) == layout_a);
    JAGE_CHECK(*store_ba.layout(store_ba.resolve_layout_hash(hash_a)) == layout_a);
    JAGE_CHECK(*store_ab.layout(store_ab.resolve_layout_hash(hash_b)) == layout_b);
    JAGE_CHECK(*store_ba.layout(store_ba.resolve_layout_hash(hash_b)) == layout_b);
    JAGE_CHECK(store_ab.resolve_layout_hash(0x123456789ABCDEF0ull) == 0xFFFFFFFFu);
}

namespace {
class NoStencilDevice final : public jage::rhi::Device {
public:
    explicit NoStencilDevice(jage::rhi::Device& inner) : inner_(inner) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return inner_.capabilities(); }
    bool validation() const noexcept override { return inner_.validation(); }
    bool supports_format(jage::rhi::Format format, std::uint32_t usage) const noexcept override {
        if (format == jage::rhi::Format::D32FloatS8 && (usage & jage::rhi::TextureUsage::DepthStencil) != 0) return false;
        return inner_.supports_format(format, usage);
    }
    void begin_frame() override { inner_.begin_frame(); }
    void end_frame() override { inner_.end_frame(); }
    void reclaim_deferred() override { inner_.reclaim_deferred(); }
    std::uint64_t frame_index() const noexcept override { return inner_.frame_index(); }
    std::uint32_t frames_in_flight() const noexcept override { return inner_.frames_in_flight(); }
    jage::rhi::FrameStats frame_stats() const noexcept override { return inner_.frame_stats(); }
    jage::rhi::UploadStats upload_stats() const noexcept override { return inner_.upload_stats(); }
    bool fill_buffer(jage::rhi::BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override { return inner_.fill_buffer(h, offset, bytes); }
    bool in_device_memory(jage::rhi::BufferHandle h) const noexcept override { return inner_.in_device_memory(h); }
    void join_frame(std::uint64_t f) noexcept override { inner_.join_frame(f); }
    jage::rhi::BufferHandle create_buffer(const jage::rhi::BufferDesc& d, std::span<const std::uint8_t> init) override { return inner_.create_buffer(d, init); }
    jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& d, std::span<const std::uint8_t> init) override { return inner_.create_texture(d, init); }
    jage::rhi::SamplerHandle create_sampler(const jage::rhi::SamplerDesc& d) override { return inner_.create_sampler(d); }
    std::unique_ptr<jage::rhi::ShaderObject> create_shader(const jage::rhi::ShaderDesc& d) override { return inner_.create_shader(d); }
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& d) override { return inner_.create_graphics_pipeline(d); }
    jage::rhi::PipelineHandle create_compute_pipeline(const jage::rhi::ComputePipelineDesc& d) override { return inner_.create_compute_pipeline(d); }
    bool make_listed(jage::rhi::PipelineHandle h, const jage::rhi::GraphicsPipelineDesc& d) override { return inner_.make_listed(h, d); }
    jage::rhi::QueryPoolHandle create_query_pool(std::uint32_t ts) override { return inner_.create_query_pool(ts); }
    void destroy(jage::rhi::BufferHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::TextureHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::SamplerHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::PipelineHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::QueryPoolHandle h) override { inner_.destroy(h); }
    bool alive(jage::rhi::BufferHandle h) const noexcept override { return inner_.alive(h); }
    bool alive(jage::rhi::TextureHandle h) const noexcept override { return inner_.alive(h); }
    bool alive(jage::rhi::SamplerHandle h) const noexcept override { return inner_.alive(h); }
    bool alive(jage::rhi::PipelineHandle h) const noexcept override { return inner_.alive(h); }
    std::uint32_t bindless_index(jage::rhi::BufferHandle h) const noexcept override { return inner_.bindless_index(h); }
    std::uint32_t bindless_index(jage::rhi::TextureHandle h) const noexcept override { return inner_.bindless_index(h); }
    std::uint32_t bindless_index(jage::rhi::SamplerHandle h) const noexcept override { return inner_.bindless_index(h); }
    std::uint32_t bindless_alias(std::uint32_t i, std::uint32_t w) override { return inner_.bindless_alias(i, w); }
    std::uint32_t bindless_alias_again(std::uint32_t i, std::uint32_t w) override { return inner_.bindless_alias_again(i, w); }
    void bindless_unalias(std::uint32_t a) override { inner_.bindless_unalias(a); }
    void bindless_window_release(std::uint32_t w) override { inner_.bindless_window_release(w); }
    std::uint32_t bindless_free(std::uint32_t w) const noexcept override { return inner_.bindless_free(w); }
    bool rebind_bindless(std::uint32_t i, jage::rhi::TextureHandle t) override { return inner_.rebind_bindless(i, t); }
    jage::rhi::TextureDesc texture_desc(jage::rhi::TextureHandle h) const noexcept override { return inner_.texture_desc(h); }
    std::uint64_t buffer_size(jage::rhi::BufferHandle h) const noexcept override { return inner_.buffer_size(h); }
    void* map(jage::rhi::BufferHandle h) override { return inner_.map(h); }
    void unmap(jage::rhi::BufferHandle h) override { inner_.unmap(h); }
    jage::rhi::CommandList* create_command_list(jage::rhi::QueueType q, std::string_view n) override { return inner_.create_command_list(q, n); }
    void destroy_command_list(jage::rhi::CommandList* l) override { inner_.destroy_command_list(l); }
    std::uint64_t submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> ls) override { return inner_.submit(q, ls); }
    std::uint64_t completed_value(jage::rhi::QueueType q) const noexcept override { return inner_.completed_value(q); }
    std::uint64_t submitted_value(jage::rhi::QueueType q) const noexcept override { return inner_.submitted_value(q); }
    void wait(jage::rhi::QueueType q, std::uint64_t v) override { inner_.wait(q, v); }
    void queue_wait(jage::rhi::QueueType w, jage::rhi::QueueType s, std::uint64_t v) override { inner_.queue_wait(w, s, v); }
    void wait_idle() override { inner_.wait_idle(); }
    bool resolve_timestamps(jage::rhi::QueryPoolHandle p, std::span<std::uint64_t> out) override { return inner_.resolve_timestamps(p, out); }
    jage::rhi::SwapchainHandle create_swapchain(const jage::rhi::SwapchainDesc& d) override { return inner_.create_swapchain(d); }
    void resize_swapchain(jage::rhi::SwapchainHandle sc, std::uint32_t w, std::uint32_t h) override { inner_.resize_swapchain(sc, w, h); }
    void destroy_swapchain(jage::rhi::SwapchainHandle sc) override { inner_.destroy_swapchain(sc); }
    jage::rhi::TextureHandle acquire_image(jage::rhi::SwapchainHandle sc) override { return inner_.acquire_image(sc); }
    void present(jage::rhi::SwapchainHandle sc) override { inner_.present(sc); }
    std::string pipeline_cache_directory() const override { return inner_.pipeline_cache_directory(); }
    void pipeline_cache_flush() override { inner_.pipeline_cache_flush(); }
private:
    jage::rhi::Device& inner_;
};

struct StencilDiagCapture {
    std::vector<std::string> errors, warnings;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto* self = static_cast<StencilDiagCapture*>(user);
        if (d.subsystem != "renderer") return;
        if (d.severity == jage::core::Severity::Error) self->errors.emplace_back(d.message);
        else if (d.severity == jage::core::Severity::Warning) self->warnings.emplace_back(d.message);
    }
};
}  // namespace

// Stencil capability refusal, runtime refusal without stencil, tier invariance, census coverage and 1080p memory cost.
JAGE_TEST(memory, stencil_capability_refusal_runtime_refusal_tier_invariance_and_census) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-stencil-memory", true);
    if (!jage::test::require_graphics_device(dev != nullptr, "renderer stencil memory")) return;
    if (!jage::jobs::started()) jage::jobs::start();

    // 1. Measure 1080p D32Float vs D32FloatS8 allocation cost on this backend at 1x and 4x MSAA.
    auto measure_depth = [&](jage::rhi::Format fmt, std::uint32_t samples, const char* name) -> std::uint64_t {
        if (!dev->supports_format(fmt, jage::rhi::TextureUsage::DepthStencil)) return 0;
        jage::rhi::TextureDesc td;
        td.width = 1920; td.height = 1080; td.samples = samples; td.format = fmt;
        td.usage = jage::rhi::TextureUsage::DepthStencil;
        td.name = name;
        const jage::rhi::TextureHandle h = dev->create_texture(td);
        std::uint64_t bytes = 0;
        for (const jage::rhi::MemoryUse& u : dev->memory_by_name()) if (u.name == name) bytes = u.bytes;
        dev->destroy(h);
        dev->wait_idle();
        return bytes;
    };
    const std::uint64_t d32_1x = measure_depth(jage::rhi::Format::D32Float, 1, "cost-d32-1x");
    const std::uint64_t d32s8_1x = measure_depth(jage::rhi::Format::D32FloatS8, 1, "cost-d32s8-1x");
    const std::uint64_t d32_4x = measure_depth(jage::rhi::Format::D32Float, 4, "cost-d32-4x");
    const std::uint64_t d32s8_4x = measure_depth(jage::rhi::Format::D32FloatS8, 4, "cost-d32s8-4x");
    std::printf("    1080p depth memory (%s): 1x D32=%llu D32S8=%llu (+%.2f MiB), 4x D32=%llu D32S8=%llu (+%.2f MiB)\n",
                std::string(jage::rhi::backend_name(dev->capabilities().backend)).c_str(),
                static_cast<unsigned long long>(d32_1x), static_cast<unsigned long long>(d32s8_1x),
                d32s8_1x >= d32_1x ? static_cast<double>(d32s8_1x - d32_1x) / (1024.0 * 1024.0) : 0.0,
                static_cast<unsigned long long>(d32_4x), static_cast<unsigned long long>(d32s8_4x),
                d32s8_4x >= d32_4x ? static_cast<double>(d32s8_4x - d32_4x) / (1024.0 * 1024.0) : 0.0);

    // 2. Stencil is not a quality key: a tier change cannot flip scene_depth_format.
    JAGE_CHECK(rn::find_render_feature_key("stencil") == nullptr && rn::find_render_feature_key("renderer.stencil") == nullptr && rn::render_feature_key_of_setting("stencil") == nullptr);

    // 3. Capability refusal: a device without D32FloatS8 keeps D32Float and emits one Error naming the adapter.
    {
        NoStencilDevice no_stencil(*dev);
        rn::Renderer r(no_stencil);
        std::string err;
        JAGE_CHECK(r.init(err));
        StencilDiagCapture cap;
        jage::core::set_diagnostic_sink(&StencilDiagCapture::sink, &cap);
        r.configure_stencil(true);
        r.configure_stencil(true);
        jage::test::install_sink();
        JAGE_CHECK(!r.stencil_active() && r.scene_depth_format() == jage::rhi::Format::D32Float);
        JAGE_CHECK(cap.errors.size() == 1);
        if (!cap.errors.empty()) {
            JAGE_CHECK(cap.errors[0].find("D32FloatS8") != std::string::npos);
            JAGE_CHECK(cap.errors[0].find(dev->capabilities().device_name) != std::string::npos);
        }
    }

    // 4. Runtime refusal: a stencil material in a non-stencil run draws without stencil and warns once per material.
    {
        rn::Renderer r(*dev);
        std::string err;
        JAGE_CHECK(r.init(err));
        r.configure_stencil(false);
        jage::ecs::World world;
        rn::StencilQueueScene sq;
        JAGE_CHECK(rn::build_stencil_queue_scene(r, world, sq, err));
        StencilDiagCapture cap;
        jage::core::set_diagnostic_sink(&StencilDiagCapture::sink, &cap);
        rn::RenderSettings s = rn::stencil_queue_scene_settings(1);
        s.stencil = false;
        std::vector<std::uint8_t> img;
        JAGE_CHECK(r.render_to_image(world, s, img, err) && r.render_to_image(world, s, img, err));
        jage::test::install_sink();
        JAGE_CHECK(r.scene_depth_format() == jage::rhi::Format::D32Float);
        // sq/right-cube and sq/overlay, once each across 2 frames; a device class's own named lines are not the stencil's
        const std::size_t stencil = static_cast<std::size_t>(std::count_if(cap.warnings.begin(), cap.warnings.end(), [](const std::string& w) { return w.find("renderer.stencil") != std::string::npos; }));
        JAGE_CHECK(stencil == 2);
    }

    // 5. Tier invariance, census coverage, shared pipeline across stencil_ref values and live editor switch.
    if (dev->supports_format(jage::rhi::Format::D32FloatS8, jage::rhi::TextureUsage::DepthStencil)) {
        rn::Renderer r(*dev);
        std::string err;
        JAGE_CHECK(r.init(err));
        jage::ecs::World world;
        rn::StencilQueueScene sq;
        JAGE_CHECK(rn::build_stencil_queue_scene(r, world, sq, err));
        JAGE_CHECK(r.stencil_active() && r.scene_depth_format() == jage::rhi::Format::D32FloatS8);
        rn::RenderSettings high = rn::stencil_queue_scene_settings(4);
        std::vector<std::uint8_t> img;
        JAGE_CHECK(r.render_to_image(world, high, img, err));
        rn::RenderSettings low = rn::stencil_queue_scene_settings(1);
        low.stencil = false;  // even a settings copy with stencil=false does not flip the configured format
        JAGE_CHECK(r.render_to_image(world, low, img, err));
        JAGE_CHECK(r.stencil_active() && r.scene_depth_format() == jage::rhi::Format::D32FloatS8);

        // Two Lit materials differing only in stencil_ref (8 vs 12) share one forward pipeline.
        {
            rn::Renderer rs(*dev);
            JAGE_CHECK(rs.init(err));
            rs.configure_stencil(true);
            const std::uint32_t cube = rs.meshes().add_primitive("ref-cube", rn::make_cube(1.0f));
            rs.bind_mesh(9001, cube);
            std::vector<std::string> issues;
            const rn::MaterialTextureLoader no_tex = [](const std::string&, jage::assets::Image&) { return false; };
            rn::MaterialAsset m8;
            m8.shader = "Lit";
            m8.surface.stencil_compare = rn::StencilCompare::Always;
            m8.surface.stencil_pass = rn::StencilOp::Replace;
            m8.surface.stencil_ref = 8;
            rn::MaterialAsset m12 = m8;
            m12.surface.stencil_ref = 12;
            const std::uint32_t s8 = rn::add_material_asset(rs.materials(), rs.textures(), "ref-8", m8, no_tex, issues);
            const std::uint32_t s12 = rn::add_material_asset(rs.materials(), rs.textures(), "ref-12", m12, no_tex, issues);
            rs.bind_material(9008, s8);
            rs.bind_material(9012, s12);
            jage::ecs::World w;
            const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
            const jage::ecs::Entity cam = w.create(cam_t);
            w.get<jage::scene::Transform>(cam)->position = {0, 0, 4};
            w.get<rn::Camera>(cam)->msaa = 1;
            const jage::ecs::TypeId mr_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const jage::ecs::Entity e1 = w.create(mr_t);
            w.get<jage::scene::Transform>(e1)->position = {-1, 0, 0};
            w.get<rn::MeshRenderer>(e1)->mesh.id = 9001;
            w.get<rn::MeshRenderer>(e1)->material.id = 9008;
            const jage::ecs::Entity e2 = w.create(mr_t);
            w.get<jage::scene::Transform>(e2)->position = {1, 0, 0};
            w.get<rn::MeshRenderer>(e2)->mesh.id = 9001;
            w.get<rn::MeshRenderer>(e2)->material.id = 9012;
            w.advance_tick();
            rn::RenderSettings st = rn::stencil_queue_scene_settings(1);
            st.shadows = false;
            st.requires_depth_texture = false;
            st.requires_opaque_texture = false;
            jage::rhi::note_objects(true);
            (void)jage::rhi::take_noted_objects();
            JAGE_CHECK(rs.render_to_image(w, st, img, err));
            const std::vector<std::string> made_ref = made_pipelines();
            jage::rhi::note_objects(false);
            std::size_t lit_pipes = 0;
            for (const std::string& n : made_ref) if (n == "renderer-Lit") ++lit_pipes;
            JAGE_CHECK(lit_pipes == 1);
        }

        // Live editor switch: a renderer started without stencil switches cleanly to D32FloatS8 on enable_stencil_for_editor().
        {
            rn::Renderer ed(*dev);
            JAGE_CHECK(ed.init(err));
            ed.configure_stencil(false);
            jage::ecs::World wed;
            rn::StencilQueueScene sqed;
            JAGE_CHECK(rn::build_stencil_queue_scene(ed, wed, sqed, err));
            rn::RenderSettings sed = rn::stencil_queue_scene_settings(1);
            sed.stencil = false;
            std::vector<std::uint8_t> before_img, after_img;
            JAGE_CHECK(ed.render_to_image(wed, sed, before_img, err));
            JAGE_CHECK(!ed.stencil_active() && ed.scene_depth_format() == jage::rhi::Format::D32Float);
            ed.enable_stencil_for_editor();
            JAGE_CHECK(ed.stencil_active() && ed.scene_depth_format() == jage::rhi::Format::D32FloatS8);
            JAGE_CHECK(ed.render_to_image(wed, sed, after_img, err));
            JAGE_CHECK(before_img != after_img);
        }

        rn::Renderer r2(*dev);
        JAGE_CHECK(r2.init(err));
        jage::ecs::World w2;
        rn::StencilQueueScene sq2;
        JAGE_CHECK(rn::build_stencil_queue_scene(r2, w2, sq2, err));
        rn::RenderSettings s1 = rn::stencil_queue_scene_settings(1);
        JAGE_CHECK(r2.census(s1, rn::ShaderCensus{}) > 0);
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        JAGE_CHECK(r2.render_to_image(w2, s1, img, err));
        const std::vector<std::string> made = made_pipelines();
        jage::rhi::note_objects(false);
        std::size_t forward = 0;
        for (const std::string& n : made) if (n.starts_with("renderer-")) { ++forward; std::printf("    stencil census missed: %s\n", n.c_str()); }
        JAGE_CHECK(forward == 0);
    }
}

JAGE_TEST(memory, default_scene_without_dynamic_gi_allocates_zero_clipmap_bytes) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-no-clipmap", true);
    if (!jage::test::require_graphics_device(dev, "renderer memory no clipmap")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error) && error.empty());
    jage::ecs::World world;
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(cam_types);
    world.get<jage::scene::Transform>(cam)->position = {0, 1, 4};
    world.advance_tick();
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High}) {
        rn::RenderSettings settings = small_settings();
        settings.scene_clipmap = tier;
        settings.dynamic_gi = false;
        std::vector<std::uint8_t> image;
        JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && error.empty());
        dev->wait_idle();
        std::uint64_t clipmap_bytes = 0;
        for (const r::MemoryUse& u : dev->memory_by_name())
            if (u.name.starts_with("clipmap-")) clipmap_bytes += u.bytes;
        JAGE_CHECK(renderer.scene_clipmap() == nullptr && clipmap_bytes == 0 && renderer.stats().scene_clipmap == rn::SceneClipmapTier::Off);
    }
}

// Split skin render targets at medium and high across 1 and 4 samples, 0 bytes without skin or at distance 0, and census replay.
JAGE_TEST(memory, skin_split_targets_memory_at_medium_and_high_across_1x_and_4x_msaa) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-skin", true);
    if (!jage::test::require_graphics_device(dev, "renderer memory skin")) return;
    if (!jage::jobs::started()) jage::jobs::start();

    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error) && error.empty());
    renderer.bind_mesh(6100, renderer.meshes().add_primitive("mem-skin-sphere", rn::make_sphere(0.4f, 24, 16)));

    rn::DiffusionProfile warm_prof;
    warm_prof.scatter_distance = 0.004f;
    renderer.materials().bind_diffusion_profile("profiles/mem-warm.diffusion.json", warm_prof, &renderer.textures());
    rn::DiffusionProfile zero_prof;
    zero_prof.scatter_distance = 0.0f;
    renderer.materials().bind_diffusion_profile("profiles/mem-zero.diffusion.json", zero_prof, &renderer.textures());

    rn::MaterialAsset lit_mat;
    lit_mat.name = "mem-lit";
    lit_mat.shader = "Lit";
    lit_mat.surface.base_color = {0.8f, 0.55f, 0.42f, 1.0f};
    rn::MaterialAsset skin_warm = lit_mat;
    skin_warm.name = "mem-skin-warm";
    skin_warm.surface.skin = true;
    skin_warm.surface.diffusion_profile = jage::schema::intern("profiles/mem-warm.diffusion.json");
    rn::MaterialAsset skin_zero = skin_warm;
    skin_zero.name = "mem-skin-zero";
    skin_zero.surface.diffusion_profile = jage::schema::intern("profiles/mem-zero.diffusion.json");

    std::vector<std::string> issues;
    renderer.bind_material(6101, rn::add_material_asset(renderer.materials(), renderer.textures(), "mem-lit", lit_mat, {}, issues));
    renderer.bind_material(6102, rn::add_material_asset(renderer.materials(), renderer.textures(), "mem-skin-warm", skin_warm, {}, issues));
    renderer.bind_material(6103, rn::add_material_asset(renderer.materials(), renderer.textures(), "mem-skin-zero", skin_zero, {}, issues));
    JAGE_CHECK(issues.empty());

    jage::ecs::World world;
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(cam_types);
    world.get<jage::scene::Transform>(cam)->position = {0, 0, 2.0f};
    world.get<rn::Camera>(cam)->msaa = 4;
    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity head = world.create(mesh_types);
    world.get<rn::MeshRenderer>(head)->mesh.id = 6100;
    world.get<rn::MeshRenderer>(head)->material.id = 6102;
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity sun = world.create(light_types);
    world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*world.get<rn::Light>(sun), 1.0f);
    world.advance_tick();

    // Measure 1920x1080 target footprint directly for medium and high at 1x and 4x MSAA.
    struct Row { const char* label; rn::SkinScatterTier tier; std::uint32_t msaa; bool expect_split; std::uint64_t expect_bpp; };
    const bool rg11 = dev->supports_format(r::Format::RG11B10Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
    const std::uint64_t bpp_1x = (rg11 ? 4ull : 8ull) + 4ull;
    const Row kRows[] = {
        {"medium-1x", rn::SkinScatterTier::Medium, 1u, true, bpp_1x},
        {"medium-4x", rn::SkinScatterTier::Medium, 4u, false, 0ull},
        {"high-1x", rn::SkinScatterTier::High, 1u, true, bpp_1x},
        {"high-4x", rn::SkinScatterTier::High, 4u, true, bpp_1x * 5ull},
    };
    const std::uint64_t kPixels = 1920ull * 1080ull;
    for (const Row& row : kRows) {
        std::unique_ptr<r::Device> rdev = jage::test::try_create_native_device("renderer-memory-skin-row", true);
        JAGE_CHECK(rdev != nullptr);
        if (!rdev) continue;
        rn::Renderer rr(*rdev);
        JAGE_CHECK(rr.init(error) && error.empty());
        rr.bind_mesh(6100, rr.meshes().add_primitive("mem-skin-sphere", rn::make_sphere(0.4f, 24, 16)));
        rr.materials().bind_diffusion_profile("profiles/mem-warm.diffusion.json", warm_prof, &rr.textures());
        rr.bind_material(6102, rn::add_material_asset(rr.materials(), rr.textures(), "mem-skin-warm", skin_warm, {}, issues));
        rn::RenderSettings s = small_settings();
        s.width = 1920; s.height = 1080; s.msaa = row.msaa; s.post = false; s.shadows = false;
        s.depth_normals_prepass = true;
        s.contact_shadows = rn::ContactShadowsTier::Off;
        s.skin_scatter = row.tier;
        std::vector<std::uint8_t> img;
        JAGE_CHECK(rr.render_to_image(world, s, img, error) && error.empty());
        rdev->wait_idle();
        const std::uint64_t logical = rr.stats().skin_target_bytes;
        std::uint64_t hw = 0, total_rt = 0;
        for (const r::MemoryUse& u : rdev->memory_by_name()) {
            if (u.name.starts_with("skin-diffuse") || u.name.starts_with("skin-coverage")) hw += u.bytes;
            if (u.name.starts_with("scene-") || u.name.starts_with("prepass-") || u.name.starts_with("skin-")) total_rt += u.bytes;
        }
        std::printf("    skin 1080p %-9s (%s): split=%d logical=%llu (%.2f MiB, %.1f B/px) hw=%llu (%.2f MiB, %.1f B/px) frame_rt=%.2f MiB (%.1f B/px)\n",
                    row.label, std::string(r::backend_name(rdev->capabilities().backend)).c_str(),
                    rr.stats().forward_skin_pass ? 1 : 0,
                    static_cast<unsigned long long>(logical), static_cast<double>(logical) / (1024.0 * 1024.0), static_cast<double>(logical) / static_cast<double>(kPixels),
                    static_cast<unsigned long long>(hw), static_cast<double>(hw) / (1024.0 * 1024.0), static_cast<double>(hw) / static_cast<double>(kPixels),
                    static_cast<double>(total_rt) / (1024.0 * 1024.0), static_cast<double>(total_rt) / static_cast<double>(kPixels));
        JAGE_CHECK(rr.stats().forward_skin_pass == row.expect_split);
        JAGE_CHECK(rr.stats().skin_scatter_pass == row.expect_split);
        JAGE_CHECK(logical == kPixels * row.expect_bpp);
        if (!row.expect_split) {
            JAGE_CHECK(hw == 0u);
        } else {
            // Device allocation from memory_by_name must cover logical bytes within backend tile alignment (Metal <= 6%, D3D12/Vulkan <= 25%).
            const std::uint64_t slack_pct = rdev->capabilities().backend == r::Backend::Metal ? 6u : 25u;
            const std::uint64_t ceiling = logical + (logical * slack_pct) / 100u;
            JAGE_CHECK(hw >= logical);
            JAGE_CHECK(hw <= ceiling);
        }
    }

    // Distance 0 and non-skin Lit allocate zero skin target bytes even at high 4x MSAA.
    for (const std::uint64_t mat_id : {6103ull, 6101ull}) {
        world.get<rn::MeshRenderer>(head)->material.id = mat_id;
        world.advance_tick();
        rn::RenderSettings s = small_settings();
        s.width = 320; s.height = 180; s.msaa = 4; s.post = false; s.shadows = false;
        s.skin_scatter = rn::SkinScatterTier::High;
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, s, img, error) && error.empty());
        JAGE_CHECK(!renderer.stats().forward_skin_pass && !renderer.stats().skin_scatter_pass && renderer.stats().skin_target_bytes == 0u);
    }

    // A census with either distance holds the pipelines of both: binding the other profile during play builds none.
    for (const bool starts_warm : {true, false}) {
        const rn::DiffusionProfile& first = starts_warm ? warm_prof : zero_prof;
        const rn::DiffusionProfile& second = starts_warm ? zero_prof : warm_prof;
        std::vector<std::uint8_t> list;
        {
            r::record_pipelines(true);
            std::unique_ptr<r::Device> cdev = jage::test::try_create_native_device("renderer-skin-census", true);
            JAGE_CHECK(cdev != nullptr);
            rn::Renderer cr(*cdev);
            JAGE_CHECK(cr.init(error) && error.empty());
            cr.materials().bind_diffusion_profile("profiles/mem-warm.diffusion.json", first, &cr.textures());
            cr.bind_material(6102, rn::add_material_asset(cr.materials(), cr.textures(), "mem-skin-warm", skin_warm, {}, issues));
            rn::RenderSettings cs = small_settings();
            cs.msaa = 4;
            cs.skin_scatter = rn::SkinScatterTier::High;
            JAGE_CHECK(cr.census(cs, listed_alone()) > 0);
            list = list_of_build(cr);
            r::record_pipelines(false);
        }
        const std::unique_ptr<ListedDevice> pdev = ListedDevice::create("renderer-skin-play", list);
        JAGE_CHECK(pdev != nullptr);
        rn::Renderer pr(*pdev);
        JAGE_CHECK(pr.init(error) && error.empty());
        JAGE_CHECK(r::pipeline_list_size(list) > 0);
        take_forms(pr, list);
        pr.bind_mesh(6100, pr.meshes().add_primitive("mem-skin-sphere", rn::make_sphere(0.4f, 24, 16)));
        pr.materials().bind_diffusion_profile("profiles/mem-warm.diffusion.json", first, &pr.textures());
        pr.bind_material(6102, rn::add_material_asset(pr.materials(), pr.textures(), "mem-skin-warm", skin_warm, {}, issues));
        world.get<rn::MeshRenderer>(head)->material.id = 6102;
        rn::RenderSettings ps = small_settings();
        ps.msaa = 4;
        ps.skin_scatter = rn::SkinScatterTier::High;
        ps.post = false; ps.shadows = false;
        for (const rn::DiffusionProfile* drawn : {&first, &second}) {
            pr.materials().bind_diffusion_profile("profiles/mem-warm.diffusion.json", *drawn, &pr.textures());
            world.advance_tick();
            (void)pdev->unlisted();
            std::vector<std::uint8_t> img;
            JAGE_CHECK(pr.render_to_image(world, ps, img, error) && error.empty());
            const std::vector<std::string> built = pdev->unlisted();
            const bool warm = drawn == &warm_prof;
            for (const std::string& nm : built) std::printf("      skin census built pipeline: %s\n", nm.c_str());
            std::printf("    skin census play first=%s drawn=%s pipelines_built=%zu forward_skin=%d\n", starts_warm ? "warm" : "zero", warm ? "warm" : "zero", built.size(), pr.stats().forward_skin_pass ? 1 : 0);
            JAGE_CHECK(pr.stats().forward_skin_pass == warm && pr.stats().skin_scatter_pass == warm);
            JAGE_CHECK(built.empty());
        }
    }
}

namespace {
class ClusterCountDevice final : public jage::rhi::Device {
public:
    explicit ClusterCountDevice(jage::rhi::Device& inner) : inner_(inner) {}
    std::uint32_t clusters_created = 0;
    std::uint32_t probes_created = 0;
    void reset_counts() noexcept { clusters_created = 0; probes_created = 0; }
    const jage::rhi::Capabilities& capabilities() const noexcept override { return inner_.capabilities(); }
    bool validation() const noexcept override { return inner_.validation(); }
    bool supports_format(jage::rhi::Format format, std::uint32_t usage) const noexcept override { return inner_.supports_format(format, usage); }
    void begin_frame() override { inner_.begin_frame(); }
    void end_frame() override { inner_.end_frame(); }
    void reclaim_deferred() override { inner_.reclaim_deferred(); }
    std::uint64_t frame_index() const noexcept override { return inner_.frame_index(); }
    std::uint32_t frames_in_flight() const noexcept override { return inner_.frames_in_flight(); }
    jage::rhi::FrameStats frame_stats() const noexcept override { return inner_.frame_stats(); }
    jage::rhi::UploadStats upload_stats() const noexcept override { return inner_.upload_stats(); }
    bool fill_buffer(jage::rhi::BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override { return inner_.fill_buffer(h, offset, bytes); }
    bool in_device_memory(jage::rhi::BufferHandle h) const noexcept override { return inner_.in_device_memory(h); }
    void join_frame(std::uint64_t f) noexcept override { inner_.join_frame(f); }
    jage::rhi::BufferHandle create_buffer(const jage::rhi::BufferDesc& d, std::span<const std::uint8_t> init) override {
        if (d.name == "clusters") ++clusters_created;
        else if (d.name == "cluster-probes") ++probes_created;
        return inner_.create_buffer(d, init);
    }
    jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& d, std::span<const std::uint8_t> init) override { return inner_.create_texture(d, init); }
    bool clear_at_creation(jage::rhi::TextureHandle t, jage::rhi::ResourceState after) override { return inner_.clear_at_creation(t, after); }
    jage::rhi::SamplerHandle create_sampler(const jage::rhi::SamplerDesc& d) override { return inner_.create_sampler(d); }
    std::unique_ptr<jage::rhi::ShaderObject> create_shader(const jage::rhi::ShaderDesc& d) override { return inner_.create_shader(d); }
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& d) override { return inner_.create_graphics_pipeline(d); }
    jage::rhi::PipelineHandle create_compute_pipeline(const jage::rhi::ComputePipelineDesc& d) override { return inner_.create_compute_pipeline(d); }
    bool make_listed(jage::rhi::PipelineHandle h, const jage::rhi::GraphicsPipelineDesc& d) override { return inner_.make_listed(h, d); }
    void keep_ahead(jage::rhi::PipelineHandle h) override { inner_.keep_ahead(h); }
    void keep_ahead(const jage::rhi::ShaderDesc& desc, std::unique_ptr<jage::rhi::ShaderObject> shader) override { inner_.keep_ahead(desc, std::move(shader)); }
    std::size_t kept_ahead() const noexcept override { return inner_.kept_ahead(); }
    bool holds_ahead(const jage::rhi::GraphicsPipelineDesc& desc) const noexcept override { return inner_.holds_ahead(desc); }
    bool holds_ahead(const jage::rhi::ComputePipelineDesc& desc) const noexcept override { return inner_.holds_ahead(desc); }
    jage::rhi::QueryPoolHandle create_query_pool(std::uint32_t ts) override { return inner_.create_query_pool(ts); }
    void destroy(jage::rhi::BufferHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::TextureHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::SamplerHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::PipelineHandle h) override { inner_.destroy(h); }
    void destroy(jage::rhi::QueryPoolHandle h) override { inner_.destroy(h); }
    bool alive(jage::rhi::BufferHandle h) const noexcept override { return inner_.alive(h); }
    bool alive(jage::rhi::TextureHandle h) const noexcept override { return inner_.alive(h); }
    bool alive(jage::rhi::SamplerHandle h) const noexcept override { return inner_.alive(h); }
    bool alive(jage::rhi::PipelineHandle h) const noexcept override { return inner_.alive(h); }
    std::uint32_t bindless_index(jage::rhi::BufferHandle h) const noexcept override { return inner_.bindless_index(h); }
    std::uint32_t bindless_index(jage::rhi::TextureHandle h) const noexcept override { return inner_.bindless_index(h); }
    std::uint32_t bindless_index(jage::rhi::SamplerHandle h) const noexcept override { return inner_.bindless_index(h); }
    std::uint32_t bindless_alias(std::uint32_t i, std::uint32_t w) override { return inner_.bindless_alias(i, w); }
    std::uint32_t bindless_alias_again(std::uint32_t i, std::uint32_t w) override { return inner_.bindless_alias_again(i, w); }
    void bindless_unalias(std::uint32_t a) override { inner_.bindless_unalias(a); }
    void bindless_window_release(std::uint32_t w) override { inner_.bindless_window_release(w); }
    std::uint32_t bindless_free(std::uint32_t w) const noexcept override { return inner_.bindless_free(w); }
    bool rebind_bindless(std::uint32_t i, jage::rhi::TextureHandle t) override { return inner_.rebind_bindless(i, t); }
    jage::rhi::TextureDesc texture_desc(jage::rhi::TextureHandle h) const noexcept override { return inner_.texture_desc(h); }
    std::uint64_t buffer_size(jage::rhi::BufferHandle h) const noexcept override { return inner_.buffer_size(h); }
    void* map(jage::rhi::BufferHandle h) override { return inner_.map(h); }
    void unmap(jage::rhi::BufferHandle h) override { inner_.unmap(h); }
    jage::rhi::CommandList* create_command_list(jage::rhi::QueueType q, std::string_view n) override { return inner_.create_command_list(q, n); }
    void destroy_command_list(jage::rhi::CommandList* l) override { inner_.destroy_command_list(l); }
    std::uint64_t submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> ls) override { return inner_.submit(q, ls); }
    std::uint64_t completed_value(jage::rhi::QueueType q) const noexcept override { return inner_.completed_value(q); }
    std::uint64_t submitted_value(jage::rhi::QueueType q) const noexcept override { return inner_.submitted_value(q); }
    void wait(jage::rhi::QueueType q, std::uint64_t v) override { inner_.wait(q, v); }
    void queue_wait(jage::rhi::QueueType w, jage::rhi::QueueType s, std::uint64_t v) override { inner_.queue_wait(w, s, v); }
    void wait_idle() override { inner_.wait_idle(); }
    std::uint64_t gpu_errors() const noexcept override { return inner_.gpu_errors(); }
    std::uint64_t gpu_recovery_errors() const noexcept override { return inner_.gpu_recovery_errors(); }
    std::uint64_t refused_submits() const noexcept override { return inner_.refused_submits(); }
    std::string lost_reason() const override { return inner_.lost_reason(); }
    jage::rhi::TimelineObjects timeline_objects() const override { return inner_.timeline_objects(); }
    std::vector<jage::rhi::MemoryUse> memory_by_name() const override { return inner_.memory_by_name(); }
    std::uint64_t allocated_bytes() const noexcept override { return inner_.allocated_bytes(); }
    void set_frame_gpu_span_enabled(bool on) noexcept override { inner_.set_frame_gpu_span_enabled(on); }
    bool frame_gpu_span(std::uint64_t f, std::uint64_t& ns) const override { return inner_.frame_gpu_span(f, ns); }
    bool resolve_timestamps(jage::rhi::QueryPoolHandle p, std::span<std::uint64_t> out) override { return inner_.resolve_timestamps(p, out); }
    jage::rhi::SwapchainHandle create_swapchain(const jage::rhi::SwapchainDesc& d) override { return inner_.create_swapchain(d); }
    void resize_swapchain(jage::rhi::SwapchainHandle sc, std::uint32_t w, std::uint32_t h) override { inner_.resize_swapchain(sc, w, h); }
    void destroy_swapchain(jage::rhi::SwapchainHandle sc) override { inner_.destroy_swapchain(sc); }
    void set_vsync_count(jage::rhi::SwapchainHandle sc, std::uint32_t count) override { inner_.set_vsync_count(sc, count); }
    std::uint32_t vsync_count(jage::rhi::SwapchainHandle sc) const noexcept override { return inner_.vsync_count(sc); }
    jage::rhi::TextureHandle acquire_image(jage::rhi::SwapchainHandle sc) override { return inner_.acquire_image(sc); }
    std::uint32_t swapchain_quarter_turns(jage::rhi::SwapchainHandle sc) const noexcept override { return inner_.swapchain_quarter_turns(sc); }
    void present(jage::rhi::SwapchainHandle sc) override { inner_.present(sc); }
    std::string pipeline_cache_directory() const override { return inner_.pipeline_cache_directory(); }
    void pipeline_cache_flush() override { inner_.pipeline_cache_flush(); }
private:
    jage::rhi::Device& inner_;
};

std::uint64_t add_cluster_test_cubemap(rn::Renderer& renderer, std::uint64_t id, float r, float g, float b) {
    std::array<jage::assets::Image, 6> faces;
    for (jage::assets::Image& f : faces) {
        f.width = f.height = 4;
        f.format = jage::assets::PixelFormat::RGBA32F;
        f.srgb = false;
        f.pixels.resize(16 * 16);
        for (int t = 0; t < 16; ++t) { const float c[4] = {r, g, b, 1.0f}; std::memcpy(f.pixels.data() + t * 16, c, 16); }
    }
    const std::string key = "memory/cluster-cube-" + std::to_string(id);
    (void)renderer.textures().add_cube(key, faces);
    renderer.bind_reflection_cubemap(id, key);
    return id;
}

bool build_sun_only_scene(rn::Renderer& renderer, jage::ecs::World& world, std::string& error) {
    jage::ecs::World donor;
    rn::TestScene ts;
    if (!rn::build_test_scene(renderer, donor, ts, error)) return false;
    renderer.bind_mesh(5000, ts.mesh_cube);
    renderer.bind_material(5001, ts.materials[0]);
    const jage::ecs::TypeId camera_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(camera_types);
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 1.0f, 3.0f};
    const jage::ecs::TypeId cube_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity cube = world.create(cube_types);
    world.get<jage::scene::Transform>(cube)->position = {0.0f, 0.5f, -2.0f};
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(cube);
    mr->mesh.id = 5000;
    mr->material.id = 5001;
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity sun = world.create(light_types);
    world.get<jage::scene::Transform>(sun)->position = {0.0f, 3.0f, 0.0f};
    rn::Light* l = world.get<rn::Light>(sun);
    l->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*l, 1.0f);
    l->shadows = false;
    world.advance_tick();
    return true;
}
}  // namespace

// First point light in play after a sun-only census takes GPU cluster culling without per-frame creates with data or buffer churn;
// cold off-frame startup, forced CPU cluster lists and reused GPU tail words hold the same zero-churn and word-exact guarantees.
JAGE_TEST(memory, point_light_in_play_uses_gpu_cluster_cull_and_reuses_buffers) {
    namespace r = jage::rhi;
    const jage::test::QuietDevices quiet;
    rn::RenderSettings settings = small_settings();
    settings.shadows = false;
    settings.post = false;
    std::string error;
    const auto count_noted = [](std::size_t& cluster_data, std::size_t& probe_data, std::size_t& compute_pipelines) {
        for (const r::NotedObject& o : r::take_noted_objects()) {
            if (o.kind == "create with data" && o.name == "clusters") ++cluster_data;
            else if (o.kind == "create with data" && o.name == "cluster-probes") ++probe_data;
            else if (o.kind == "compute pipeline" && (o.name == "renderer-cluster-cull" || o.name == "renderer-cluster-fold")) ++compute_pipelines;
        }
    };

    // 1. Sun-only census records both cluster compute variants even with no local light or probe.
    std::vector<std::uint8_t> list;
    bool compute_clusters = false;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-cluster-census", true);
        if (!jage::test::require_graphics_device(dev != nullptr, "renderer memory")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        compute_clusters = dev->capabilities().compute && dev->capabilities().compute_buffers;
        rn::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error) && error.empty());
        jage::ecs::World world;
        JAGE_CHECK(build_sun_only_scene(renderer, world, error));
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && error.empty());
        JAGE_CHECK(!renderer.stats().cluster_cull && !renderer.stats().cluster_cpu);
        rn::ShaderCensus census = listed_alone();
        census.content_known = true;  // of a game that has what the frame draws, no other content's pipelines
        census.content_components = {"Camera", "Light", "MeshRenderer"};
        JAGE_CHECK(renderer.census(settings, census) > 0);
        list = list_of_build(renderer);
        r::record_pipelines(false);
    }

    // 2. Replayed sun-only census on a fresh device: first point light and fold variant take cluster_cull from frame 1 with 0 creates with data and 0 steady-state buffer creations.
    {
        std::unique_ptr<r::Device> raw = jage::test::try_create_native_device("renderer-cluster-replayed", true);
        JAGE_CHECK(raw != nullptr);
        if (!raw) return;
        ClusterCountDevice dev(*raw);
        rn::Renderer renderer(dev);
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, list);
        JAGE_CHECK(r::replay_pipelines(dev, list) > 0);
        jage::ecs::World world;
        JAGE_CHECK(build_sun_only_scene(renderer, world, error));
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && error.empty());
        JAGE_CHECK(!renderer.stats().cluster_cull && !renderer.stats().cluster_cpu);

        renderer.set_threaded_pipelines(true, 0, 0);
        r::note_objects(true);
        (void)r::take_noted_objects();
        const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity lamp = world.create(lt);
        world.get<jage::scene::Transform>(lamp)->position = {0.0f, 1.0f, -2.0f};
        rn::Light* l = world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Point;
        l->range = 8.0f;
        l->intensity = 2.0f;
        l->shadows = false;

        std::size_t cluster_data = 0, probe_data = 0, compute_built = 0;
        std::uint32_t steady_clusters = 0, steady_probes = 0;
        for (int f = 0; f < 6; ++f) {
            world.get<jage::scene::Transform>(lamp)->position.x = static_cast<float>(f) * 0.25f;
            world.advance_tick();
            if (f == 3) dev.reset_counts();
            JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && error.empty());
            if (compute_clusters) JAGE_CHECK(renderer.stats().cluster_cull && !renderer.stats().cluster_cpu);
            else JAGE_CHECK(renderer.stats().cluster_cpu && !renderer.stats().cluster_cull);
        }
        steady_clusters = dev.clusters_created;
        steady_probes = dev.probes_created;
        count_noted(cluster_data, probe_data, compute_built);

        const jage::ecs::Entity lamp2 = world.create(lt);
        world.get<jage::scene::Transform>(lamp2)->position = {0.5f, 1.0f, -2.0f};
        rn::Light* l2 = world.get<rn::Light>(lamp2);
        l2->kind = rn::LightKind::Point;
        l2->range = 8.0f;
        l2->intensity = 1.5f;
        l2->shadows = false;
        rn::RenderSettings fold_settings = settings;
        fold_settings.max_lights_per_cluster = 1;
        fold_settings.light_fold = true;
        dev.reset_counts();
        for (int f = 0; f < 4; ++f) {
            world.get<jage::scene::Transform>(lamp2)->position.y = 0.8f + static_cast<float>(f) * 0.1f;
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, fold_settings, img, error) && error.empty());
            if (compute_clusters) JAGE_CHECK(renderer.stats().cluster_cull && !renderer.stats().cluster_cpu && renderer.stats().cluster_fold);
            else JAGE_CHECK(renderer.stats().cluster_cpu && !renderer.stats().cluster_cull && renderer.stats().cluster_fold);
        }
        const std::uint32_t fold_clusters = dev.clusters_created, fold_probes = dev.probes_created;
        count_noted(cluster_data, probe_data, compute_built);
        r::note_objects(false);
        renderer.set_threaded_pipelines(false);
        std::printf("    replayed play: compute_built=%zu create_with_data(clusters=%zu, probes=%zu) steady_new=(%u,%u) fold_new=(%u,%u)\n",
                    compute_built, cluster_data, probe_data, steady_clusters, steady_probes, fold_clusters, fold_probes);
        JAGE_CHECK(compute_built == 0);
        JAGE_CHECK(cluster_data == 0 && probe_data == 0);
        JAGE_CHECK(steady_clusters == 0 && steady_probes == 0);
        JAGE_CHECK(fold_clusters == 0 && fold_probes == 0);
    }

    // 3. Cold off-frame start (no replay), forced CPU cluster lists, and reused GPU tail zeroing.
    {
        std::unique_ptr<r::Device> raw = jage::test::try_create_native_device("renderer-cluster-cold", true);
        JAGE_CHECK(raw != nullptr);
        if (!raw) return;
        ClusterCountDevice dev(*raw);
        rn::Renderer renderer(dev);
        JAGE_CHECK(renderer.init(error) && error.empty());
        jage::ecs::World world;
        JAGE_CHECK(build_sun_only_scene(renderer, world, error));
        std::vector<std::uint8_t> img;

        const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity lamp = world.create(lt);
        world.get<jage::scene::Transform>(lamp)->position = {0.0f, 1.0f, -2.0f};
        rn::Light* l = world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Point;
        l->range = 8.0f;
        l->intensity = 2.0f;
        l->shadows = false;
        world.advance_tick();

        if (compute_clusters) {
            renderer.set_threaded_pipelines(true, 0, 0);
            r::note_objects(true);
            (void)r::take_noted_objects();
            std::uint32_t frames_to_gpu = 0;
            const jage::test::HangDeadline deadline(dev.capabilities().software ? 240.0 : 60.0);
            do {
                JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && error.empty());
                ++frames_to_gpu;
            } while (!renderer.stats().cluster_cull && deadline.open());
            JAGE_CHECK(renderer.stats().cluster_cull && !renderer.stats().cluster_cpu);
            for (int f = 0; f < 6; ++f) {
                world.get<jage::scene::Transform>(lamp)->position.x = -0.5f + static_cast<float>(f) * 0.2f;
                world.advance_tick();
                if (f == 3) dev.reset_counts();
                JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && error.empty());
                JAGE_CHECK(renderer.stats().cluster_cull && !renderer.stats().cluster_cpu);
            }
            const std::uint32_t cold_steady_clusters = dev.clusters_created, cold_steady_probes = dev.probes_created;
            std::size_t cold_cluster_data = 0, cold_probe_data = 0, ignored_compute = 0;
            count_noted(cold_cluster_data, cold_probe_data, ignored_compute);
            r::note_objects(false);
            renderer.set_threaded_pipelines(false);
            std::printf("    cold off-frame: gpu_at_frame=%u create_with_data(clusters=%zu, probes=%zu) steady_new=(%u,%u)\n",
                        frames_to_gpu, cold_cluster_data, cold_probe_data, cold_steady_clusters, cold_steady_probes);
            JAGE_CHECK(cold_cluster_data == 0 && cold_probe_data == 0);
            JAGE_CHECK(cold_steady_clusters == 0 && cold_steady_probes == 0);
        }

        // Forced CPU cluster lists with moving point light and moving reflection probe reuse their upload buffers.
        const jage::ecs::TypeId pt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
        const jage::ecs::Entity probe_e = world.create(pt);
        rn::ReflectionProbe pr;
        pr.type = rn::ReflectionProbeType::Custom;
        pr.custom_cubemap.id = add_cluster_test_cubemap(renderer, 7701, 0.8f, 0.2f, 0.1f);
        pr.box_size = {6.0f, 4.0f, 6.0f};
        pr.blend_distance = 0.5f;
        *world.get<rn::ReflectionProbe>(probe_e) = pr;
        world.get<jage::scene::Transform>(probe_e)->position = {0.0f, 1.0f, -2.0f};
        renderer.set_cpu_cluster_lists(true);
        r::note_objects(true);
        (void)r::take_noted_objects();
        for (int f = 0; f < 8; ++f) {
            world.get<jage::scene::Transform>(lamp)->position.x = -1.0f + static_cast<float>(f) * 0.3f;
            world.get<jage::scene::Transform>(probe_e)->position.x = 1.0f - static_cast<float>(f) * 0.25f;
            world.advance_tick();
            if (f == 3) dev.reset_counts();
            JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && error.empty());
            JAGE_CHECK(renderer.stats().cluster_cpu && !renderer.stats().cluster_cull);
        }
        const std::uint32_t cpu_steady_clusters = dev.clusters_created, cpu_steady_probes = dev.probes_created;
        std::size_t cpu_cluster_data = 0, cpu_probe_data = 0, cpu_compute = 0;
        count_noted(cpu_cluster_data, cpu_probe_data, cpu_compute);
        r::note_objects(false);
        std::printf("    cpu cluster path: create_with_data(clusters=%zu, probes=%zu) steady_new=(%u,%u)\n",
                    cpu_cluster_data, cpu_probe_data, cpu_steady_clusters, cpu_steady_probes);
        JAGE_CHECK(cpu_cluster_data == 0 && cpu_probe_data == 0);
        JAGE_CHECK(cpu_steady_clusters == 0 && cpu_steady_probes == 0);

        // Reused GPU cluster buffers must leave zero stale tail indices or stale fold words when light/probe counts shrink.
        if (compute_clusters) {
            renderer.set_cpu_cluster_lists(false);
            std::vector<jage::ecs::Entity> extra_lights;
            for (int k = 0; k < 12; ++k) {
                const jage::ecs::Entity e = world.create(lt);
                world.get<jage::scene::Transform>(e)->position = {-1.5f + static_cast<float>(k % 4), 0.5f + static_cast<float>(k / 4) * 0.5f, -3.0f};
                rn::Light* el = world.get<rn::Light>(e);
                el->kind = rn::LightKind::Point;
                el->range = 12.0f;
                el->intensity = 1.5f;
                el->shadows = false;
                extra_lights.push_back(e);
            }
            const jage::ecs::Entity probe_e2 = world.create(pt);
            rn::ReflectionProbe pr2 = pr;
            pr2.custom_cubemap.id = add_cluster_test_cubemap(renderer, 7702, 0.1f, 0.3f, 0.9f);
            *world.get<rn::ReflectionProbe>(probe_e2) = pr2;
            world.get<jage::scene::Transform>(probe_e2)->position = {0.2f, 1.0f, -3.0f};
            world.advance_tick();
            rn::RenderSettings many = settings;
            many.max_lights_per_cluster = 4;
            many.light_fold = true;
            for (int f = 0; f < 4; ++f) {
                JAGE_CHECK(renderer.render_to_image(world, many, img, error) && error.empty());
                JAGE_CHECK(renderer.stats().cluster_cull && renderer.stats().cluster_fold);
            }
            for (const jage::ecs::Entity e : extra_lights) world.destroy(e);
            world.destroy(probe_e2);
            world.advance_tick();
            rn::RenderSettings few = settings;
            few.max_lights_per_cluster = 64;
            few.light_fold = false;
            for (int f = 0; f < 4; ++f) {
                JAGE_CHECK(renderer.render_to_image(world, few, img, error) && error.empty());
                JAGE_CHECK(renderer.stats().cluster_cull && !renderer.stats().cluster_fold);
            }
            std::vector<std::uint32_t> gpu_clusters, gpu_probes, cpu_clusters, cpu_probes;
            JAGE_CHECK(renderer.read_clusters(gpu_clusters) && renderer.read_cluster_probes(gpu_probes));
            renderer.set_cpu_cluster_lists(true);
            JAGE_CHECK(renderer.render_to_image(world, few, img, error) && error.empty());
            JAGE_CHECK(renderer.stats().cluster_cpu && !renderer.stats().cluster_cull);
            JAGE_CHECK(renderer.read_clusters(cpu_clusters) && renderer.read_cluster_probes(cpu_probes));
            JAGE_CHECK(!gpu_clusters.empty() && gpu_clusters == cpu_clusters);
            JAGE_CHECK(!gpu_probes.empty() && gpu_probes == cpu_probes);
        }
    }
}

// A removed material's handle names nothing once a new material takes its slot, the frame draws the new one there, and a slot
// whose generations ran out is never taken again (manual 15, "Material handles").
JAGE_TEST(memory, a_removed_materials_handle_names_nothing_after_a_new_material_takes_its_slot) {
    const jage::test::QuietDevices quiet;
    Env env;
    if (!jage::test::require_graphics_device(env.ok(), "renderer memory")) return;
    rn::MaterialStore& ms = env.renderer->materials();
    const auto coloured = [](float r, float g, float b) { rn::GpuMaterial m; m.base_color[0] = r; m.base_color[1] = g; m.base_color[2] = b; return m; };
    const std::uint32_t red = ms.add("handles/red", coloured(1, 0, 0), "Lit", false, false);
    JAGE_CHECK(ms.remove("handles/red") && ms.free_count() == 1);
    const std::uint64_t stale_before = ms.stale_lookups();
    const std::uint32_t green = ms.add("handles/green", coloured(0, 1, 0), "Lit", false, false);
    std::printf("    removed 0x%08x, its slot's new material 0x%08x\n", red, green);
    JAGE_CHECK(rn::MaterialStore::gpu_index(green) == rn::MaterialStore::gpu_index(red) && green != red && ms.free_count() == 0);
    JAGE_CHECK(ms.record(red) == nullptr && ms.shader_of(red).empty() && ms.key_of(red).empty() && !ms.live(red));
    JAGE_CHECK(ms.stale_lookups() == stale_before + 3);
    JAGE_CHECK(ms.find("handles/red") == rn::MaterialStore::kNoMaterial && ms.find("handles/green") == green);
    JAGE_CHECK(ms.record(green) != nullptr && ms.record(green)->base_color[1] == 1.0f && ms.key_of(green) == "handles/green");

    // the frame draws the slot's new material as it draws a material in a slot never freed; the removed handle draws as an unbound material
    rn::RenderSettings settings = small_settings();
    settings.post = false;
    const auto channel_sums = [&](std::uint32_t material, std::array<std::uint64_t, 3>& sums) {
        env.renderer->bind_material(5001, material);
        // every pair of frames starts its temporal histories afresh, so the contact shadow's phase is the same in each
        env.renderer->reset_history();
        std::vector<std::uint8_t> img;
        if (!env.frame(settings, &img) || !env.frame(settings, &img)) return false;
        sums = {};
        for (std::size_t i = 0; i + 3 < img.size(); i += 4) for (std::size_t c = 0; c < 3; ++c) sums[c] += img[i + c];
        return true;
    };
    std::array<std::uint64_t, 3> reused{}, fresh{}, other{}, removed{}, unbound{};
    const std::uint32_t fresh_green = ms.add("handles/fresh-green", coloured(0, 1, 0), "Lit", false, false);
    const std::uint32_t fresh_red = ms.add("handles/fresh-red", coloured(1, 0, 0), "Lit", false, false);
    JAGE_CHECK(fresh_green == rn::MaterialStore::gpu_index(fresh_green) && fresh_red == rn::MaterialStore::gpu_index(fresh_red));
    JAGE_CHECK(channel_sums(green, reused) && channel_sums(fresh_green, fresh) && channel_sums(fresh_red, other));
    const std::uint64_t frame_stale = env.renderer->stats().stale_material_lookups;
    JAGE_CHECK(channel_sums(red, removed) && channel_sums(ms.default_material(), unbound));
    std::printf("    rgb sums: reused %llu %llu %llu, fresh %llu %llu %llu, red %llu %llu %llu, removed %llu %llu %llu, default %llu %llu %llu\n",
                static_cast<unsigned long long>(reused[0]), static_cast<unsigned long long>(reused[1]), static_cast<unsigned long long>(reused[2]),
                static_cast<unsigned long long>(fresh[0]), static_cast<unsigned long long>(fresh[1]), static_cast<unsigned long long>(fresh[2]),
                static_cast<unsigned long long>(other[0]), static_cast<unsigned long long>(other[1]), static_cast<unsigned long long>(other[2]),
                static_cast<unsigned long long>(removed[0]), static_cast<unsigned long long>(removed[1]), static_cast<unsigned long long>(removed[2]),
                static_cast<unsigned long long>(unbound[0]), static_cast<unsigned long long>(unbound[1]), static_cast<unsigned long long>(unbound[2]));
    JAGE_CHECK(reused == fresh && reused[1] > other[1] && reused[0] < other[0]);
    JAGE_CHECK(removed == unbound && removed != reused);
    JAGE_CHECK(env.renderer->stats().stale_material_lookups > frame_stale);

    // one slot freed again and again: every handle is new, and the slot retires when its generations run out
    const std::uint32_t first = ms.add("handles/churn", coloured(0, 0, 1), "Lit", false, false);
    const std::uint32_t slot = rn::MaterialStore::gpu_index(first);
    const std::size_t retired = ms.retired_count();
    bool same_slot = true, unique = true;
    std::uint32_t last = first;
    for (std::uint32_t k = 1; k < rn::MaterialStore::kGenerations; ++k) {
        JAGE_CHECK(ms.remove("handles/churn"));
        last = ms.add("handles/churn", coloured(0, 0, 1), "Lit", false, false);
        same_slot = same_slot && rn::MaterialStore::gpu_index(last) == slot;
        unique = unique && last != first && (last >> rn::MaterialStore::kSlotBits) == k;
    }
    JAGE_CHECK(same_slot && unique && ms.retired_count() == retired && ms.record(first) == nullptr);
    JAGE_CHECK(ms.remove("handles/churn"));
    const std::uint32_t after = ms.add("handles/churn", coloured(0, 0, 1), "Lit", false, false);
    std::printf("    slot %u: %u generations, then retired (%zu retired); the next material 0x%08x\n", slot, rn::MaterialStore::kGenerations, ms.retired_count(), after);
    JAGE_CHECK(ms.retired_count() == retired + 1 && ms.handle_at(slot) == rn::MaterialStore::kNoMaterial);
    JAGE_CHECK(rn::MaterialStore::gpu_index(after) != slot && ms.record(first) == nullptr && ms.record(last) == nullptr && ms.record(after) != nullptr);
}

// Graph variants and terrain twins share identical stage requests across variants, programs and jobs in flight, and build shadow stages lazily on first cast.
JAGE_TEST(memory, a_graph_materials_second_variant_reuses_stages_and_skips_shadow_stages_when_not_casting) {
    const jage::test::QuietDevices quiet;
    namespace r = jage::rhi;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    const rn::MaterialTextureLoader no_load;

    auto make_graph = [](const char* name, bool cast_shadows) {
        sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Lit);
        std::string err;
        JAGE_CHECK(sg::set_target(g, "cast_shadows", json::Value(cast_shadows), err));
        return g;
    };
    const sg::Graph g_nocast = make_graph("mem-graph-nocast", false);
    const sg::Graph g_cast = make_graph("mem-graph-cast", true);
    const sg::Graph g_flight = make_graph("mem-graph-flight", true);
    const sg::Graph g_pair = make_graph("mem-graph-pair", true);
    const sg::Graph g_sync = make_graph("mem-graph-sync", false);

    rn::RenderSettings settings = small_settings();
    settings.shadows = true;
    settings.sun_shadow_cache = false;

    std::vector<std::uint8_t> recorded;
    {
        r::record_pipelines(true);
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-graph-var-census", true);
        if (!jage::test::require_graphics_device(dev, "graph second variant census")) { r::record_pipelines(false); return; }
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        std::vector<std::string> issues;
        auto add_g = [&](const sg::Graph& g, const char* id) {
            const json::Value m = sg::default_material(g, id, id);
            const std::uint32_t h = rn::add_graph_material(renderer.materials(), renderer.textures(), id, g, id, m, no_load, sg::GenerateOptions{}, issues);
            JAGE_CHECK(h != 0);
            return h;
        };
        (void)add_g(g_nocast, "mem/graph-nocast");
        (void)add_g(g_cast, "mem/graph-cast");
        (void)add_g(g_flight, "mem/graph-flight");
        const std::uint32_t pair_op = add_g(g_pair, "mem/graph-pair-op");
        rn::GpuMaterial pair_clip_rec = *renderer.materials().record(pair_op);
        pair_clip_rec.flags |= rn::kAlphaClip;
        (void)renderer.materials().add("mem/graph-pair-clip", pair_clip_rec, std::string(renderer.materials().shader_of(pair_op)), false, false);
        const std::uint32_t sync_op = add_g(g_sync, "mem/graph-sync-op");
        rn::GpuMaterial sync_clip_rec = *renderer.materials().record(sync_op);
        sync_clip_rec.flags |= rn::kAlphaClip;
        (void)renderer.materials().add("mem/graph-sync-clip", sync_clip_rec, std::string(renderer.materials().shader_of(sync_op)), false, false);
        rn::GpuMaterial ter_rec;
        (void)renderer.materials().add("mem/terrain", ter_rec, std::string(rn::kTerrainShader), false, true);
        (void)renderer.materials().add("mem/terrain-holes", ter_rec, std::string(rn::kTerrainHolesShader), false, true);
        JAGE_CHECK(issues.empty());
        JAGE_CHECK(renderer.census(settings, listed_alone()) > 0);
        recorded = list_of_build(renderer);
        r::record_pipelines(false);
        JAGE_CHECK(!recorded.empty());
    }
    {
        std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-memory-graph-var-play", true);
        JAGE_CHECK(dev != nullptr);
        if (!dev) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        take_forms(renderer, recorded);
        const std::size_t replayed = r::replay_pipelines(*dev, recorded);
        JAGE_CHECK(replayed > 0);

        std::vector<std::string> issues;
        auto add_g = [&](const sg::Graph& g, const char* id) {
            const json::Value m = sg::default_material(g, id, id);
            const std::uint32_t h = rn::add_graph_material(renderer.materials(), renderer.textures(), id, g, id, m, no_load, sg::GenerateOptions{}, issues);
            JAGE_CHECK(h != 0);
            return h;
        };
        const std::uint32_t mat_nc = add_g(g_nocast, "mem/graph-nocast");
        const std::uint32_t mat_c = add_g(g_cast, "mem/graph-cast");
        const std::uint32_t mat_flight = add_g(g_flight, "mem/graph-flight");
        const std::uint32_t mat_pair_op = add_g(g_pair, "mem/graph-pair-op");
        const std::uint32_t mat_sync_op = add_g(g_sync, "mem/graph-sync-op");
        JAGE_CHECK(issues.empty());

        const std::string flight_shader(renderer.materials().shader_of(mat_flight));
        const rn::MaterialStore::GraphShader* flight_info = renderer.materials().graph_shader(flight_shader);
        JAGE_CHECK(flight_info != nullptr);
        const std::string flight_file = flight_info != nullptr ? flight_info->source_path : std::string();

        rn::GpuMaterial boot_nc_rec = *renderer.materials().record(mat_nc);
        boot_nc_rec.flags |= rn::kAlphaClip;
        const std::uint32_t mat_nc_boot = renderer.materials().add("mem/graph-nocast-boot", boot_nc_rec, std::string(renderer.materials().shader_of(mat_nc)), false, false);
        const std::uint32_t mat_nc_copy = renderer.materials().add("mem/graph-nocast-copy", *renderer.materials().record(mat_nc), std::string(renderer.materials().shader_of(mat_nc)), false, false);
        rn::GpuMaterial boot_c_rec = *renderer.materials().record(mat_c);
        boot_c_rec.flags |= rn::kAlphaClip;
        const std::uint32_t mat_c_boot = renderer.materials().add("mem/graph-cast-boot", boot_c_rec, std::string(renderer.materials().shader_of(mat_c)), false, false);
        rn::GpuMaterial pair_clip_rec = *renderer.materials().record(mat_pair_op);
        pair_clip_rec.flags |= rn::kAlphaClip;
        const std::uint32_t mat_pair_clip = renderer.materials().add("mem/graph-pair-clip", pair_clip_rec, std::string(renderer.materials().shader_of(mat_pair_op)), false, false);
        rn::GpuMaterial sync_clip_rec = *renderer.materials().record(mat_sync_op);
        sync_clip_rec.flags |= rn::kAlphaClip;
        const std::uint32_t mat_sync_clip = renderer.materials().add("mem/graph-sync-clip", sync_clip_rec, std::string(renderer.materials().shader_of(mat_sync_op)), false, false);
        rn::GpuMaterial ter_rec;
        const std::uint32_t mat_ter = renderer.materials().add("mem/terrain", ter_rec, std::string(rn::kTerrainShader), false, true);
        const std::uint32_t mat_ter_holes = renderer.materials().add("mem/terrain-holes", ter_rec, std::string(rn::kTerrainHolesShader), false, true);

        const std::uint32_t mesh = renderer.meshes().add_primitive("box", rn::make_cube(1));
        renderer.bind_mesh(9200, mesh);
        renderer.bind_material(9201, mat_nc_boot);
        renderer.bind_material(9202, mat_nc_copy);
        renderer.bind_material(9203, mat_c_boot);
        renderer.bind_material(9204, mat_c);
        renderer.bind_material(9205, mat_flight);
        renderer.bind_material(9206, mat_pair_clip);
        renderer.bind_material(9207, mat_pair_op);
        renderer.bind_material(9208, mat_ter);
        renderer.bind_material(9209, mat_ter_holes);
        renderer.bind_material(9211, mat_sync_clip);
        renderer.bind_material(9212, mat_sync_op);

        jage::ecs::World world;
        const jage::ecs::Entity cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0, 1, 5};
        const jage::ecs::Entity sun = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(sun)->rotation = {-0.353553f, 0.353553f, 0.146447f, 0.853553f};
        world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
        world.get<rn::Light>(sun)->shadows = true;

        auto spawn = [&](float x, float z, std::uint64_t mat_id, rn::ShadowCastingMode shadow_mode) {
            const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
            world.get<jage::scene::Transform>(e)->position = {x, 0, z};
            world.get<rn::MeshRenderer>(e)->mesh.id = 9200;
            world.get<rn::MeshRenderer>(e)->material.id = mat_id;
            world.get<rn::MeshRenderer>(e)->shadow_casting_mode = shadow_mode;
            return e;
        };
        const jage::ecs::Entity obj_nc = spawn(0, 0, 9201, rn::ShadowCastingMode::Off);
        const jage::ecs::Entity obj_c = spawn(2, 0, 9203, rn::ShadowCastingMode::Off);
        const jage::ecs::Entity obj_ter = spawn(-3, 0, 9208, rn::ShadowCastingMode::On);

        const jage::ecs::Entity probe = world.create<jage::scene::Transform, rn::ReflectionProbe>();
        world.get<jage::scene::Transform>(probe)->position = {0, 1, 0};
        rn::ReflectionProbe* pr = world.get<rn::ReflectionProbe>(probe);
        pr->type = rn::ReflectionProbeType::Realtime;
        pr->refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        pr->resolution = 16;
        pr->box_size = {20, 20, 20};

        // Boot frame primes variant 0 for nc/c graphs, the plain terrain program and probe capture pipelines synchronously.
        std::vector<std::uint8_t> image;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && error.empty());
        const std::uint32_t boot_shadows = renderer.stats().shadow_draws;
        jage::assets::Image probe_faces;
        JAGE_CHECK(renderer.capture_reflection_probe(world, settings, probe.id(), probe_faces, error) && error.empty());

        auto render_settled = [&](std::uint32_t min_shadows = 0) {
            std::uint32_t last_shadows = 0;
            bool drained = false;
            for (const jage::test::HangDeadline deadline; deadline.open();) {
                world.advance_tick();
                JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && error.empty());
                last_shadows = renderer.stats().shadow_draws;
                if (renderer.threaded_jobs_unfinished() == 0 && last_shadows >= min_shadows) {
                    if (drained) break;
                    drained = true;
                    continue;
                }
                drained = false;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return last_shadows;
        };
        auto collect_play_objects = [&](std::size_t& shaders_out, std::size_t& pipes_out, const char* tag) {
            shaders_out = pipes_out = 0;
            for (const r::NotedObject& o : r::take_noted_objects()) {
                if (o.kind == "shader") { ++shaders_out; std::printf("    [%s] shader built in play: %s (%s)\n", tag, o.name.c_str(), o.cause.c_str()); }
                else if (o.kind == "pipeline" || o.kind == "compute pipeline") { ++pipes_out; std::printf("    [%s] pipeline built in play: %s (%s)\n", tag, o.name.c_str(), o.cause.c_str()); }
            }
        };

        renderer.set_threaded_pipelines(true);
        r::note_objects(true);
        (void)r::take_noted_objects();

        // Non-casting opaque graph copy draws variant kLitGraphOpaque (0x20000000) for the first time in play.
        const jage::test::TempDir req_log("graph-second-variant-req.log", false);
        jage::shaders::set_request_log(req_log.path());
        world.get<rn::MeshRenderer>(obj_nc)->material.id = 9202;
        world.get<rn::MeshRenderer>(obj_c)->material.id = 9204;
        (void)render_settled();
        jage::shaders::set_request_log("");
        std::size_t nocast_shaders = 0, nocast_pipes = 0;
        collect_play_objects(nocast_shaders, nocast_pipes, "nocast-opaque");
        std::string req_text;
        (void)jage::platform::read_text(req_log.path(), req_text);
        const bool asked_shadow = req_text.find("\tvsShadow\t") != std::string::npos || req_text.find("\tfsShadow\t") != std::string::npos;
        const bool asked_vs = req_text.find("\tvsMain\t") != std::string::npos;

        // Shadow-casting graph material starts casting shadows in both variants (0x20000000 and 0).
        world.get<rn::MeshRenderer>(obj_c)->shadow_casting_mode = rn::ShadowCastingMode::On;
        (void)spawn(-2, 0, 9203, rn::ShadowCastingMode::On);
        const std::uint32_t cast_shadows = render_settled(boot_shadows + 1);
        std::size_t cast_shaders = 0, cast_pipes = 0;
        collect_play_objects(cast_shaders, cast_pipes, "cast-shadows");

        // Terrain holes twin reuses vsTerrain and vsTerrainShadow from plain terrain via renderer-wide cache.
        const jage::test::TempDir ter_log("graph-second-variant-ter.log", false);
        jage::shaders::set_request_log(ter_log.path());
        const jage::ecs::Entity obj_ter_holes = spawn(3, 0, 9209, rn::ShadowCastingMode::On);
        const std::uint32_t ter_shadows = render_settled(cast_shadows + 1);
        jage::shaders::set_request_log("");
        std::size_t ter_shaders = 0, ter_pipes = 0;
        collect_play_objects(ter_shaders, ter_pipes, "terrain-holes");
        std::string ter_text;
        (void)jage::platform::read_text(ter_log.path(), ter_text);
        const bool asked_ter_vs = ter_text.find("\tvsTerrain\t") != std::string::npos;
        const bool asked_ter_shadow_vs = ter_text.find("\tvsTerrainShadow\t") != std::string::npos;

        r::note_objects(false);
        renderer.set_threaded_pipelines(false);

        // Casting opaque graph unseen at boot with no wait and delayed worker: forward 0x20000000 and shadow 0 queue in flight together.
        renderer.set_threaded_pipelines(true, 0, 30000000);
        r::note_objects(true);
        (void)r::take_noted_objects();
        const jage::test::TempDir flight_log("graph-second-variant-flight.log", false);
        jage::shaders::set_request_log(flight_log.path());
        (void)spawn(0, -1, 9205, rn::ShadowCastingMode::On);
        const std::uint32_t flight_shadows = render_settled(ter_shadows + 1);
        jage::shaders::set_request_log("");
        std::size_t flight_shaders = 0, flight_pipes = 0;
        collect_play_objects(flight_shaders, flight_pipes, "flight-cast-opaque");
        std::string flight_text;
        (void)jage::platform::read_text(flight_log.path(), flight_text);
        bool asked_flight_clip_fs = false;
        for (std::size_t pos = 0; pos < flight_text.size();) {
            const std::size_t nl = flight_text.find("\n", pos);
            const std::string_view line(flight_text.data() + pos, (nl == std::string::npos ? flight_text.size() : nl) - pos);
            pos = nl == std::string::npos ? flight_text.size() : nl + 1;
            if (!flight_file.empty() && line.find(flight_file) != std::string_view::npos && line.find("\tfsMain\t") != std::string_view::npos && line.find("JAGE_GRAPH_OPAQUE=1") == std::string_view::npos)
                asked_flight_clip_fs = true;
        }

        // Two variants of one unseen graph queued on the same frame with no wait and delayed worker share vsMain in flight.
        (void)spawn(-1, -1, 9206, rn::ShadowCastingMode::Off);
        (void)spawn(1, -1, 9207, rn::ShadowCastingMode::Off);
        (void)render_settled();
        std::size_t pair_shaders = 0, pair_pipes = 0;
        collect_play_objects(pair_shaders, pair_pipes, "flight-pair");

        // A synchronous probe capture of a second variant while the first variant's finished job sits uncollected reuses its stages on the frame thread.
        const std::uint64_t main_thread = jage::platform::current_thread_id();
        const jage::ecs::Entity obj_sync = spawn(0, -3, 9211, rn::ShadowCastingMode::Off);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && error.empty());
        for (const jage::test::HangDeadline deadline; deadline.open() && renderer.threaded_jobs_unfinished() > 0;)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        JAGE_CHECK(renderer.threaded_jobs_unfinished() == 0);
        world.get<rn::MeshRenderer>(obj_sync)->material.id = 9212;
        (void)r::take_noted_objects();
        JAGE_CHECK(renderer.capture_reflection_probe(world, settings, probe.id(), probe_faces, error) && error.empty());
        std::size_t sync_frame_shaders = 0;
        for (const r::NotedObject& o : r::take_noted_objects()) {
            if (o.kind == "shader" && o.thread == main_thread) {
                ++sync_frame_shaders;
                std::printf("    [sync-capture] shader built on frame thread: %s (%s)\n", o.name.c_str(), o.cause.c_str());
            }
        }

        r::note_objects(false);
        renderer.set_threaded_pipelines(false);

        // An un-replayed graph turning shadow casting on in play builds only its shadow stages and pipeline off the frame and redraws cached shadows.
        world.get<rn::MeshRenderer>(obj_ter)->shadow_casting_mode = rn::ShadowCastingMode::Off;
        world.get<rn::MeshRenderer>(obj_ter_holes)->shadow_casting_mode = rn::ShadowCastingMode::Off;
        rn::RenderSettings cached_settings = settings;
        cached_settings.sun_shadow_cache = true;
        const sg::Graph g_late = make_graph("mem-graph-late-cast", true);
        const std::uint32_t mat_late = add_g(g_late, "mem/graph-late-cast");
        JAGE_CHECK(issues.empty());
        renderer.bind_material(9210, mat_late);
        const jage::ecs::Entity obj_late = spawn(0, -2, 9210, rn::ShadowCastingMode::Off);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, cached_settings, image, error) && error.empty());
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, cached_settings, image, error) && error.empty());
        const std::uint32_t steady_cached = renderer.stats().shadow_draws;

        renderer.set_threaded_pipelines(true, 2000000, 30000000);
        r::note_objects(true);
        (void)r::take_noted_objects();
        world.get<rn::MeshRenderer>(obj_late)->shadow_casting_mode = rn::ShadowCastingMode::On;
        std::uint32_t late_cached_draws = 0;
        std::size_t late_on_frame = 0, late_worker_shaders = 0;
        for (const jage::test::HangDeadline deadline; deadline.open();) {
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, cached_settings, image, error) && error.empty());
            const std::uint32_t frame_shadows = renderer.stats().shadow_draws;
            for (const r::NotedObject& o : r::take_noted_objects()) {
                if (o.kind != "shader" && o.kind != "pipeline" && o.kind != "compute pipeline") continue;
                if (o.thread == main_thread) ++late_on_frame;
                else if (o.kind == "shader") ++late_worker_shaders;
            }
            if (frame_shadows > 0 && renderer.threaded_jobs_unfinished() == 0) { late_cached_draws = frame_shadows; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        r::note_objects(false);
        renderer.set_threaded_pipelines(false);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, image, error) && error.empty());
        const std::uint32_t late_uncached = renderer.stats().shadow_draws;

        std::printf("    [graph-second-variant] replayed %zu, nocast s=%zu p=%zu vs=%d sh=%d, cast s=%zu p=%zu draws=%u, ter s=%zu p=%zu vs=%d shvs=%d draws=%u, flight s=%zu p=%zu clipfs=%d draws=%u, pair s=%zu p=%zu, sync_frame_s=%zu, late steady=%u cached=%u draws=%u on_frame=%zu worker_s=%zu\n",
                    replayed, nocast_shaders, nocast_pipes, asked_vs ? 1 : 0, asked_shadow ? 1 : 0,
                    cast_shaders, cast_pipes, cast_shadows,
                    ter_shaders, ter_pipes, asked_ter_vs ? 1 : 0, asked_ter_shadow_vs ? 1 : 0, ter_shadows,
                    flight_shaders, flight_pipes, asked_flight_clip_fs ? 1 : 0, flight_shadows,
                    pair_shaders, pair_pipes, sync_frame_shaders, steady_cached, late_cached_draws, late_uncached, late_on_frame, late_worker_shaders);
        JAGE_CHECK(nocast_shaders == 0 && nocast_pipes == 0 && !asked_vs && !asked_shadow);
        JAGE_CHECK(cast_shadows > boot_shadows && cast_shaders == 0 && cast_pipes == 0);
        JAGE_CHECK(ter_shadows > cast_shadows && ter_shaders == 0 && ter_pipes == 0 && !asked_ter_vs && !asked_ter_shadow_vs);
        JAGE_CHECK(flight_shadows > ter_shadows && flight_shaders == 0 && flight_pipes == 0 && !asked_flight_clip_fs);
        JAGE_CHECK(pair_shaders == 0 && pair_pipes == 0);
        JAGE_CHECK(sync_frame_shaders == 0);
        JAGE_CHECK(steady_cached == 0 && late_cached_draws >= 4 && late_uncached >= 4 && late_on_frame == 0 && late_worker_shaders == 2);
    }
}

namespace {
// A device whose memory is not the CPU's, whatever the one below it has: it keeps the names of the buffers made in mapped memory and in its own,
// and fails, stalls or runs full as a case asks.
class SplitMemoryDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    SplitMemoryDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "split-memory"), caps_(std::move(caps)) { caps_.unified_memory = false; }
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    jage::rhi::BufferHandle create_buffer(const jage::rhi::BufferDesc& d, std::span<const std::uint8_t> bytes) override {
        const bool own = d.memory == jage::rhi::MemoryKind::Device;
        if (own && d.may_fail && d.size > own_most.load()) return {};
        if (stall.load()) { stalled.fetch_add(1); while (stall.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        { const std::lock_guard lock(mutex_); (own ? own_ : mapped_).insert(std::string(d.name)); }
        return ForwardingDevice::create_buffer(d, bytes);
    }
    std::uint64_t submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> l) override {
        if (!refuse.load() && !paused.load()) return ForwardingDevice::submit(q, l);
        refused_.fetch_add(1);
        return ForwardingDevice::submitted_value(q);
    }
    void wait(jage::rhi::QueueType q, std::uint64_t v) override {
        ForwardingDevice::wait(q, v);
        if (hold.load()) given_up.fetch_add(1);
    }
    bool takes_work() override { asked.fetch_add(1); return !paused.load() && ForwardingDevice::takes_work(); }
    std::uint64_t refused_submits() const noexcept override { return refused_.load(); }
    std::string lost_reason() const override { return lost.load() ? std::string("lost by the test") : std::string(); }
    jage::rhi::SubmitState submit_state(jage::rhi::QueueType q, std::uint64_t v) const noexcept override {
        return lost.load() ? jage::rhi::SubmitState::Failed : hold.load() ? jage::rhi::SubmitState::Pending : ForwardingDevice::submit_state(q, v);
    }
    [[nodiscard]] bool only_own(const std::string& name) const { const std::lock_guard lock(mutex_); return own_.contains(name) && !mapped_.contains(name); }
    [[nodiscard]] bool made_mapped(const std::string& name) const { const std::lock_guard lock(mutex_); return mapped_.contains(name); }
    std::atomic<bool> refuse{false}, lost{false}, hold{false}, stall{false}, paused{false};
    std::atomic<std::uint32_t> stalled{0}, given_up{0}, asked{0};  // creates that stood, waits that ended with the value held, calls of takes_work
    std::atomic<std::uint64_t> own_most{~std::uint64_t{0}};

private:
    jage::rhi::Capabilities caps_;
    std::atomic<std::uint64_t> refused_{0};
    mutable std::mutex mutex_;
    std::set<std::string> own_, mapped_;
};
std::unique_ptr<SplitMemoryDevice> split_memory_device(std::string_view what) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device(std::string(what), true);
    if (!jage::test::require_graphics_device(native, what)) return nullptr;
    const jage::rhi::Capabilities caps = native->capabilities();
    return std::make_unique<SplitMemoryDevice>(std::move(native), caps);
}
jage::assets::MeshBlob two_level_ball(std::uint32_t segments) {
    jage::assets::MeshBlob blob;
    blob.lods.resize(2);
    blob.lods[0].mesh = rn::make_sphere(1, segments, segments / 2);
    blob.lods[1].mesh = rn::make_sphere(1, 9, 5);
    blob.lods[1].screen_fraction = 0.1f;
    return blob;
}
template <class Done> void until(const Done& done) { for (const jage::test::HangDeadline deadline; deadline.open() && !done();) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
bool named_wait(std::string_view cause) { const std::vector<std::string> all = jage::core::frame_load_waits().causes; return std::find(all.begin(), all.end(), cause) != all.end(); }
void pass_frames(jage::rhi::Device& dev, std::uint32_t n) { for (std::uint32_t f = 0; f < n; ++f) { dev.begin_frame(); dev.end_frame(); } }
}  // namespace

// Vertices and indices lie in the device's own memory where it is not the CPU's: the same picture, a level read back in a later call, no wait.
JAGE_TEST(memory, meshes_lie_in_the_devices_own_memory_where_the_cpu_has_another) {
    namespace r = jage::rhi;
    if (!jage::jobs::started()) jage::jobs::start();
    std::vector<std::uint8_t> images[2];
    for (const bool split : {false, true}) {
        std::unique_ptr<r::Device> native = split ? nullptr : jage::test::try_create_native_device("renderer-split-memory", true);
        std::unique_ptr<SplitMemoryDevice> watched = split ? split_memory_device("mesh memory") : nullptr;
        if (!split && !jage::test::require_graphics_device(native, "mesh memory")) return;
        if (split && watched == nullptr) return;
        r::Device& dev = split ? static_cast<r::Device&>(*watched) : *native;
        rn::Renderer renderer(dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        const jage::assets::MeshBlob blob = two_level_ball(32);
        jage::assets::MeshPrimitive two_uv = rn::make_cube(1);
        two_uv.uv2 = two_uv.uv0;
        const std::uint32_t before = dev.frame_stats().gpu_waits;
        rn::MeshStore& meshes = renderer.meshes();
        const rn::MeshHandle ball = meshes.add("split/ball", blob), sheet = meshes.add_primitive("split/uv2", two_uv);
        JAGE_CHECK(ball != 0 && sheet != 0 && dev.frame_stats().gpu_waits == before);
        std::vector<float> positions;
        std::vector<std::uint32_t> indices;
        const bool shared = dev.capabilities().unified_memory;
        const rn::MeshStore::LodRead first = meshes.read_lod_triangles(ball, 1, positions, indices);
        JAGE_CHECK((first == rn::MeshStore::LodRead::Ready || (!shared && first == rn::MeshStore::LodRead::Pending)) && dev.frame_stats().gpu_waits == before);  // a fast card is done within the call
        for (int f = 0; f < 3; ++f) JAGE_CHECK(renderer.render_to_image(world, small_settings(), images[split ? 1 : 0], error));
        const rn::MeshStore::LodRead later = first == rn::MeshStore::LodRead::Ready ? first : meshes.read_lod_triangles(ball, 1, positions, indices);
        JAGE_CHECK(later == rn::MeshStore::LodRead::Ready && indices == blob.lods[1].mesh.indices && positions.size() == blob.lods[1].mesh.positions.size() * 3);
        JAGE_CHECK(meshes.read_lod_triangles(ball, 0, positions, indices) == rn::MeshStore::LodRead::Ready && indices == blob.lods[0].mesh.indices);
        std::size_t outside = 0;
        const std::vector<r::BufferHandle> pages = meshes.pages();
        for (const r::BufferHandle page : pages) if (page.valid() && !dev.in_device_memory(page)) ++outside;
        std::printf("    %s, %s memory: %zu of %zu pages outside the device's memory\n", dev.capabilities().device_name.c_str(), shared ? "one" : "its own", outside, pages.size());
        JAGE_CHECK(outside == 0);
        if (watched != nullptr)
            for (const char* name : {"geometry-pool", "mesh-uv23", "zero-vertex-stream", "default-vertex"}) {
                const bool own = watched->only_own(name);
                if (!own) std::printf("    %s lies in mapped memory\n", name);
                JAGE_CHECK(own);
            }
        JAGE_CHECK(dev.gpu_errors() == 0);
    }
    JAGE_CHECK(images[0] == images[1]);
}

// Loader threads bring three times their limit onto the device while no frame passes; the frame then takes the meshes over and holds what they held.
JAGE_TEST(memory, loader_threads_finish_meshes_while_the_frame_stands_still) {
    namespace r = jage::rhi;
    for (const bool split : {false, true}) {
        std::unique_ptr<r::Device> native = split ? nullptr : jage::test::try_create_native_device("renderer-loaders", true);
        std::unique_ptr<SplitMemoryDevice> watched = split ? split_memory_device("the loaders' uploads") : nullptr;
        if (!split && !jage::test::require_graphics_device(native, "the loaders' uploads")) return;
        if (split && watched == nullptr) return;
        r::Device& dev = split ? static_cast<r::Device&>(*watched) : *native;
        const bool shared = dev.capabilities().unified_memory;
        constexpr std::uint32_t kThreads = 4, kMeshes = 24;
        constexpr std::uint64_t kLimit = std::uint64_t{4} << 20;
        const std::vector<rn::MeshStore::PreparedLod> levels = rn::MeshStore::prepare(two_level_ball(64));
        const std::uint64_t bytes = rn::MeshStore::upload_bytes(levels);
        rn::MeshStore store(dev);
        rn::LoadUploads uploads(dev, jage::test::room_of(kLimit));
        std::array<rn::LoadedMesh, kThreads * kMeshes> made;
        const std::uint64_t frame = dev.frame_index();
        std::atomic<std::uint32_t> bad{0};
        std::vector<std::thread> loaders;
        for (std::uint32_t t = 0; t < kThreads; ++t)
            loaders.emplace_back([&, t] {
                rn::LoadUploads::Batch batch(uploads);
                for (std::uint32_t i = 0; i < kMeshes; ++i) {
                    if (i % 6 == 5) store.give_up(store.load(batch, levels));  // a load nobody wants any more
                    if (!(made[t * kMeshes + i] = store.load(batch, levels)).valid()) bad.fetch_add(1);
                }
                const rn::LoadUploads::Ticket last = batch.submit();
                if (!uploads.wait(last)) bad.fetch_add(1);
            });
        for (std::thread& t : loaders) t.join();
        const rn::LoadUploads::Stats stats = uploads.stats();
        std::size_t open = 0;
        for (const rn::LoadedMesh& m : made) if (m.ticket.state() != rn::UploadState::Done) ++open;
        std::printf("    %s memory: %u meshes of %llu KiB on %u threads, %llu KiB copied in %llu batches, %llu KiB at most on their way, %llu waits, %zu not done\n", shared ? "one" : "its own", kThreads * kMeshes,
                    static_cast<unsigned long long>(bytes / 1024), kThreads, static_cast<unsigned long long>(stats.completed_bytes / 1024), static_cast<unsigned long long>(stats.completed_batches),
                    static_cast<unsigned long long>(stats.peak / 1024), static_cast<unsigned long long>(stats.waits), open);
        JAGE_CHECK(bad.load() == 0 && open == 0 && dev.frame_index() == frame && stats.in_flight == 0 && stats.failed_batches == 0);
        JAGE_CHECK(shared ? stats.completed_batches == 0 : stats.completed_bytes > 3 * kLimit && stats.peak <= kLimit);
        std::set<std::pair<std::uint32_t, std::uint64_t>> places;
        std::size_t wrong = 0;
        std::vector<float> positions, want;
        std::vector<std::uint32_t> indices;
        for (const rn::GpuVertex& v : levels[1].vertices) want.insert(want.end(), {v.px, v.py, v.pz});
        dev.begin_frame();
        for (std::size_t i = 0; i < made.size(); ++i) {
            uploads.order_frame(made[i].ticket);
            const rn::MeshHandle h = store.hand_over("loader/" + std::to_string(i), std::move(made[i]));
            JAGE_CHECK(h != 0 && store.mesh(h)->lods.size() == 2 && store.mesh(h)->bounds_radius > 0);
            for (const rn::GpuLod& g : store.mesh(h)->lods) places.insert({g.page, g.vertex_offset});
            if (store.read_lod_triangles(h, 1, positions, indices, true) != rn::MeshStore::LodRead::Ready || positions != want || indices != levels[1].indices) ++wrong;
        }
        dev.end_frame();
        JAGE_CHECK(places.size() == made.size() * 2 && wrong == 0 && dev.gpu_errors() == 0);
        JAGE_CHECK(store.hand_over("loader/0", rn::LoadedMesh{}) == store.find("loader/0"));  // the key's mesh stays
    }
}

namespace {
void draw_wider_coarse_level(bool together) {
    if (!jage::jobs::started()) jage::jobs::start();
    const auto dev = split_memory_device("wider coarse level");
    if (!dev) return;
    rn::Renderer renderer(*dev);
    std::string error;
    jage::ecs::World world;
    rn::TestScene scene;
    if (!renderer.init(error) || !rn::build_test_scene(renderer, world, scene, error)) { JAGE_CHECK(false); return; }
    auto& store = renderer.meshes();
    rn::LoadUploads uploads(*dev);
    jage::assets::MeshBlob blob;
    blob.lods.push_back({rn::make_cube(1), 0, 1});
    blob.lods.push_back({rn::make_cube(3), 0, 0.1f});
    const auto load = [&](const jage::assets::MeshBlob& source, std::size_t first) {
        rn::LoadedMesh loaded;
        bool done = false;
        std::thread loader([&] {
            rn::LoadUploads::Batch batch(uploads);
            loaded = store.load(batch, rn::MeshStore::prepare(source, first));
            if (loaded.valid()) done = uploads.wait(batch.submit());
        });
        loader.join();
        JAGE_CHECK(loaded.valid() && done);
        return loaded;
    };
    auto full = blob;
    full.lods.resize(1);
    auto first = load(together ? blob : full, 0);
    const auto handle = store.hand_over("wide/levels", std::move(first));
    if (handle == 0) { store.give_up(std::move(first)); JAGE_CHECK(false); return; }
    if (!together) {
        auto coarse = load(blob, 1);
        store.watch(handle);
        if (!store.hand_over_levels(handle, std::move(coarse))) { store.give_up(std::move(coarse)); JAGE_CHECK(false); return; }
        JAGE_CHECK(store.take_changed() == std::vector<rn::MeshHandle>{handle});  // the cull tables place its renderers again
    }
    const auto* mesh = store.mesh(handle);
    JAGE_CHECK(mesh && mesh->lods.size() == 2 && !mesh->partial && mesh->bounds_min.x == -0.5f && mesh->bounds_max.x == 0.5f);
    if (scene.entities.size() <= 4) { JAGE_CHECK(false); return; }
    const auto entity = scene.entities[4];
    renderer.bind_mesh(world.get_read<rn::MeshRenderer>(entity)->mesh.id, handle);
    auto settings = rn::test_scene_settings();
    settings.cull_stage = rn::CullStage::Cpu;
    settings.shadows = false;
    settings.lod_cross_fade = false;
    std::vector<std::uint8_t> image;
    for (const auto wanted : {0u, 1u}) {
        world.get<rn::MeshRenderer>(entity)->lod_bias = wanted == 0 ? 4.0f : -4.0f;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, image, error));
        JAGE_CHECK(std::ranges::any_of(renderer.buckets(), [&](const rn::Bucket& b) {
            return b.mesh == handle && b.lod == wanted && b.instance_count != 0;
        }));
    }
}
}  // namespace

JAGE_TEST(memory, a_complete_upload_draws_a_wider_coarse_level) { draw_wider_coarse_level(true); }
JAGE_TEST(memory, a_full_level_takes_a_wider_coarse_level_afterwards) { draw_wider_coarse_level(false); }

namespace {
rn::LoadedMesh load_mesh_levels(rn::MeshStore& store, rn::LoadUploads& uploads, std::span<const rn::MeshStore::PreparedLod> levels) {
    rn::LoadedMesh result;
    bool done = false;
    std::thread loader([&] {
        rn::LoadUploads::Batch batch(uploads);
        result = store.load(batch, levels);
        if (result.valid()) done = uploads.wait(batch.submit());
    });
    loader.join();
    JAGE_CHECK(!result.valid() || done);
    return result;
}
}  // namespace

JAGE_TEST(memory, both_load_orders_keep_the_whole_mesh_size_with_a_wider_coarse_level) {
    const auto dev = split_memory_device("level boxes");
    if (!dev) return;
    rn::MeshStore store(*dev);
    rn::LoadUploads uploads(*dev);
    jage::assets::MeshBlob blob;
    blob.lods.push_back({rn::make_cube(2), 0, 1});
    blob.lods.push_back({rn::make_cube(4), 0, 0.3f});
    const auto data = rn::MeshStore::prepare(blob);
    const std::span<const rn::MeshStore::PreparedLod> levels(data);
    auto whole = load_mesh_levels(store, uploads, levels);
    const auto reference = store.hand_over("boxes/whole", std::move(whole));
    if (!reference) { store.give_up(std::move(whole)); JAGE_CHECK(false); return; }
    JAGE_CHECK(store.mesh(reference)->cull_min().x == -2 && store.mesh(reference)->cull_max().x == 2);
    auto full = blob;
    full.lods.resize(1);
    const auto fresh = store.add_prepared("boxes/first-run", rn::MeshStore::prepare(full));
    JAGE_CHECK(fresh && store.add_levels(fresh, levels.last(1)));
    JAGE_CHECK(fresh && store.mesh(fresh)->cull_min().x == -2 && store.mesh(fresh)->cull_max().x == 2);
    for (const auto first : {0u, 1u}) {
        auto initial = load_mesh_levels(store, uploads, levels.subspan(first, 1));
        const auto id = store.hand_over(first ? "boxes/coarse" : "boxes/fine", std::move(initial));
        if (!id) { store.give_up(std::move(initial)); JAGE_CHECK(false); return; }
        const auto* mesh = store.mesh(id);
        const auto same = [&] {
            return mesh && mesh->bounds_min.x == -1 && mesh->bounds_max.x == 1 &&
                   mesh->bounds_radius == store.mesh(reference)->bounds_radius &&
                   mesh->cull_min().x == -2 && mesh->cull_max().x == 2;
        };
        JAGE_CHECK(same() && mesh->partial && mesh->level_number(0) == first);
        auto other = load_mesh_levels(store, uploads, levels.subspan(1u - first, 1));
        if (!store.hand_over_levels(id, std::move(other))) { store.give_up(std::move(other)); JAGE_CHECK(false); return; }
        JAGE_CHECK(same() && !mesh->partial && mesh->lods.size() == 2);
    }
}

JAGE_TEST(memory, handing_over_either_part_rejoins_the_original_switches) {
    const auto dev = split_memory_device("joined switches");
    if (!dev) return;
    rn::MeshStore store(*dev);
    rn::LoadUploads uploads(*dev);
    const auto make = [](float scale) {
        jage::assets::MeshBlob blob;
        for (const float f : {1.0f, 0.75f, 0.5f, 0.25f}) blob.lods.push_back({rn::make_cube(2), 0, f * scale});
        return rn::MeshStore::prepare(blob);
    };
    const auto a = make(1), b = make(0.5f);
    const rn::MeshStore::PreparedLod sparse[] = {a[0], a[2], a[3]}, ends[] = {b[0], b[3]};
    auto left = load_mesh_levels(store, uploads, sparse);
    auto right = load_mesh_levels(store, uploads, ends);
    const auto first = store.hand_over("join/first", std::move(left));
    const auto second = store.hand_over("join/second", std::move(right));
    if (!first || !second) { store.give_up(std::move(left)); store.give_up(std::move(right)); JAGE_CHECK(false); return; }
    const std::uint32_t parts[] = {first, second};
    store.join_levels(parts);
    const auto* mesh = store.mesh(first);
    const auto check = [&](std::size_t i, float f) { return i < mesh->lods.size() && std::abs(mesh->lods[i].screen_fraction - f) < 0.00001f; };
    JAGE_CHECK(check(1, 0.375f) && mesh->resident_slot(1) == 1 && mesh->level_number(1) == 2);
    auto middle = load_mesh_levels(store, uploads, std::span(b).subspan(1, 2));
    if (!store.hand_over_levels(second, std::move(middle))) { store.give_up(std::move(middle)); JAGE_CHECK(false); return; }
    JAGE_CHECK(check(1, 0.25f) && check(2, 0.125f));
    auto gap = load_mesh_levels(store, uploads, std::span(a).subspan(1, 1));
    if (!store.hand_over_levels(first, std::move(gap))) { store.give_up(std::move(gap)); JAGE_CHECK(false); return; }
    JAGE_CHECK(check(1, 0.375f) && check(2, 0.25f) && check(3, 0.125f));
    store.release(second);
    JAGE_CHECK(check(1, 0.75f) && check(2, 0.5f) && check(3, 0.25f));
}

JAGE_TEST(memory, loading_names_bad_levels_and_drops_duplicates_quietly) {
    const auto dev = split_memory_device("level diagnostics");
    if (!dev) return;
    rn::MeshStore store(*dev);
    rn::LoadUploads uploads(*dev);
    jage::assets::MeshBlob blob;
    blob.lods.push_back({rn::make_cube(2), 0, 1});
    blob.lods.push_back({rn::make_cube(1), 0, 0.3f});
    auto data = rn::MeshStore::prepare(blob);
    const std::span<const rn::MeshStore::PreparedLod> levels(data);
    auto coarse = load_mesh_levels(store, uploads, levels.last(1));
    const auto id = store.hand_over("duplicate/coarse", std::move(coarse));
    if (!id) { store.give_up(std::move(coarse)); JAGE_CHECK(false); return; }
    struct Seen { std::atomic<unsigned> lines{0}, bounds{0}, numbers{0}; } seen;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* out) {
        if (d.message.find("refused levels") == std::string_view::npos) return;
        auto& counts = *static_cast<Seen*>(out);
        ++counts.lines;
        if (d.message.find("vertex outside the chain bounds") != std::string_view::npos) ++counts.bounds;
        if (d.message.find("level outside the chain") != std::string_view::npos) ++counts.numbers;
    }, &seen);
    const auto serial = store.serial();
    auto duplicate = load_mesh_levels(store, uploads, levels.last(1));
    const bool taken = store.hand_over_levels(id, std::move(duplicate));
    const bool kept = duplicate.valid();
    store.give_up(std::move(duplicate));
    const bool added = store.add_levels(id, levels.last(1)) || store.add_levels(id, {}) || load_mesh_levels(store, uploads, {}).valid();
    const auto repeated = seen.lines.load();
    data[0].vertices.front().px = 4;
    auto outside = load_mesh_levels(store, uploads, levels.first(1));
    data[0].level = 2;
    auto beyond = load_mesh_levels(store, uploads, levels.first(1));
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(!taken && kept && !added && repeated == 0 && store.serial() == serial);
    JAGE_CHECK(!outside.valid() && !beyond.valid() && seen.lines == 2 && seen.bounds == 1 && seen.numbers == 1);
    store.give_up(std::move(outside));
    store.give_up(std::move(beyond));
}

JAGE_TEST(memory, loader_threads_fill_the_gaps_of_a_resident_mesh_in_place) {
    const auto dev = split_memory_device("level hand-over");
    if (!dev) return;
    rn::MeshStore store(*dev);
    store.share(std::make_shared<rn::GeometryPool>(*dev, true));
    rn::LoadUploads uploads(*dev);
    jage::assets::MeshBlob blob;
    blob.lods.push_back({rn::make_cube(2), 0, 1});
    blob.lods.push_back({rn::make_cube(1.5f), 0, 0.5f});
    blob.lods.push_back({rn::make_cube(1.25f), 0, 0.25f});
    blob.lods.push_back({rn::make_cube(1), 0, 0.1f});
    using Levels = std::span<const rn::MeshStore::PreparedLod>;
    const auto data = rn::MeshStore::prepare(blob);
    const Levels levels(data);
    const auto load = [&](Levels span) { return load_mesh_levels(store, uploads, span); };
    auto coarse = load(levels.last(2));
    const auto id = store.hand_over("arrival/chain", std::move(coarse));
    const auto* mesh = store.mesh(id);
    if (!mesh || mesh->lods.size() != 2) { JAGE_CHECK(false); return; }
    JAGE_CHECK(!coarse.valid() && mesh->level_number(0) == 2 && mesh->level_number(1) == 3);
    JAGE_CHECK(mesh->bounds_min.x == -1 && mesh->bounds_max.x == 1);
    const auto radius = mesh->bounds_radius;
    const auto offset = mesh->lods.front().vertex_offset;
    const auto original = mesh->geometry;
    const auto before = store.serial();
    const auto refuse = [&](rn::LoadedMesh& other) {
        const auto serial = store.serial();
        JAGE_CHECK(other.valid() && !store.hand_over_levels(id, std::move(other)));
        JAGE_CHECK(other.valid() && store.serial() == serial);
        store.give_up(std::move(other));
        JAGE_CHECK(!other.valid());
    };
    auto broken = data;
    broken[0].vertices.front().px = 3;
    JAGE_CHECK(!load(Levels(broken).first(1)).valid());
    broken[0] = data[0];
    broken[0].indices.front() = static_cast<std::uint32_t>(broken[0].vertices.size());
    JAGE_CHECK(!load(Levels(broken).first(1)).valid());
    auto foreign = blob;
    foreign.lods[1].screen_fraction = 0.4f;
    const auto another = rn::MeshStore::prepare(foreign);
    auto wrong = load(Levels(another).first(1));
    refuse(wrong);
    foreign = blob;
    foreign.lods[0].mesh = rn::make_cube(4);
    const auto wide = rn::MeshStore::prepare(foreign);
    auto outside = load(Levels(wide).first(1));
    refuse(outside);

    rn::LoadUploads::Batch batch(uploads);
    auto failed = store.load(batch, levels.subspan(1, 1));
    JAGE_CHECK(failed.valid() && failed.ticket.state() == rn::UploadState::Open);
    JAGE_CHECK(!store.hand_over_levels(id, std::move(failed)) && failed.valid());
    dev->refuse.store(true);
    const auto ticket = batch.submit();
    dev->refuse.store(false);
    JAGE_CHECK(ticket.state() == rn::UploadState::Failed);
    refuse(failed);
    JAGE_CHECK(store.serial() == before && mesh->lods.size() == 2 && mesh->geometry == original && mesh->level_number(0) == 2);

    auto fine = load(levels.first(1));
    const auto geometry = fine.mesh.geometry;
    JAGE_CHECK(store.hand_over_levels(id, std::move(fine)) && !fine.valid());
    if (mesh->lods.size() != 3) { JAGE_CHECK(false); return; }
    JAGE_CHECK(store.serial() == before + 1 && mesh->geometry == geometry && geometry != original);
    JAGE_CHECK(mesh->level_number(0) == 0 && mesh->level_number(1) == 2 && mesh->lods[1].screen_fraction == 0.5f);
    JAGE_CHECK(mesh->lods[1].vertex_offset == offset && mesh->bounds_radius == radius && store.find("arrival/chain") == id);
    const auto moved = store.take_moved();
    JAGE_CHECK(moved.size() == 1 && moved.front() == id);
    auto duplicate = load(levels.first(1));
    refuse(duplicate);
    auto middle = load(levels.subspan(1, 1));
    JAGE_CHECK(store.hand_over_levels(id, std::move(middle)) && !middle.valid());
    if (mesh->lods.size() != 4) { JAGE_CHECK(false); return; }
    JAGE_CHECK(store.mesh(id) == mesh && !mesh->partial && store.serial() == before + 2 && store.take_moved().empty());
    JAGE_CHECK(mesh->bounds_min.x == -1 && mesh->bounds_max.x == 1 && mesh->bounds_radius == radius);
    JAGE_CHECK(mesh->geometry == geometry && mesh->lods[2].vertex_offset == offset);
    for (std::size_t i = 0; i < levels.size(); ++i) JAGE_CHECK(mesh->lods[i].screen_fraction == levels[i].screen_fraction);
}

// A load that failed or is still copied is never handed over, and its blocks go to nobody before the copy ended.
JAGE_TEST(memory, a_block_waits_for_its_copy_and_a_failed_load_says_so) {
    const std::unique_ptr<SplitMemoryDevice> dev = split_memory_device("the loaders' failures");
    if (dev == nullptr) return;
    const std::vector<rn::MeshStore::PreparedLod> levels = rn::MeshStore::prepare(two_level_ball(16));
    const std::uint32_t over = dev->frames_in_flight() + 2;
    rn::MeshStore store(*dev);
    store.share(std::make_shared<rn::GeometryPool>(*dev, true));
    rn::LoadUploads uploads(*dev);
    rn::LoadUploads::Batch batch(uploads);
    dev->hold.store(true);
    rn::LoadedMesh first = store.load(batch, levels);
    JAGE_CHECK(first.valid() && first.ticket.state() == rn::UploadState::Open && store.hand_over("late", std::move(first)) == 0 && first.valid());
    (void)batch.submit();
    rn::LoadedMesh second = store.load(batch, levels);  // the same bytes: the first copy still runs, so nobody shares it
    JAGE_CHECK(first.ticket.state() == rn::UploadState::Copying && second.blocks[0].valid() && second.blocks[0].offset != first.blocks[0].offset);
    const std::uint64_t place = first.blocks[0].offset;
    store.give_up(std::move(first));
    pass_frames(*dev, over);
    store.pool_collect();
    rn::LoadedMesh third = store.load(batch, levels);
    JAGE_CHECK(third.blocks[0].valid() && third.blocks[0].offset != place);
    (void)batch.submit();
    dev->hold.store(false);
    pass_frames(*dev, over);
    store.pool_collect();
    JAGE_CHECK(uploads.wait(second.ticket));
    const rn::MeshHandle taken = store.hand_over("second", std::move(second));
    std::vector<float> positions;
    std::vector<std::uint32_t> indices;
    dev->refuse.store(true);
    const rn::MeshStore::LodRead unread = store.read_lod_triangles(taken, 1, positions, indices, true);
    dev->refuse.store(false);
    JAGE_CHECK(unread == rn::MeshStore::LodRead::None && indices.empty());
    JAGE_CHECK(store.read_lod_triangles(taken, 1, positions, indices, true) == rn::MeshStore::LodRead::Ready && indices == levels[1].indices);
    rn::LoadedMesh fourth = store.load(batch, levels);  // now it is shared: nothing to copy
    JAGE_CHECK(taken != 0 && !fourth.blocks[0].valid() && fourth.mesh.lods[0].vertex_offset == store.mesh(taken)->lods[0].vertex_offset && fourth.ticket.state() == rn::UploadState::Done);
    store.give_up(std::move(fourth));
    const std::vector<rn::MeshStore::PreparedLod> other = rn::MeshStore::prepare(two_level_ball(12));
    rn::LoadedMesh again = store.load(batch, other);
    JAGE_CHECK(again.blocks[0].valid() && again.blocks[0].offset == place);
    dev->refuse.store(true);
    const rn::LoadUploads::Ticket refused = batch.submit();
    dev->refuse.store(false);
    JAGE_CHECK(refused.state() == rn::UploadState::Failed && again.ticket == refused && !uploads.wait(refused) && store.hand_over("refused", std::move(again)) == 0 && again.valid());
    store.give_up(std::move(again));
    JAGE_CHECK(uploads.wait(third.ticket));
    store.give_up(std::move(third));
    dev->hold.store(true);
    rn::LoadedMesh last = store.load(batch, other);
    (void)batch.submit();
    JAGE_CHECK(last.ticket.state() == rn::UploadState::Copying);
    dev->lost.store(true);
    JAGE_CHECK(last.ticket.state() == rn::UploadState::Failed && !uploads.wait(last.ticket) && store.hand_over("lost", std::move(last)) == 0 && last.valid());
    store.give_up(std::move(last));
    dev->lost.store(false);
    dev->hold.store(false);
    JAGE_CHECK(uploads.stats().failed_batches == 2 && uploads.stats().in_flight == 0);
    JAGE_CHECK(store.remove("second"));
    pass_frames(*dev, over);
    store.pool_collect();
    JAGE_CHECK(store.pool_used() == 0);
}

// A device that pauses after a hang refuses every list: a loader keeps its copies until the device takes work, or is lost.
JAGE_TEST(memory, a_load_waits_out_a_pause_of_the_device_with_its_copies) {
    namespace r = jage::rhi;
    const std::unique_ptr<SplitMemoryDevice> dev = split_memory_device("the loaders' pause");
    if (dev == nullptr) return;
    rn::MeshStore store(*dev);
    store.share(std::make_shared<rn::GeometryPool>(*dev, true));
    rn::LoadUploads uploads(*dev);
    std::atomic<bool> through{false};
    const auto load = [&](rn::LoadedMesh& to, std::uint32_t segments) {
        const std::vector<rn::MeshStore::PreparedLod> levels = rn::MeshStore::prepare(two_level_ball(segments));
        rn::LoadUploads::Batch batch(uploads);
        to = store.load(batch, levels);
        (void)batch.submit();
        through.store(true);
    };
    rn::LoadedMesh kept, gone;
    dev->paused.store(true);
    std::thread loader([&] { load(kept, 16); });
    until([&] { return through.load() || dev->asked.load() > 3; });
    JAGE_CHECK(!through.load() && uploads.stats().failed_batches == 0);
    dev->paused.store(false);
    loader.join();
    JAGE_CHECK(uploads.wait(kept.ticket) && dev->refused_submits() == 0 && store.hand_over("kept", std::move(kept)) != 0);
    through.store(false);
    dev->paused.store(true);
    const std::uint32_t asked = dev->asked.load();
    loader = std::thread([&] { load(gone, 12); });
    until([&] { return through.load() || dev->asked.load() > asked + 3; });
    JAGE_CHECK(!through.load());
    dev->lost.store(true);
    loader.join();
    JAGE_CHECK(gone.ticket.state() == rn::UploadState::Failed && uploads.stats().failed_batches == 1);
    store.give_up(std::move(gone));
    dev->lost.store(false);
    dev->paused.store(false);
#if defined(__APPLE__)
    if (dev->capabilities().backend == r::Backend::Metal) {
        r::metal_faults::fail_list_submits(1, r::metal_faults::ListFailure::Recovery);
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, {}));
        until([&] { return dev->gpu_pauses().count == 1; });
        rn::LoadedMesh after;
        load(after, 20);
        JAGE_CHECK(uploads.wait(after.ticket) && dev->gpu_pauses().count == 1 && dev->gpu_pauses().ns >= 250'000'000 && uploads.stats().failed_batches == 1);
        JAGE_CHECK(store.hand_over("after", std::move(after)) != 0);
    }
#endif
}

// A texture made and one a script writes while the device pauses after a hang have their texels once it goes on.
JAGE_TEST(memory, a_texture_of_the_pause_after_a_hang_has_its_texels) {
    namespace r = jage::rhi;
    for (const bool hang : {false, true}) {
        auto native = jage::test::try_create_native_device("textures in a pause", true);
        if (!jage::test::require_graphics_device(native, "textures in a pause")) return;
        const auto caps = native->capabilities();
        if (hang && caps.backend != r::Backend::Metal) return;
        r::testing::PausableDevice dev(std::move(native), caps);
        rn::Renderer renderer(dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        const std::uint64_t id = renderer.create_texture("written", 16, 16, rn::TextureFormat::RGBA8, false, false);
        JAGE_CHECK(id != 0 && renderer.apply_texture(id));
        renderer.submit_texture_uploads();
        dev.wait_idle();
        const std::uint64_t refused = dev.refused_submits();
        dev.pause(hang);
        const std::vector<rn::Color32> blue(16 * 16, rn::Color32{10, 20, 240, 255});
        JAGE_CHECK(!dev.takes_work() && renderer.runtime_texture(id)->set_pixels32(0, 0, 16, 16, blue) && renderer.apply_texture(id));
        renderer.submit_texture_uploads();
        const std::uint64_t written = renderer.texture_uploads_requested();
        JAGE_CHECK(!renderer.texture_uploads_done(written));
        std::array<jage::assets::Image, 2> red;
        for (std::size_t m = 0; m < red.size(); ++m) {
            red[m].width = red[m].height = 16u >> m;
            for (std::uint32_t i = 0; i < red[m].width * red[m].height; ++i) red[m].pixels.insert(red[m].pixels.end(), {240, 20, 10, 255});
        }
        const auto asked = dev.asked.load();
        std::atomic<bool> made{false};
        std::thread end([&] {
            until([&] { return made.load() || dev.asked.load() > asked; });
            dev.resume();
        });
        JAGE_CHECK(renderer.textures().add_mips("made", red) != 0);  // two levels take the direct copy path
        made.store(true);
        end.join();
        until([&] { return dev.takes_work(); });
        renderer.submit_texture_uploads();
        dev.wait_idle();
        renderer.submit_texture_uploads();
        const auto lost = dev.refused_submits() - refused;
        JAGE_CHECK(renderer.texture_uploads_done(written) && !renderer.texture_upload_failed(written) && lost == 0);
        std::printf("    %s pause: %llu refused submits, two texture levels and one script write\n", hang ? "injected" : "simulated", static_cast<unsigned long long>(lost));
        if (lost != 0) continue;  // no read-back of a texture whose transition was refused
        const auto pixels = jage::renderer_test::texels(dev, renderer.textures().texture(rn::Renderer::texture_reference(id)), 0, 16, 16);
        JAGE_CHECK(pixels.size() == blue.size() * sizeof(rn::Color32) && std::memcmp(pixels.data(), blue.data(), pixels.size()) == 0);
        for (std::uint32_t m = 0; m < red.size(); ++m)
            JAGE_CHECK(jage::renderer_test::texels(dev, renderer.textures().texture("made"), m, red[m].width, red[m].height) == red[m].pixels);
        dev.wait_idle();
    }
}

// A part the frame's thread asks for goes ahead of the loaders that wait for room.
JAGE_TEST(memory, the_frames_part_goes_ahead_of_the_loaders_that_wait) {
    const std::unique_ptr<SplitMemoryDevice> dev = split_memory_device("the loaders' line");
    if (dev == nullptr) return;
    constexpr std::uint64_t kLimit = std::uint64_t{1} << 20;
    rn::LoadUploads uploads(*dev, jage::test::room_of(kLimit));
    std::mutex mutex;
    std::vector<std::string> order;
    std::vector<std::thread> threads;
    {
        rn::LoadUploads::Batch full(uploads);
        JAGE_CHECK(full.reserve(kLimit).valid());
        const auto wait_for = [&](std::uint64_t n) { while (uploads.stats().waits < n) std::this_thread::sleep_for(std::chrono::milliseconds(1)); };
        const auto ask = [&](std::string name, std::uint64_t bytes, rn::LoadUploads::Wait how) {
            threads.emplace_back([&, name, bytes, how] {
                rn::LoadUploads::Batch batch(uploads);
                const bool got = batch.reserve(bytes, how).valid();
                const std::lock_guard lock(mutex);
                order.push_back(got ? name : "none");
            });
        };
        ask("loader", kLimit, rn::LoadUploads::Wait::Yes);
        wait_for(1);
        ask("larger than the limit", 2 * kLimit, rn::LoadUploads::Wait::Yes);
        wait_for(2);
        ask("frame", kLimit, rn::LoadUploads::Wait::First);
        wait_for(3);
        JAGE_CHECK(!rn::LoadUploads::Batch(uploads).reserve(16, rn::LoadUploads::Wait::No).valid());
    }
    for (std::thread& t : threads) t.join();
    JAGE_CHECK((order == std::vector<std::string>{"frame", "loader", "larger than the limit"}) && uploads.stats().in_flight == 0);
}

// The same for a whole mesh, and the frame thread's waits for room and for a loader's page have their names.
JAGE_TEST(memory, a_mesh_the_frame_waits_for_goes_ahead_and_its_waits_are_named) {
    using Wait = rn::LoadUploads::Wait;
    const std::unique_ptr<SplitMemoryDevice> dev = split_memory_device("the frame's mesh");
    if (dev == nullptr) return;
    const std::vector<rn::MeshStore::PreparedLod> levels = rn::MeshStore::prepare(two_level_ball(64));
    constexpr std::uint64_t kLimit = std::uint64_t{256} << 10;  // room for one of them
    std::mutex mutex;
    std::vector<std::string> order;
    std::vector<rn::LoadUploads::Ticket> copies;
    std::vector<std::thread> threads;
    rn::LoadUploads uploads(*dev, jage::test::room_of(kLimit));
    const auto load = [&](const rn::MeshStore& store, std::string name, Wait how, bool frame) {
        threads.emplace_back([&, from = &store, name, how, frame] {
            std::optional<jage::core::FrameThread> frames;
            if (frame) frames.emplace("the test's frame");
            rn::LoadUploads::Batch batch(uploads);
            rn::LoadedMesh m = from->load(batch, levels, how);
            {
                const std::lock_guard lock(mutex);
                order.push_back(m.valid() ? name : "none");
                copies.push_back(m.ticket);
            }
            from->give_up(std::move(m));
        });
    };
    const auto join = [&] {
        for (std::thread& t : threads) t.join();
        threads.clear();
        if (order.size() == 2) std::printf("    %s then %s, %llu bytes in flight after join\n", order[0].c_str(), order[1].c_str(), static_cast<unsigned long long>(uploads.stats().in_flight));
        for (const auto& ticket : copies) JAGE_CHECK(uploads.wait(ticket));
        copies.clear();
    };
    jage::core::reset_frame_load_waits();
    rn::MeshStore store(*dev);
    {
        rn::LoadUploads::Batch full(uploads);
        JAGE_CHECK(full.reserve(kLimit).valid());
        load(store, "loader", Wait::Yes, false);
        until([&] { return uploads.stats().waits == 1; });
        load(store, "frame", Wait::First, true);
        until([&] { return uploads.stats().waits == 2; });
    }
    join();
    JAGE_CHECK((order == std::vector<std::string>{"frame", "loader"}));
    JAGE_CHECK(uploads.stats().in_flight == 0);
    JAGE_CHECK(named_wait("room for the copies of a load"));
    // a thread that has not come to its wait when the page is there names none: again with a longer pause
    int pause = 5;
    for (const jage::test::HangDeadline deadline; deadline.open() && !named_wait("a page of the geometry pool"); pause *= 2) {
        rn::MeshStore fresh(*dev);
        dev->stalled.store(0);
        dev->stall.store(true);
        load(fresh, "maker", Wait::Yes, false);
        until([&] { return dev->stalled.load() == 1; });
        load(fresh, "page", Wait::Yes, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(pause));
        dev->stall.store(false);
        join();
    }
    JAGE_CHECK(named_wait("a page of the geometry pool") && std::find(order.begin(), order.end(), "none") == order.end() && dev->gpu_errors() == 0);
}

// The device gives a wait up while the copy runs: the ticket, its staging and its block stay as they are until the value completed.
JAGE_TEST(memory, a_copy_that_runs_stays_copying_when_a_wait_is_given_up) {
    const std::unique_ptr<SplitMemoryDevice> dev = split_memory_device("a wait given up");
    if (dev == nullptr) return;
    const std::vector<rn::MeshStore::PreparedLod> levels = rn::MeshStore::prepare(two_level_ball(16));
    rn::MeshStore store(*dev);
    rn::LoadUploads uploads(*dev);
    rn::LoadUploads::Batch batch(uploads);
    dev->hold.store(true);
    rn::LoadedMesh mesh = store.load(batch, levels);
    const rn::LoadUploads::Ticket ticket = batch.submit();
    std::atomic<int> said{-1};
    std::thread waiter([&] { said.store(uploads.wait(ticket) ? 1 : 0); });
    until([&] { return dev->given_up.load() >= 3 || said.load() != -1; });
    const rn::LoadUploads::Stats during = uploads.stats();
    std::printf("    %u waits given up, the waiter %s, %llu KiB of staging taken, %llu batches failed\n", dev->given_up.load(), said.load() == -1 ? "still waits" : "went on", static_cast<unsigned long long>(during.in_flight / 1024),
                static_cast<unsigned long long>(during.failed_batches));
    JAGE_CHECK(said.load() == -1 && ticket.state() == rn::UploadState::Copying && during.in_flight != 0 && during.failed_batches == 0);
    dev->hold.store(false);
    waiter.join();
    JAGE_CHECK(said.load() == 1 && uploads.stats().in_flight == 0 && store.hand_over("given-up", std::move(mesh)) != 0);
}

// A level without indices or without vertices is refused before anything is copied: a copy of no bytes is an error of the device.
JAGE_TEST(memory, an_empty_part_of_a_level_queues_no_copy) {
    const std::unique_ptr<SplitMemoryDevice> dev = split_memory_device("an empty level");
    if (dev == nullptr) return;
    static std::atomic<std::uint32_t> errors{0}, refused{0};
    errors.store(0);
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) {
        if (d.severity == jage::core::Severity::Error) errors.fetch_add(1);
        if (d.severity == jage::core::Severity::Warning && d.message.find("refused levels") != std::string_view::npos) refused.fetch_add(1);
    }, nullptr);
    for (const bool no_vertices : {false, true}) {
        refused.store(0);
        std::vector<rn::MeshStore::PreparedLod> levels = rn::MeshStore::prepare(two_level_ball(16));
        levels[1].indices.clear();
        if (no_vertices) levels[1].vertices.clear();
        rn::MeshStore store(*dev);
        rn::LoadUploads uploads(*dev);
        rn::LoadUploads::Batch batch(uploads);
        rn::LoadedMesh mesh = store.load(batch, levels);
        (void)batch.submit();
        JAGE_CHECK(!mesh.valid() && refused.load() == 1 && errors.load() == 0 && uploads.stats().peak == 0);
        JAGE_CHECK(store.hand_over("ball", std::move(mesh)) == 0 && store.find("ball") == 0);
    }
    jage::core::set_diagnostic_sink(before, user);
}

// The device's memory is full: smaller pages, then pages in mapped memory with one warning, and the same picture.
JAGE_TEST(memory, a_full_device_puts_meshes_into_mapped_memory_and_says_it_once) {
    if (!jage::jobs::started()) jage::jobs::start();
    std::vector<std::uint8_t> images[2];
    for (const bool full : {false, true}) {
        const std::unique_ptr<SplitMemoryDevice> dev = split_memory_device("a full device");
        if (dev == nullptr) return;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        if (full) dev->own_most.store(1024);
        static std::atomic<std::uint32_t> told{0};
        told.store(0);
        void* user = nullptr;
        const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { if (d.message.find("graphics memory is full") != std::string_view::npos) told.fetch_add(1); }, nullptr);
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        JAGE_CHECK(renderer.meshes().add("full/ball", two_level_ball(32)) != 0);
        for (int f = 0; f < 2; ++f) JAGE_CHECK(renderer.render_to_image(world, small_settings(), images[full ? 1 : 0], error));
        jage::core::set_diagnostic_sink(before, user);
        std::printf("    %s: %u warnings, pages %s\n", full ? "full" : "with room", told.load(), dev->made_mapped("geometry-pool") ? "mapped" : "the device's own");
        JAGE_CHECK(told.load() == (full ? 1u : 0u) && dev->made_mapped("geometry-pool") == full && dev->gpu_errors() == 0);
    }
    JAGE_CHECK(images[0] == images[1]);
}

// Meshes with at most 65,535 vertices upload 16-bit indices (2 bytes/index), larger meshes stay 32-bit (4 bytes/index),
// and both render pixel-identical to an all-u32 path across lit, shadow-cast, skinned and decal-projected passes.
JAGE_TEST(memory, meshes_under_65536_vertices_upload_u16_indices_and_render_pixel_identical_to_u32) {
    namespace r = jage::rhi;
    r::DeviceDesc dd;
    dd.validation = false;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != r::Backend::Null, "u16 index buffer upload")) return;

    const auto make_grid = [](std::uint32_t cols, std::uint32_t rows, float width, float depth, float y_scale) {
        jage::assets::MeshPrimitive mp;
        const std::size_t n = static_cast<std::size_t>(cols) * rows;
        mp.positions.resize(n);
        mp.normals.resize(n);
        mp.uv0.resize(n);
        for (std::uint32_t r = 0; r < rows; ++r) {
            const float v = static_cast<float>(r) / static_cast<float>(rows - 1);
            for (std::uint32_t c = 0; c < cols; ++c) {
                const float u = static_cast<float>(c) / static_cast<float>(cols - 1);
                const std::size_t idx = static_cast<std::size_t>(r) * cols + c;
                const float x = (u - 0.5f) * width;
                const float z = (v - 0.5f) * depth;
                const float y = y_scale * std::sin(u * 6.2831853f) * std::cos(v * 6.2831853f);
                mp.positions[idx] = {x, y, z};
                mp.normals[idx] = {0.0f, 1.0f, 0.0f};
                mp.uv0[idx] = {u, v};
            }
        }
        mp.indices.reserve(static_cast<std::size_t>(cols - 1) * (rows - 1) * 6);
        for (std::uint32_t r = 0; r < rows - 1; ++r) {
            for (std::uint32_t c = 0; c < cols - 1; ++c) {
                const std::uint32_t i0 = r * cols + c;
                const std::uint32_t i1 = i0 + 1;
                const std::uint32_t i2 = i0 + cols;
                const std::uint32_t i3 = i2 + 1;
                mp.indices.insert(mp.indices.end(), {i0, i2, i1, i1, i2, i3});
            }
        }
        return mp;
    };

    const auto pad_vertices = [](jage::assets::MeshPrimitive mp, std::uint32_t target_vertices) {
        if (mp.positions.size() >= target_vertices) return mp;
        const std::size_t cur = mp.positions.size();
        mp.positions.resize(target_vertices, {0.0f, -100.0f, 0.0f});
        if (!mp.normals.empty()) mp.normals.resize(target_vertices, {0.0f, 1.0f, 0.0f});
        if (!mp.tangents.empty()) mp.tangents.resize(target_vertices, {1.0f, 0.0f, 0.0f, 1.0f});
        if (!mp.uv0.empty()) mp.uv0.resize(target_vertices, {0.0f, 0.0f});
        if (!mp.uv1.empty()) mp.uv1.resize(target_vertices, {0.0f, 0.0f});
        if (!mp.colors.empty()) mp.colors.resize(target_vertices, {1.0f, 1.0f, 1.0f, 1.0f});
        if (!mp.joints.empty()) mp.joints.resize(static_cast<std::size_t>(target_vertices) * 4, 0);
        if (!mp.weights.empty()) {
            mp.weights.resize(static_cast<std::size_t>(target_vertices) * 4, 0.0f);
            for (std::size_t v = cur; v < target_vertices; ++v) mp.weights[v * 4] = 1.0f;
        }
        return mp;
    };

    // 250x240 = 60,000 vertices (<= 65,535 -> u16); 280x250 = 70,000 vertices (> 65,535 -> u32)
    const jage::assets::MeshPrimitive mesh60 = make_grid(250, 240, 3.0f, 3.0f, 0.08f);
    const jage::assets::MeshPrimitive mesh70 = make_grid(280, 250, 3.0f, 3.0f, 0.08f);
    JAGE_CHECK(mesh60.positions.size() == 60000 && mesh70.positions.size() == 70000);

    // 1. Buffer size checks: 60k, 65,535 (boundary), 65,536 (boundary), 70k
    {
        rn::MeshStore store(*dev);
        const std::vector<rn::GpuVertex> v60 = rn::MeshStore::interleave(mesh60);
        const std::vector<rn::GpuVertex> v70 = rn::MeshStore::interleave(mesh70);
        const r::BufferHandle vb60 = store.upload_vertices(v60);
        const r::BufferHandle vb70 = store.upload_vertices(v70);
        const std::uint32_t id60 = store.set_runtime(0, "u16-60k", vb60, 60000, mesh60.indices, {-2, -1, -2}, {2, 1, 2});
        const std::uint32_t id70 = store.set_runtime(0, "u32-70k", vb70, 70000, mesh70.indices, {-2, -1, -2}, {2, 1, 2});
        const rn::GpuLod& l60 = store.mesh(id60)->lods[0];
        const rn::GpuLod& l70 = store.mesh(id70)->lods[0];
        const std::uint64_t bytes60 = dev->buffer_size(l60.indices);
        const std::uint64_t bytes70 = dev->buffer_size(l70.indices);
        const std::uint64_t expect60 = static_cast<std::uint64_t>(l60.index_count) * 2;
        const std::uint64_t expect70 = static_cast<std::uint64_t>(l70.index_count) * 4;
        std::printf("    60k index buffer: %llu bytes (expect %llu for %u indices); 70k: %llu bytes (expect %llu for %u indices)\n",
                    static_cast<unsigned long long>(bytes60), static_cast<unsigned long long>(expect60), l60.index_count,
                    static_cast<unsigned long long>(bytes70), static_cast<unsigned long long>(expect70), l70.index_count);
        JAGE_CHECK(l60.index_type == r::IndexType::UInt16 && bytes60 == expect60);
        JAGE_CHECK(l70.index_type == r::IndexType::UInt32 && bytes70 == expect70);

        // Exact boundary: 65,535 vertices -> u16 (max index 65,534 < 0xFFFF); 65,536 vertices -> u32
        const std::vector<std::uint32_t> boundary_idx = {0, 1, 2, 0, 2, 3, 65532, 65533, 65534, 65532, 65534, 0};
        const std::uint32_t id_b16 = store.set_runtime(0, "u16-65535", vb70, 65535, boundary_idx, {-1, -1, -1}, {1, 1, 1});
        const std::uint32_t id_b32 = store.set_runtime(0, "u32-65536", vb70, 65536, boundary_idx, {-1, -1, -1}, {1, 1, 1});
        JAGE_CHECK(store.mesh(id_b16)->lods[0].index_type == r::IndexType::UInt16 && dev->buffer_size(store.mesh(id_b16)->lods[0].indices) == boundary_idx.size() * 2);
        JAGE_CHECK(store.mesh(id_b32)->lods[0].index_type == r::IndexType::UInt32 && dev->buffer_size(store.mesh(id_b32)->lods[0].indices) == boundary_idx.size() * 4);

        // read_lod_triangles round-trip on both pooled and standalone meshes
        std::vector<float> rp60, rp70;
        std::vector<std::uint32_t> ri60, ri70;
        JAGE_CHECK(store.read_lod_triangles(id60, 0, rp60, ri60, true) == rn::MeshStore::LodRead::Ready && ri60 == mesh60.indices);
        JAGE_CHECK(store.read_lod_triangles(id70, 0, rp70, ri70, true) == rn::MeshStore::LodRead::Ready && ri70 == mesh70.indices);

        dev->destroy(vb60);
        dev->destroy(vb70);
    }

    // 2. Render both u16 and all-u32 paths (lit + shadows + skinned caster + mesh decal) and verify max channel diff == 0
    const auto render_pass = [&](bool force_all_u32, rn::DecalSettings::Technique technique, std::vector<std::uint8_t>& out) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        rn::DecalSettings ds;
        ds.technique = technique;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(ds));

        const jage::assets::MeshPrimitive m60 = force_all_u32 ? pad_vertices(mesh60, 65536) : mesh60;
        const jage::assets::MeshPrimitive m70 = mesh70;
        jage::assets::MeshPrimitive cube = rn::make_cube(0.7f);
        cube.joints.assign(cube.positions.size() * 4, 0);
        cube.weights.assign(cube.positions.size() * 4, 0.0f);
        for (std::size_t v = 0; v < cube.positions.size(); ++v) cube.weights[v * 4] = 1.0f;
        if (force_all_u32) cube = pad_vertices(cube, 65536);

        jage::assets::MeshPrimitive decal_quad;
        decal_quad.positions = {{-0.55f, 0.0f, -0.55f}, {0.55f, 0.0f, -0.55f}, {0.55f, 0.0f, 0.55f}, {-0.55f, 0.0f, 0.55f}};
        decal_quad.normals = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
        decal_quad.uv0 = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        decal_quad.indices = {0, 2, 1, 0, 3, 2};
        if (force_all_u32) decal_quad = pad_vertices(decal_quad, 65536);

        const std::uint32_t h60 = renderer.meshes().add_primitive("idx-60k", m60);
        const std::uint32_t h70 = renderer.meshes().add_primitive("idx-70k", m70);
        const std::uint32_t hcube = renderer.meshes().add_primitive("idx-skin-cube", cube);
        const std::uint32_t hdecal = renderer.meshes().add_primitive("idx-decal-quad", decal_quad);
        const r::IndexType want_small = force_all_u32 ? r::IndexType::UInt32 : r::IndexType::UInt16;
        JAGE_CHECK(renderer.meshes().mesh(h60)->lods[0].index_type == want_small);
        JAGE_CHECK(renderer.meshes().mesh(h70)->lods[0].index_type == r::IndexType::UInt32);
        JAGE_CHECK(renderer.meshes().mesh(hcube)->lods[0].index_type == want_small);
        JAGE_CHECK(renderer.meshes().mesh(hdecal)->lods[0].index_type == want_small);

        renderer.bind_mesh(965301, h60);
        renderer.bind_mesh(965302, h70);
        renderer.bind_mesh(965303, hcube);
        renderer.bind_mesh(965304, hdecal);

        jage::assets::MeshBlob skin_blob;
        jage::assets::LodLevel slod;
        slod.mesh = cube;
        skin_blob.lods.push_back(std::move(slod));
        const jage::assets::Mat4 inv_bind[1] = {};
        JAGE_CHECK(renderer.bind_skin(965303, skin_blob, inv_bind));
        renderer.set_pose_source([](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) {
            if (bones.empty()) return false;
            bones[0] = rn::Mat4::translation(0.25f, 0.15f, -0.1f);
            return true;
        });

        rn::MaterialAsset lit_a;
        lit_a.shader = "Lit";
        lit_a.surface.base_color = {0.72f, 0.78f, 0.65f, 1.0f};
        lit_a.surface.smoothness = 0.25f;
        rn::MaterialAsset lit_b;
        lit_b.shader = "Lit";
        lit_b.surface.base_color = {0.58f, 0.66f, 0.82f, 1.0f};
        lit_b.surface.smoothness = 0.35f;
        rn::MaterialAsset decal_mat;
        decal_mat.shader = "Decal";
        decal_mat.decal.affects_albedo = true;
        decal_mat.decal.affects_normal = false;
        decal_mat.decal.affects_maos = false;
        decal_mat.textures["Base_Map"] = "solid-red";
        decal_mat.decal.mesh_bias_type = rn::DecalMeshBiasType::ViewBias;
        decal_mat.decal.mesh_view_bias = 0.05f;
        const rn::MaterialTextureLoader red_loader = [](std::string_view, jage::assets::Image& img) {
            img.width = img.height = 4;
            img.pixels.clear();
            for (int k = 0; k < 16; ++k) img.pixels.insert(img.pixels.end(), {255, 0, 0, 255});
            return true;
        };
        std::vector<std::string> mat_issues;
        renderer.bind_material(965311, rn::add_material_asset(renderer.materials(), renderer.textures(), "idx-lit-a", lit_a, {}, mat_issues));
        renderer.bind_material(965312, rn::add_material_asset(renderer.materials(), renderer.textures(), "idx-lit-b", lit_b, {}, mat_issues));
        renderer.bind_decal_material(965313, rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), "idx-decal", decal_mat, red_loader, mat_issues));

        jage::ecs::World world;
        const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(cam_t);
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 3.2f, 4.4f};
        world.get<jage::scene::Transform>(cam)->rotation = {-0.30f, 0.0f, 0.0f, 0.9539392f};
        world.get<rn::Camera>(cam)->fov = 50.0f;

        const jage::ecs::TypeId sun_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = world.create(sun_t);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-55.0f, 25.0f, 0.0f);
        rn::Light* sun_l = world.get<rn::Light>(sun);
        sun_l->kind = rn::LightKind::Directional;
        sun_l->color = {1.0f, 1.0f, 1.0f};
        rn::set_reference_intensity(*sun_l, 3.0f);
        sun_l->shadows = true;

        const jage::ecs::TypeId mr_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e60 = world.create(mr_t);
        world.get<jage::scene::Transform>(e60)->position = {-1.65f, 0.0f, 0.0f};
        world.get<rn::MeshRenderer>(e60)->mesh.id = 965301;
        world.get<rn::MeshRenderer>(e60)->material.id = 965311;

        const jage::ecs::Entity e70 = world.create(mr_t);
        world.get<jage::scene::Transform>(e70)->position = {1.65f, 0.0f, 0.0f};
        world.get<rn::MeshRenderer>(e70)->mesh.id = 965302;
        world.get<rn::MeshRenderer>(e70)->material.id = 965312;

        const jage::ecs::TypeId sk_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::SkinnedMesh>()};
        const jage::ecs::Entity esk = world.create(sk_t);
        world.get<jage::scene::Transform>(esk)->position = {-1.4f, 0.85f, 0.1f};
        world.get<rn::MeshRenderer>(esk)->mesh.id = 965303;
        world.get<rn::MeshRenderer>(esk)->material.id = 965312;

        const jage::ecs::Entity edec = world.create(mr_t);
        world.get<jage::scene::Transform>(edec)->position = {-1.65f, 0.09f, 0.35f};
        world.get<rn::MeshRenderer>(edec)->mesh.id = 965304;
        world.get<rn::MeshRenderer>(edec)->material.id = 965313;

        rn::RenderSettings settings = small_settings();
        settings.width = 128;
        settings.height = 128;
        settings.shadows = true;
        settings.post = false;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, out, error) && error.empty());
        JAGE_CHECK(renderer.skin_stats().dispatches >= 1);
        JAGE_CHECK(renderer.stats().decal_meshes == 1);
    };

    for (const rn::DecalSettings::Technique technique : {rn::DecalSettings::Technique::DBuffer, rn::DecalSettings::Technique::ScreenSpace}) {
        std::vector<std::uint8_t> img_u16, img_u32;
        render_pass(false, technique, img_u16);
        render_pass(true, technique, img_u32);
        JAGE_CHECK(img_u16.size() == img_u32.size() && !img_u16.empty());
        int max_diff = 0;
        std::size_t diff_pixels = 0;
        for (std::size_t i = 0; i + 3 < img_u16.size(); i += 4) {
            int pmax = 0;
            for (std::size_t c = 0; c < 4; ++c) pmax = std::max(pmax, std::abs(static_cast<int>(img_u16[i + c]) - static_cast<int>(img_u32[i + c])));
            if (pmax > 0) ++diff_pixels;
            max_diff = std::max(max_diff, pmax);
        }
        std::size_t red_decal_pixels = 0, lit_pixels = 0;
        int max_r_excess = -255;
        for (std::size_t i = 0; i + 3 < img_u16.size(); i += 4) {
            const int r0 = img_u16[i], g0 = img_u16[i + 1], b0 = img_u16[i + 2];
            if (r0 + g0 + b0 > 60) ++lit_pixels;
            max_r_excess = std::max(max_r_excess, r0 - std::max(g0, b0));
            if (r0 > g0 + 30 && r0 > b0 + 30) ++red_decal_pixels;
        }
        std::printf("    technique %d: max_channel_diff=%d diff_pixels=%zu/%zu lit=%zu red=%zu max_r_excess=%d\n",
                    static_cast<int>(technique), max_diff, diff_pixels, img_u16.size() / 4, lit_pixels, red_decal_pixels, max_r_excess);
        JAGE_CHECK(max_diff == 0 && lit_pixels > 1000 && red_decal_pixels > 20);
    }
}

// Bind, free and rebind 10,000 meshes: MeshStore reuses freed slots so its slot count stays bounded, and kept stale handles resolve to nothing.
JAGE_TEST(memory, mesh_store_reuses_freed_slots_and_refuses_stale_handles) {
    jage::rhi::DeviceDesc nd;
    nd.backend = jage::rhi::Backend::Null;
    nd.name = "mesh-store-reuse";
    std::unique_ptr<jage::rhi::Device> null_dev = jage::rhi::create_device(nd);
    JAGE_CHECK(null_dev != nullptr);
    if (null_dev == nullptr) return;
    rn::MeshStore store(*null_dev);
    const jage::assets::MeshPrimitive tri = rn::make_cube(1.0f);
    const std::uint32_t first = store.add_primitive("churn/first", tri);
    JAGE_CHECK(first != 0 && store.mesh(first) != nullptr && store.live_count() == 1);
    JAGE_CHECK(store.remove("churn/first") && store.live_count() == 0);
    std::vector<std::uint32_t> stale{first};
    for (int i = 0; i < 10'000; ++i) {
        const std::string key = "churn/" + std::to_string(i);
        const std::uint32_t h = store.add_primitive(key, tri);
        JAGE_CHECK(h != 0 && store.mesh(h) != nullptr);
        if (i == 0 || i == 100 || i == 4096 || i == 9999) stale.push_back(h);
        JAGE_CHECK(store.remove(key));
        if ((i & 255) == 255) {
            null_dev->begin_frame();
            null_dev->end_frame();
            store.pool_collect();
        }
    }
    const std::uint32_t live = store.add_primitive("churn/live", tri);
    const std::uint64_t stale_before = store.stale_lookups();
    for (const std::uint32_t h : stale) JAGE_CHECK(store.mesh(h) == nullptr);
    const std::uint64_t stale_after = store.stale_lookups();
    // mutating or releasing a stale handle never affects the live occupant of its reused slot
    store.set_runtime_bounds(first, {-99.0f, -99.0f, -99.0f}, {99.0f, 99.0f, 99.0f});
    store.release(first);
    JAGE_CHECK(store.mesh(live) != nullptr && store.mesh(live)->bounds_max.x < 10.0f);
    std::printf("  after 10000 bind/free/rebind cycles: count=%zu live=%zu free=%zu live_handle=0x%08x first_stale=0x%08x stale_lookups=%llu\n",
                store.count(), store.live_count(), store.free_count(), live, first, static_cast<unsigned long long>(stale_after));
    JAGE_CHECK(store.count() == 1 && store.live_count() == 1 && store.free_count() == 0);
    JAGE_CHECK(rn::MeshStore::handle_slot(live) == rn::MeshStore::handle_slot(first));
    JAGE_CHECK(rn::MeshStore::handle_generation(live) != rn::MeshStore::handle_generation(first));
    JAGE_CHECK(stale_before == 0 && stale_after == stale.size());
    // runtime/procedural release and reallocate also stay bounded
    const std::vector<rn::GpuVertex> gv = rn::MeshStore::interleave(tri);
    const jage::rhi::BufferHandle vb = store.upload_vertices(gv);
    const std::uint32_t idx3[3] = {0, 1, 2};
    std::uint32_t rt_stale = store.set_runtime(0, "churn/rt0", vb, static_cast<std::uint32_t>(gv.size()), idx3, {-1, -1, -1}, {1, 1, 1});
    store.release(rt_stale);
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t h = store.set_runtime(0, "churn/rt", vb, static_cast<std::uint32_t>(gv.size()), idx3, {-1, -1, -1}, {1, 1, 1});
        JAGE_CHECK(h != 0 && store.mesh(h) != nullptr && store.mesh(rt_stale) == nullptr);
        store.release(h);
    }
    JAGE_CHECK(store.count() <= 2 && store.live_count() == 1 && store.free_count() <= 1);
    // levels that arrive for a freed mesh do not land on the mesh that took its slot
    {
        rn::MeshStore::PreparedLod level;
        level.vertices = gv;
        level.indices = tri.indices;
        const std::span<const rn::MeshStore::PreparedLod> one(&level, 1);
        const rn::MeshHandle freed = store.add_prepared("levels/freed", one);
        JAGE_CHECK(freed != 0 && store.remove("levels/freed") && store.find("levels/freed") == 0);
        const rn::MeshHandle taker = store.add_prepared("levels/taker", one);
        JAGE_CHECK(rn::MeshStore::handle_slot(taker) == rn::MeshStore::handle_slot(freed) && taker != freed);
        JAGE_CHECK(!store.add_levels(freed, one) && store.mesh(taker) != nullptr && store.mesh(taker)->lods.size() == 1);
        const rn::MeshHandle pair[2] = {freed, taker};
        store.join_levels(pair);
        JAGE_CHECK(store.add_levels(taker, one) && store.mesh(taker)->lods.size() == 2);
        JAGE_CHECK(store.remove("levels/taker") && store.live_count() == 1);
    }
    // freeing one slot 16384 times retires it instead of wrapping generation back to 0
    {
        rn::MeshStore wrap_store(*null_dev);
        const std::uint32_t h0 = wrap_store.set_runtime(0, "wrap/0", vb, static_cast<std::uint32_t>(gv.size()), idx3, {-1, -1, -1}, {1, 1, 1});
        JAGE_CHECK(rn::MeshStore::handle_slot(h0) == 1 && rn::MeshStore::handle_generation(h0) == 0);
        wrap_store.release(h0);
        std::uint32_t h_last = 0;
        for (std::uint32_t g = 1; g <= rn::MeshStore::kGenMask; ++g) {
            const std::uint32_t h = wrap_store.set_runtime(0, "wrap/step", vb, static_cast<std::uint32_t>(gv.size()), idx3, {-1, -1, -1}, {1, 1, 1});
            JAGE_CHECK(rn::MeshStore::handle_slot(h) == 1 && rn::MeshStore::handle_generation(h) == g);
            if (g == rn::MeshStore::kGenMask) h_last = h;
            wrap_store.release(h);
        }
        JAGE_CHECK(wrap_store.count() == 1 && wrap_store.live_count() == 0 && wrap_store.free_count() == 0);
        const std::uint32_t h_next = wrap_store.set_runtime(0, "wrap/next", vb, static_cast<std::uint32_t>(gv.size()), idx3, {-1, -1, -1}, {1, 1, 1});
        JAGE_CHECK(rn::MeshStore::handle_slot(h_next) == 2 && rn::MeshStore::handle_generation(h_next) == 0);
        JAGE_CHECK(wrap_store.count() == 2 && wrap_store.live_count() == 1 && wrap_store.free_count() == 0);
        JAGE_CHECK(wrap_store.mesh(h0) == nullptr && wrap_store.mesh(h_last) == nullptr && wrap_store.mesh(h_next) != nullptr);
        JAGE_CHECK(wrap_store.stale_lookups() == 2);
        std::printf("  after %u frees of slot 1: retired count=%zu free=%zu next_slot=%u next_gen=%u stale_lookups=%llu\n",
                    rn::MeshStore::kGenMask + 1u, wrap_store.count(), wrap_store.free_count(),
                    rn::MeshStore::handle_slot(h_next), rn::MeshStore::handle_generation(h_next),
                    static_cast<unsigned long long>(wrap_store.stale_lookups()));
        wrap_store.release(h_next);
    }
    null_dev->destroy(vb);
    // real GPU frame: a stale handle draws nothing and is counted in stale_mesh_lookups
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("mesh-store-stale-frame", true);
    if (!jage::test::require_graphics_device(dev, "mesh store stale handle frame")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string rerr;
    JAGE_CHECK(renderer.init(rerr));
    jage::ecs::World world;
    const std::uint64_t kMeshId = 0x531001ull, kMatId = 0x531002ull;
    const std::uint32_t mat = renderer.materials().add("stale/mat", rn::GpuMaterial{}, "Lit", false, false);
    renderer.bind_material(kMatId, mat);
    const rn::MeshHandle h_a = renderer.meshes().add_primitive("stale/a", rn::make_cube(1.0f));
    renderer.bind_mesh(kMeshId, h_a);
    const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(cam_t);
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 4.0f};
    const jage::ecs::TypeId mr_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity ent = world.create(mr_t);
    auto* mr = world.get<rn::MeshRenderer>(ent);
    mr->mesh.id = kMeshId;
    mr->material.id = kMatId;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = 64;
    settings.height = 64;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, rerr) && rerr.empty());
    JAGE_CHECK(renderer.stats().visible == 1 && renderer.stats().draws >= 1 && renderer.stats().stale_mesh_lookups == 0);
    // free mesh A and immediately reuse its slot with mesh B while kMeshId still holds stale handle h_a
    JAGE_CHECK(renderer.meshes().remove("stale/a"));
    const rn::MeshHandle h_b = renderer.meshes().add_primitive("stale/b", rn::make_sphere(0.6f, 12, 8));
    JAGE_CHECK(rn::MeshStore::handle_slot(h_b) == rn::MeshStore::handle_slot(h_a) && h_b != h_a);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, rerr) && rerr.empty());
    const std::uint64_t stale_frame1 = renderer.stats().stale_mesh_lookups;
    JAGE_CHECK(renderer.stats().visible == 0 && renderer.stats().draws == 0 && stale_frame1 > 0);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, rerr) && rerr.empty());
    const std::uint64_t stale_frame2_delta = renderer.stats().stale_mesh_lookups - stale_frame1;
    std::printf("  stale frames: visible=%u draws=%u stale_frame1=%llu stale_frame2_delta=%llu\n",
                renderer.stats().visible, renderer.stats().draws,
                static_cast<unsigned long long>(stale_frame1), static_cast<unsigned long long>(stale_frame2_delta));
    // a still frame asks for no mesh again; the moved entity asks once more and still draws nothing
    JAGE_CHECK(renderer.stats().visible == 0 && renderer.stats().draws == 0 && stale_frame2_delta == 0);
    world.get<jage::scene::Transform>(ent)->position.x = 0.25f;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, rerr) && rerr.empty());
    JAGE_CHECK(renderer.stats().visible == 0 && renderer.stats().draws == 0 && renderer.stats().stale_mesh_lookups > stale_frame1);
    renderer.bind_mesh(kMeshId, h_b);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, rerr) && rerr.empty());
    JAGE_CHECK(renderer.stats().visible == 1 && renderer.stats().draws >= 1);
}

namespace {
// A pass of the renderer's own kind: drawn once its program is there.
struct PassInLine final : rn::RendererFeature {
    std::string_view name() const noexcept override { return "pass in line"; }
    rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
    bool requires_motion_depth() const noexcept override { return false; }
    bool writes_camera_color() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override {
        std::string error;
        const auto* program = frame.renderer.fullscreen_program("scene_copy.slang", "fsCopy", jage::rhi::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
        JAGE_CHECK(program != nullptr && !frame.renderer.program_ready_off_frame(*program));
        asked.fetch_add(1);
    }
    static inline std::atomic<int> asked{0};
};
JAGE_RENDERER_FEATURE("PassInLine", [](const jage::core::json::Value&, std::string_view, std::string&) -> std::unique_ptr<rn::RendererFeature> { return std::make_unique<PassInLine>(); });
// A pass the target of a change brings, which no frame before it asked for.
struct PassOfTarget final : rn::RendererFeature {
    std::string_view name() const noexcept override { return "pass of the target"; }
    rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
    bool requires_motion_depth() const noexcept override { return false; }
    bool writes_camera_color() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override {
        std::string error;
        const auto* program = frame.renderer.fullscreen_program("scene_copy.slang", "fsCopy", jage::rhi::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
        JAGE_CHECK(program != nullptr && error.empty());
        if (program != nullptr && frame.renderer.program_ready_off_frame(*program)) drawn.fetch_add(1);
    }
    static inline std::atomic<int> drawn{0};
};
JAGE_RENDERER_FEATURE("PassOfTarget", [](const jage::core::json::Value&, std::string_view, std::string&) -> std::unique_ptr<rn::RendererFeature> { return std::make_unique<PassOfTarget>(); });
}  // namespace

// With the passes left to the worker the hidden frame of a change makes none of them on the frame's thread, and each comes after it.
JAGE_TEST(memory, a_change_that_leaves_its_passes_to_the_worker_makes_none_on_the_frame) {
    namespace j = jage::core::json;
    for (const bool later : {false, true}) {
        HeldScene held;
        if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
        rn::RenderSettings s = rn::test_scene_settings();
        JAGE_CHECK(held.start(s));
        rn::Renderer& r = *held.env.renderer;
        PassOfTarget::drawn = 0;
        rn::QualityResolution to;
        to.settings = s;
        to.renderer = j::Value(j::Object{{"features", j::Value(j::Array{j::Value(j::Object{{"type", j::Value("PassOfTarget")}})})}});
        rn::QualityChange change;
        change.set_passes_later(later);
        change.request(std::move(to), {}, {}, true);
        std::string error;
        std::vector<std::uint8_t> px;
        for (const jage::test::HangDeadline deadline(60); deadline.open() && (change.pending() || PassOfTarget::drawn == 0); (void)r.step_threaded_pipelines()) {
            JAGE_CHECK(change.after_frame(r, held.world, s, false, error) && error.empty());
            s = change.frame_settings(s);
            JAGE_CHECK(r.render_to_image(held.world, s, px, error) && error.empty());
        }
        std::printf("    passes %s: the hidden frame made %llu objects\n", later ? "left to the worker" : "made by it", static_cast<unsigned long long>(change.stats().warm_objects));
        JAGE_CHECK(change.stats().commits == 1 && PassOfTarget::drawn > 0 && (change.stats().warm_objects == 0) == later);
        change.release();
    }
}

// Bug: the hidden frame of a change asked in a start's first frames made, on the frame's thread, the passes the worker still had in line,
// and another size waited for its one pass behind all of them.
JAGE_TEST(memory, a_change_makes_no_pass_the_frames_still_wait_for) {
    namespace j = jage::core::json;
    for (const bool size : {true, false}) {
        HeldScene held;
        if (!jage::test::require_graphics_device(held.env.ok(), "renderer memory")) return;
        rn::RenderSettings s = rn::test_scene_settings();
        JAGE_CHECK(held.start(s));
        rn::Renderer& r = *held.env.renderer;
        std::string error;
        std::vector<std::uint8_t> px;
        jage::test::MakersHeld makers(*held.env.device);
        r.add_feature(std::make_unique<PassInLine>());
        PassInLine::asked = 0;
        JAGE_CHECK(r.render_to_image(held.world, s, px, error) && error.empty() && PassInLine::asked == 1);
        rn::QualityResolution to;
        to.settings = s;
        to.renderer = j::Value(j::Object{size ? std::pair{std::string("render_scale"), j::Value(0.6)} : std::pair{std::string("additional_lights"), j::Value("per_vertex")},
                                         {"features", j::Value(j::Array{j::Value(j::Object{{"type", j::Value("PassInLine")}})})}});
        rn::QualityChange change;
        change.request(std::move(to), {}, {}, true);
        for (const jage::test::HangDeadline deadline(60); deadline.open() && change.pending(); (void)r.step_threaded_pipelines()) {
            JAGE_CHECK(change.after_frame(r, held.world, s, false, error) && error.empty());
            s = change.frame_settings(s);
            JAGE_CHECK(r.render_to_image(held.world, s, px, error) && error.empty());
        }
        std::printf("    %s: %u waits, the hidden frame made %llu objects\n", size ? "the size" : "the lights", change.stats().pipeline_waits, static_cast<unsigned long long>(change.stats().warm_objects));
        JAGE_CHECK(change.stats().commits == 1 && PassInLine::asked > 2 && (!size || (change.stats().warm_objects == 0 && s.render_scale < 1)));
        makers.release();
        change.release();
    }
}
