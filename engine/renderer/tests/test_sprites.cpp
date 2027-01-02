// Sprites through the instance store (manual 46, "Drawing sprites"): raw words, the store contract, pages and the project binder.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/sprite_assets.hpp"
#include "jage/renderer/flipbook.hpp"
#include "jage/sim/sim.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/light2d.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/streaming/package.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/jage_store_range.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "../src/cull_stage.hpp"

namespace rn = jage::renderer;
namespace a = jage::assets;
namespace p = jage::platform;

namespace {

struct Jobs { Jobs() { if (!jage::jobs::started()) jage::jobs::start(); } ~Jobs() { if (jage::jobs::started()) jage::jobs::stop(); } };

// The sprite words of every sprite record in the store, by slot.
std::vector<std::vector<std::uint32_t>> sprite_records(const rn::Renderer& renderer) {
    std::vector<std::vector<std::uint32_t>> out;
    for (const rn::GpuInstance& g : renderer.instances()) {
        if ((g.flags & rn::kInstanceSprite) == 0) continue;
        std::vector<std::uint32_t> w(rn::kSpriteWords);
        std::memcpy(w.data(), g.world_inverse_transpose, sizeof(g.world_inverse_transpose));
        out.push_back(std::move(w));
    }
    return out;
}

// One record as the GPU reads it through sprite.slang (fixture fsSpriteWords, a graphics stage, which reads the store on every backend
// and through the record textures on GL ES): sprite_words, then world_axes row by row as float bits.
std::vector<std::uint32_t> gpu_sprite_read(jage::rhi::Device& dev, const rn::GpuInstance& record) {
    namespace r = jage::rhi;
    namespace sh = jage::shaders;
    const std::string lib = sh::engine_library_path();
    struct Stage { const char* entry; sh::Stage stage; r::ShaderStage rhi; };
    constexpr Stage kStages[] = {{"vsSpriteWords", sh::Stage::Vertex, r::ShaderStage::Vertex}, {"fsSpriteWords", sh::Stage::Fragment, r::ShaderStage::Fragment}};
    std::unique_ptr<r::ShaderObject> shaders[2];
    std::vector<r::ShaderBinding> bindings[2];
    sh::CompileResult results[2];
    for (std::size_t s = 0; s < 2; ++s) {
        sh::CompileRequest req;
        req.source_path = p::join(JAGE_RENDERER_FIXTURES, "shaders/sprite_words.slang");
        req.search_paths = {p::join(JAGE_RENDERER_FIXTURES, "shaders"), p::join(lib, "rhi"), p::join(lib, "renderer")};
        req.entry = kStages[s].entry;
        req.stage = kStages[s].stage;
        req.target = r::shader_target(dev);
        req.site = "test_sprites.cpp";
        results[s] = sh::compile(req);
        if (!results[s].ok) { std::printf("    sprite_words.slang %s: %s\n", kStages[s].entry, results[s].diagnostics.c_str()); return {}; }
        for (const sh::Binding& b : results[s].bindings) {
            r::BindingKind k = r::BindingKind::StorageBuffer;
            if (b.kind == sh::BindingKind::ConstantBuffer) k = r::BindingKind::ConstantBuffer;
            else if (b.kind == sh::BindingKind::Texture) k = r::BindingKind::Texture;
            else if (b.kind == sh::BindingKind::Sampler) k = r::BindingKind::Sampler;
            else if (b.kind == sh::BindingKind::StorageTexture) k = r::BindingKind::StorageTexture;
            else if (b.kind == sh::BindingKind::PushConstant) k = r::BindingKind::PushConstants;
            bindings[s].push_back(r::ShaderBinding{b.name, k, b.set, b.slot, b.size, b.writable, b.texture});
        }
        r::ShaderDesc sd;
        sd.stage = kStages[s].rhi;
        sd.code = results[s].code;
        sd.entry = sh::entry_function_name(kStages[s].entry);
        sd.bindings = bindings[s];
        sd.code_hash = results[s].key;
        sd.name = "sprite-words-read";
        shaders[s] = dev.create_shader(sd);
        if (!shaders[s]) return {};
    }
    r::GraphicsPipelineDesc pd;
    pd.vertex = shaders[0].get();
    pd.fragment = shaders[1].get();
    pd.raster.cull = r::CullMode::None;
    pd.samples = 1;
    pd.color_count = 1;
    pd.color_formats[0] = r::Format::RGBA32Uint;
    pd.name = "sprite-words-read";
    const r::PipelineHandle pipe = dev.create_graphics_pipeline(pd);
    if (!pipe.valid()) return {};
    // the visible list's entry 0 names the record at byte 16, as the forward pass's list names a store record; the CPU writes it, as GL ES needs
    std::uint8_t bytes[256] = {};
    const std::uint32_t pair[2] = {1u, 0u};
    std::memcpy(bytes, pair, sizeof pair);
    std::memcpy(bytes + 16, &record, sizeof record);
    r::BufferDesc bd;
    bd.size = sizeof bytes;
    bd.memory = r::MemoryKind::Upload;
    bd.usage = r::BufferUsage::Storage;
    bd.name = "sprite-words-instances";
    const r::BufferHandle instances = dev.create_buffer(bd, std::span<const std::uint8_t>(bytes, sizeof bytes));
    constexpr std::uint32_t kTexels = 7;
    const std::uint32_t pitch = r::texture_copy_pitch(kTexels * 16);
    bd.size = pitch;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    bd.name = "sprite-words-back";
    const r::BufferHandle back = dev.create_buffer(bd);
    r::TextureDesc td;
    td.format = r::Format::RGBA32Uint;
    td.width = kTexels;
    td.height = 1;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "sprite-words-target";
    const r::TextureHandle target = dev.create_texture(td);
    std::vector<std::pair<std::uint32_t, r::BufferHandle>> constants;  // slot, zeros
    std::uint32_t push_bytes = 0;
    for (const std::vector<r::ShaderBinding>& stage : bindings)
        for (const r::ShaderBinding& b : stage) {
            if (b.kind == r::BindingKind::PushConstants) push_bytes = std::max(push_bytes, b.size);
            if (b.kind != r::BindingKind::ConstantBuffer || b.set != 0) continue;
            if (std::any_of(constants.begin(), constants.end(), [&](const auto& c) { return c.first == b.slot; })) continue;
            r::BufferDesc cd;
            cd.size = std::max<std::uint32_t>(b.size, 256u);
            cd.memory = r::MemoryKind::Upload;
            cd.usage = r::BufferUsage::Constant;
            cd.name = "sprite-words-constants";
            const std::vector<std::uint8_t> zero(static_cast<std::size_t>(cd.size), 0);
            constants.emplace_back(b.slot, dev.create_buffer(cd, zero));
        }
    std::vector<std::uint32_t> words;
    if (instances.valid() && back.valid() && target.valid()) {
        r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "sprite-words-read");
        cl->begin();
        const r::TextureBarrier to_target{target, r::ResourceState::Undefined, r::ResourceState::RenderTarget};
        cl->barrier(std::span<const r::TextureBarrier>(&to_target, 1), {});
        r::RenderPassDesc rp;
        rp.name = "sprite-words-read";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        rp.colors[0].load = r::LoadOp::Clear;
        std::fill(std::begin(rp.colors[0].clear), std::end(rp.colors[0].clear), 0.0f);
        cl->begin_render_pass(rp);
        cl->set_pipeline(pipe);
        cl->set_viewport(r::Viewport{0, 0, static_cast<float>(kTexels), 1, 0, 1});
        cl->set_scissor(r::Rect{0, 0, kTexels, 1});
        if (push_bytes != 0) cl->push_constants(std::vector<std::uint8_t>(push_bytes, 0));
        for (const auto& [slot, buffer] : constants) cl->set_parameter_buffer(r::BindingKind::ConstantBuffer, slot, buffer, 0);
        for (const std::vector<r::ShaderBinding>& stage : bindings)
            for (const r::ShaderBinding& b : stage)
                if (b.name == "gInstances") cl->set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, instances, 0);
        cl->draw(3, 1, 0, 0);
        cl->end_render_pass();
        const r::TextureBarrier to_copy{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource};
        cl->barrier(std::span<const r::TextureBarrier>(&to_copy, 1), {});
        r::TextureRegion region;
        region.width = kTexels;
        region.height = 1;
        cl->copy_texture_to_buffer(target, region, back, 0, pitch);
        cl->end();
        r::CommandList* lists[] = {cl};
        dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
        words.resize(rn::kSpriteWords + 9);
        if (const void* m = dev.map(back)) { std::memcpy(words.data(), m, words.size() * 4u); dev.unmap(back); }
        dev.destroy_command_list(cl);
    }
    for (const auto& c : constants) dev.destroy(c.second);
    dev.destroy(instances); dev.destroy(back); dev.destroy(target); dev.destroy(pipe);
    return words;
}

}  // namespace

// Every sprite entry compiles for GL ES in the slots profile: the draws, the masks, the words fixture and the editor's sprite id pass;
// each takes sprite.slang's split, four array units beside the 2D ones.
JAGE_TEST(sprites, every_sprite_entry_compiles_for_gl_es) {
    namespace sh = jage::shaders;
    const std::string lib = sh::engine_library_path();
    const std::string sprite = p::join(p::join(lib, "renderer"), "sprite.slang");
    const std::string words = p::join(JAGE_RENDERER_FIXTURES, "shaders/sprite_words.slang");
    const std::string ids = p::join(JAGE_SOURCE_ROOT, "engine/editor/shaders/viewport_ids.slang");
    struct Row { const std::string* file; const char* entry; sh::Stage stage; std::uint32_t array_units; };
    const Row rows[] = {{&sprite, "vsSprite", sh::Stage::Vertex, 4}, {&sprite, "fsSprite", sh::Stage::Fragment, 4}, {&sprite, "vsSpriteMask", sh::Stage::Vertex, 4},
                        {&sprite, "fsSpriteMask", sh::Stage::Fragment, 4}, {&words, "vsSpriteWords", sh::Stage::Vertex, 4}, {&words, "fsSpriteWords", sh::Stage::Fragment, 4},
                        {&ids, "fsIdsSprite", sh::Stage::Fragment, 4}};
    for (const Row& row : rows) {
        sh::CompileRequest req;
        req.source_path = *row.file;
        req.search_paths = {std::string(p::parent_path(*row.file)), p::join(lib, "rhi"), p::join(lib, "renderer")};
        req.entry = row.entry;
        req.stage = row.stage;
        req.target = sh::Target::GlslEs;
        req.site = "test_sprites.cpp";
        const sh::CompileResult r = sh::compile(req);
        std::uint32_t units = 0;
        for (const sh::Binding& b : r.bindings) if (b.name == "gSlotsArray") units = b.size;
        const std::string text(r.code.begin(), r.code.end());
        const bool ok = r.ok && text.starts_with("#version 300 es\n") && units == row.array_units;
        if (!ok) std::printf("    %s %s: %u array units, %u wanted\n%s\n", std::string(p::file_name(*row.file)).c_str(), row.entry, units, row.array_units, r.diagnostics.c_str());
        JAGE_CHECK(ok);
    }
}

// Words reach the GPU as integers: sprite_words reads them back bit for bit (word 5's bits are a NaN as a float), and world_axes gives a
// rotated, flipped sprite's axes as rows with x negated.
JAGE_TEST(sprites, sprite_words_are_read_raw) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite words")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    // the loose green sprite: Sliced at its own size, blue and alpha whose unorm16 pair is 0xFF80FFFF, a NaN's bits
    rn::SpriteRenderer* sr = world.get<rn::SpriteRenderer>(scene.loose);
    sr->draw_mode = rn::SpriteDrawMode::Sliced;
    sr->color = {1, 1, 1, 65408.0f / 65535.0f};
    // the blue sprite turns 30 degrees about z, stretched twice along x and flipped there: its world matrix is not symmetric
    const float half = 0.2617993878f;
    jage::scene::Transform* blue = world.get<jage::scene::Transform>(scene.blue);
    blue->rotation = jage::schema::Quat{0, 0, std::sin(half), std::cos(half)};
    blue->scale = {2, 1, 1};
    world.advance_tick();
    std::vector<std::uint8_t> img;
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    bool found = false, turned = false;
    for (const rn::Bucket& b : renderer.buckets())
        for (std::uint32_t k = 0; k < b.instance_count; ++k) {
            const std::uint64_t entity = renderer.drawn_entity(b, k);
            if (entity != scene.loose.id() && entity != scene.blue.id()) continue;
            const rn::GpuInstance gi = renderer.drawn_record(b, k);
            const std::vector<std::uint32_t> gpu = gpu_sprite_read(*dev, gi);
            JAGE_CHECK(gpu.size() == rn::kSpriteWords + 9);
            if (gpu.size() != rn::kSpriteWords + 9) continue;
            std::uint32_t w[rn::kSpriteWords];
            std::memcpy(w, gi.world_inverse_transpose, sizeof w);
            if (entity == scene.loose.id()) {
                std::printf("    word 3 %08x, word 4 %08x, word 5 %08x; the GPU reads %08x %08x %08x\n", w[3], w[4], w[5], gpu[3], gpu[4], gpu[5]);
                JAGE_CHECK((gi.flags & rn::kInstanceSprite) != 0 && w[3] == (1u << 16) && w[4] == 0xFFFFFFFFu && w[5] == 0xFF80FFFFu);
                JAGE_CHECK(w[0] == 0 && w[1] == (8u | 8u << 16) && w[2] == (8u | 8u << 16));
                JAGE_CHECK(std::equal(w, w + rn::kSpriteWords, gpu.begin()));
                found = true;
                continue;
            }
            // world_axes row a is column a of the world matrix, the x row negated for the flip
            JAGE_CHECK((gi.flags & rn::kInstanceNegativeDet) != 0);
            float worst = 0;
            for (std::uint32_t a = 0; a < 3; ++a)
                for (std::uint32_t c = 0; c < 3; ++c) {
                    const float want = (a == 0 ? -1.0f : 1.0f) * gi.world[a * 4 + c];
                    worst = std::max(worst, std::fabs(std::bit_cast<float>(gpu[rn::kSpriteWords + a * 3 + c]) - want));
                }
            std::printf("    turned flipped sprite: x axis %.4f %.4f, largest world_axes difference %g\n", static_cast<double>(std::bit_cast<float>(gpu[rn::kSpriteWords])), static_cast<double>(std::bit_cast<float>(gpu[rn::kSpriteWords + 1])), static_cast<double>(worst));
            JAGE_CHECK(worst <= 1e-6f);
            turned = true;
        }
    JAGE_CHECK(found && turned);
    // the green texel times white at alpha 65408 / 65535 over black: what the shader decodes from the raw words
    std::string why;
    JAGE_CHECK(rn::sprite_scene_matches(world, scene, img, settings.width, settings.height, why));
    if (!why.empty()) std::printf("    %s\n", why.c_str());
}

// A still sprite uploads nothing; a recoloured one uploads its one record of 240 bytes.
JAGE_TEST(sprites, a_still_sprite_uploads_nothing) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite store")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    JAGE_CHECK(sprite_records(renderer).size() == 4);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    still frame: %u written, %llu bytes\n", renderer.stats().store_written, static_cast<unsigned long long>(renderer.stats().store_bytes));
    JAGE_CHECK(renderer.stats().store_written == 0 && renderer.stats().store_bytes == 0);
    world.get<rn::SpriteRenderer>(scene.red)->color = {1, 0.5f, 1, 1};
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    recoloured frame: %u written, %llu bytes\n", renderer.stats().store_written, static_cast<unsigned long long>(renderer.stats().store_bytes));
    JAGE_CHECK(renderer.stats().store_written == 1 && renderer.stats().store_bytes == sizeof(rn::GpuInstance) && sizeof(rn::GpuInstance) == 240);
}

// The origin passes move a sprite's world and leave its words: no inverse transpose is computed over them.
JAGE_TEST(sprites, an_origin_move_keeps_the_sprite_words) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite origin")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const auto before = sprite_records(renderer);
    JAGE_CHECK(before.size() == 4);
    // the scene and its origin move 300 units along x: the store maps its records instead of writing them
    const rn::Mat4 map = rn::Mat4::translation(300, 0, 0);
    jage::ecs::Query roots(world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {}, {}, {}, true});
    world.advance_tick();
    for (jage::ecs::ChunkView& v : roots.chunks()) for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) t.position = map.transform_point(t.position);
    renderer.move_scene_origin(map);
    for (jage::schema::Vec3& at : scene.samples) at = map.transform_point(at);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const auto after = sprite_records(renderer);
    JAGE_CHECK(after == before);
    std::string why;
    JAGE_CHECK(rn::sprite_scene_matches(world, scene, img, settings.width, settings.height, why));
    if (!why.empty()) std::printf("    %s\n", why.c_str());
    // the camera alone crosses the render origin's grid: the sprite records keep their words
    world.advance_tick();
    world.get<jage::scene::Transform>(scene.camera)->position.x += 1100;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    render origin %.0f, %u records written\n", static_cast<double>(renderer.render_origin().x), renderer.stats().store_written);
    JAGE_CHECK(renderer.render_origin().x == 1024 && sprite_records(renderer) == before);
    world.advance_tick();
    world.get<jage::scene::Transform>(scene.camera)->position.x -= 1100;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    why.clear();
    JAGE_CHECK(rn::sprite_scene_matches(world, scene, img, settings.width, settings.height, why));
    if (!why.empty()) std::printf("    %s\n", why.c_str());
}

// A project's sprites bind through their pages: an atlas member as an array layer, a loose one with its texture's sprite defaults.
JAGE_TEST(sprites, a_project_sprite_binds_through_its_page_with_the_sprite_defaults) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite binder")) return;
    Jobs jobs;
    rn::link_renderer_components();
    const jage::test::TempDir root_tmp("renderer-sprite-binder", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sprites")) && p::create_directories(p::join(root, "assets/loose")));
    a::Image img;
    img.width = 32; img.height = 16; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(32u * 16u * 4u, 200);
    JAGE_CHECK(p::write_file(p::join(root, "assets/sprites/sheet.png"), a::encode_png(img)) && p::write_file(p::join(root, "assets/loose/icon.png"), a::encode_png(img)));
    JAGE_CHECK(p::write_text(p::join(root, "assets/sprites/main.spriteatlas.json"), R"({"include": ["sprites/sheet.png"], "compression": "none"})"));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto set = [&](std::string_view path, std::string_view settings) {
        jage::core::json::Value v;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(settings, v, pe));
        const auto rec = db.find_path(path);
        if (rec != nullptr) JAGE_CHECK(db.set_entry_settings(rec->id, v));
    };
    set("sprites/sheet.png", R"({"sprite_mode": "multiple", "pixels_per_unit": 16, "sprites": [{"name": "a", "rect": [0, 0, 16, 16]}, {"name": "b", "rect": [16, 0, 16, 16]}]})");
    set("loose/icon.png", R"({"sprite_mode": "single", "filter_mode": "point"})");
    db.scan();
    const auto sheet = db.find_path("sprites/sheet.png");
    const auto icon = db.find_path("loose/icon.png");
    JAGE_CHECK(sheet != nullptr && icon != nullptr);
    if (sheet == nullptr || icon == nullptr) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const std::uint64_t b = a::AssetId::sub(sheet->id, "sprite:b").value;
    JAGE_CHECK(rn::bind_sprite_asset(renderer, db, b, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const rn::SpriteBinding* member = renderer.sprite_binding(b);
    JAGE_CHECK(member != nullptr && member->array && member->width == 16 && member->height == 16 && member->pixels_per_unit == 16.0f);
    // the atlas binds every member with its page
    JAGE_CHECK(renderer.sprite_binding(a::AssetId::sub(sheet->id, "sprite:a").value) != nullptr && renderer.sprite_count() == 2);
    // a Single texture's own id binds its sprite: a 2D page, no mips and clamped, though its settings name neither
    JAGE_CHECK(rn::bind_sprite_asset(renderer, db, icon->id.value, error));
    const rn::SpriteBinding* loose = renderer.sprite_binding(icon->id.value);
    JAGE_CHECK(loose != nullptr && !loose->array && loose->page == icon->id.value && loose->page_width == 32 && loose->x == 0 && loose->y == 0 && loose->width == 32);
    const std::string key = rn::bind_texture_asset(renderer, db, icon->id.value, error);
    const a::SamplerSettings sampler = renderer.textures().sampler_settings(key);
    std::printf("    loose page: %u levels, wrap %d %d, filter %d\n", renderer.textures().mip_count(key), static_cast<int>(sampler.wrap_u), static_cast<int>(sampler.wrap_v), static_cast<int>(sampler.filter));
    JAGE_CHECK(renderer.textures().mip_count(key) == 1 && sampler.wrap_u == a::TextureWrap::Clamp && sampler.wrap_v == a::TextureWrap::Clamp && sampler.filter == a::TextureFilter::Point);
}

// A loose bilinear sprite derives from its import, whose transparent border took the opaque texels' colour, not from its source.
JAGE_TEST(sprites, a_loose_bilinear_sprite_keeps_its_dilated_border) {
    Jobs jobs;
    const jage::test::TempDir root_tmp("renderer-sprite-dilate", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/loose")));
    a::Image img;
    img.width = 16; img.height = 16; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(16u * 16u * 4u, 0);
    for (std::uint32_t y = 4; y < 12; ++y)
        for (std::uint32_t x = 4; x < 12; ++x) {
            std::uint8_t* px = &img.pixels[(y * 16u + x) * 4u];
            px[0] = 255; px[3] = 255;
        }
    JAGE_CHECK(p::write_file(p::join(root, "assets/loose/edge.png"), a::encode_png(img)));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto rec = db.find_path("loose/edge.png");
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    jage::core::json::Value v;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(R"({"sprite_mode": "single", "compression": "none"})", v, pe) && db.set_entry_settings(rec->id, v));
    db.scan();
    rn::DerivedTexturePlan plan;
    JAGE_CHECK(rn::plan_derived_texture(db, "loose/edge.png", a::TextureRole::Color, true, plan));
    std::printf("    from source %d, %s\n", plan.from_source ? 1 : 0, plan.image_path.c_str());
    JAGE_CHECK(!plan.from_source);
    a::TextureBlob blob;
    std::string error;
    JAGE_CHECK(rn::derive_planned_texture(db.derivations(), plan, blob, error) && !blob.mips.empty());
    if (blob.mips.empty()) return;
    a::Image top;
    JAGE_CHECK(a::decode_texture(blob.format, blob.mips[0].width, blob.mips[0].height, blob.mips[0].bytes, top, error) && top.pixels.size() == 16u * 16u * 4u);
    if (top.pixels.size() != 16u * 16u * 4u) return;
    const std::uint8_t* corner = &top.pixels[0];
    std::printf("    corner texel %u %u %u %u\n", corner[0], corner[1], corner[2], corner[3]);
    JAGE_CHECK(corner[0] == 255 && corner[1] == 0 && corner[2] == 0 && corner[3] == 0);
}

namespace {

// A procedural source's draws as a particle system's reach the renderer (ProceduralDraw with sorting fields), here as a fixed list.
class FixedDraws final : public rn::ProceduralSource {
public:
    std::vector<rn::ProceduralDraw> draws;
    void collect(rn::Renderer&, const rn::ProceduralView&, std::vector<rn::ProceduralDraw>& out) override { out.insert(out.end(), draws.begin(), draws.end()); }
    void record(rn::Renderer&, const rn::ProceduralView&, std::vector<jage::rendergraph::ResourceUse>&) override {}
};

jage::ecs::Entity spawn_sprite(jage::ecs::World& world, const jage::schema::Vec3& at, std::uint64_t sprite, std::uint32_t layer = 0, std::int16_t order = 0) {
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::SpriteRenderer>()};
    const jage::ecs::Entity e = world.create(types);
    world.get<jage::scene::Transform>(e)->position = at;
    rn::SpriteRenderer* sr = world.get<rn::SpriteRenderer>(e);
    sr->sprite.id = sprite;
    sr->sorting_layer = layer;
    sr->order_in_layer = order;
    return e;
}

// An unlit transparent quad of alpha 0 (it changes no pixel) as a mesh and a material in the stores.
struct ClearQuad { std::uint32_t mesh = 0, material = 0; };
ClearQuad clear_quad(rn::Renderer& renderer, std::string_view name) {
    const float uv[4] = {0, 0, 1, 1}, colour[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 1, 1, uv, uv, 0, colour);
    rn::GpuMaterial m;
    m.flags = rn::kTransparent | rn::kUnlit;
    m.base_color[3] = 0;
    ClearQuad out;
    out.mesh = renderer.meshes().add_vertices(std::string(name) + "/quad", q.vertices, q.indices);
    out.material = renderer.materials().add(std::string(name) + "/clear", m, "Unlit", true, false);
    return out;
}

// The transparent draws in order, one label per drawn unit: an entity's id, "p<index>" for a procedural draw.
std::vector<std::string> transparent_sequence(const rn::Renderer& renderer) {
    std::vector<std::string> out;
    for (const rn::Bucket& b : renderer.buckets()) {
        if (!b.transparent) continue;
        if (b.sort_class == 1 || b.sort_class == 2) { out.push_back((b.sort_class == 1 ? "p" : "i") + std::to_string(b.sort_index)); continue; }
        for (std::uint32_t k = 0; k < b.instance_count; ++k) out.push_back(std::to_string(renderer.drawn_entity(b, k)));
    }
    return out;
}

std::array<std::uint8_t, 4> pixel_at(const jage::ecs::World& world, jage::ecs::Entity camera, const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height, const jage::schema::Vec3& at) {
    const rn::Camera* c = world.get_read<rn::Camera>(camera);
    const rn::Mat4 cw = rn::Extractor::world_matrix(world, camera);
    const jage::schema::Vec3 v = rn::world_to_viewport_point(*c, cw, rn::camera_aspect(*c, width, height), at);
    const auto x = static_cast<std::uint32_t>(std::clamp(v.x * static_cast<float>(width), 0.0f, static_cast<float>(width - 1)));
    const auto y = static_cast<std::uint32_t>(std::clamp(v.y * static_cast<float>(height), 0.0f, static_cast<float>(height - 1)));
    const std::uint8_t* p = &rgba[(static_cast<std::size_t>(y) * width + x) * 4u];
    return {p[0], p[1], p[2], p[3]};
}

rn::SpriteSettings three_layers() {
    rn::SpriteSettings s;
    s.sorting_layers = {{5, "Background"}, {0, "Default"}, {9, "Foreground"}};
    return s;
}

}  // namespace

// Sorting layer and order in layer decide the order before depth, for sprites, a MeshRenderer's transparent material and a particle
// draw alike; an unknown layer id draws as Default, and a sprite's record holds its layer's rank.
JAGE_TEST(spritesgpu, sorting_layer_and_order_decide_the_order) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite order")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    renderer.set_sprite_settings(three_layers());
    // depth alone would draw the far sprite first: Foreground draws the far red over the near blue, order 3 the far grey over the near green
    world.get<jage::scene::Transform>(scene.blue)->position = {0, 0, 1};
    world.get<jage::scene::Transform>(scene.loose)->position = {1.5f, 0, 1};
    const jage::ecs::Entity far_red = spawn_sprite(world, {0, 0, -1}, rn::SpriteScene::kRed, 9, 0);
    const jage::ecs::Entity far_grey = spawn_sprite(world, {1.5f, 0, -1}, scene.grey, 77, 3);  // 77 names no layer: Default's rank
    // a transparent MeshRenderer on Background, nearest of all, draws first; a particle draw on Foreground at order -5 before the far red
    const ClearQuad quad = clear_quad(renderer, "order");
    const jage::ecs::TypeId glass_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity glass = world.create(glass_types);
    world.get<jage::scene::Transform>(glass)->position = {2.5f, 1.2f, 2};
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(glass);
    mr->mesh.id = 0x4F52444552000001ull; mr->material.id = 0x4F52444552000002ull; mr->sorting_layer = 5;
    renderer.bind_mesh(mr->mesh.id, quad.mesh);
    renderer.bind_material(mr->material.id, quad.material);
    FixedDraws particles;
    rn::ProceduralDraw d{quad.mesh, quad.material, 0, {-0.5f, -0.5f, -3.5f}, {0.5f, 0.5f, -2.5f}, 0, 1, 0, false};
    d.sorting_layer = 9;
    d.order_in_layer = -5;
    particles.draws.push_back(d);
    renderer.add_procedural_source(&particles);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const std::vector<std::string> seq = transparent_sequence(renderer);
    std::string shown;
    for (const std::string& x : seq) shown += x + " ";
    std::printf("    order: %s(glass %llu, red %llu, multiply %llu, blue %llu, green %llu, grey %llu, far red %llu)\n", shown.c_str(), static_cast<unsigned long long>(glass.id()), static_cast<unsigned long long>(scene.red.id()),
                static_cast<unsigned long long>(scene.multiply.id()), static_cast<unsigned long long>(scene.blue.id()), static_cast<unsigned long long>(scene.loose.id()), static_cast<unsigned long long>(far_grey.id()), static_cast<unsigned long long>(far_red.id()));
    const auto id = [](jage::ecs::Entity e) { return std::to_string(e.id()); };
    JAGE_CHECK(seq.size() == 8);
    if (seq.size() == 8) {
        // Default at order 0 back to front: red (depth 5), multiply (4.9), then blue and green at one depth in page order
        JAGE_CHECK(seq[0] == id(glass) && seq[1] == id(scene.red) && seq[2] == id(scene.multiply));
        JAGE_CHECK((seq[3] == id(scene.blue) && seq[4] == id(scene.loose)) || (seq[3] == id(scene.loose) && seq[4] == id(scene.blue)));
        JAGE_CHECK(seq[5] == id(far_grey) && seq[6] == "p0" && seq[7] == id(far_red));
    }
    const auto red = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    const auto grey = pixel_at(world, scene.camera, img, settings.width, settings.height, {1.5f, 0, 0});
    std::printf("    at the centre %u %u %u, at the right %u %u %u\n", red[0], red[1], red[2], grey[0], grey[1], grey[2]);
    JAGE_CHECK(red[0] > 230 && red[1] < 30 && red[2] < 30);
    JAGE_CHECK(grey[0] > 30 && grey[0] < 200 && std::abs(grey[0] - grey[1]) < 20 && std::abs(grey[1] - grey[2]) < 20);
    // word 3's top byte is the layer's rank: Foreground is 2, the unknown id Default's 1
    for (const rn::Bucket& b : renderer.buckets())
        for (std::uint32_t k = 0; k < b.instance_count; ++k) {
            const std::uint64_t e = renderer.drawn_entity(b, k);
            if (e != far_red.id() && e != far_grey.id()) continue;
            const rn::GpuInstance gi = renderer.drawn_record(b, k);
            std::uint32_t w[rn::kSpriteWords];
            std::memcpy(w, gi.world_inverse_transpose, sizeof w);
            JAGE_CHECK((w[3] >> 24) == (e == far_red.id() ? 2u : 1u));
        }
    // the order follows a reordered table in the next frame: Foreground first now, so the near blue covers the far red again
    rn::SpriteSettings moved = three_layers();
    std::swap(moved.sorting_layers[0], moved.sorting_layers[2]);
    renderer.set_sprite_settings(moved);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const auto blue = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    std::printf("    Foreground first: at the centre %u %u %u\n", blue[0], blue[1], blue[2]);
    JAGE_CHECK(blue[2] > 230 && blue[0] < 30 && blue[1] < 30);
    renderer.remove_procedural_source(&particles);
}

// World text is a texture panel: a render texture shown by a runtime sprite, which sorts by its renderer's layer and order like any
// sprite and shows what the texture last held (D329 sections 3.5 and 3.6).
JAGE_TEST(spritesgpu, a_runtime_sprite_over_a_render_texture_sorts_as_world_text) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "world text sprite")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    renderer.set_sprite_settings(three_layers());
    const std::uint64_t panel_texture = renderer.create_render_texture("world-text", 16, 16);
    JAGE_CHECK(panel_texture != 0);
    // the panel's content: the render texture drawn in one colour
    const auto paint = [&](float r, float g, float b) { return renderer.clear_texture(panel_texture, jage::schema::Color{r, g, b, 1}); };
    JAGE_CHECK(paint(0, 1, 0));
    const std::uint16_t no_border[4] = {0, 0, 0, 0};
    const std::uint64_t panel = renderer.create_sprite(rn::Renderer::texture_reference(panel_texture), jage::assets::SpriteRect{0, 0, 16, 16}, {0.5f, 0.5f}, 8, no_border);
    JAGE_CHECK(panel != 0);
    // behind the flipped blue sprite at the centre, on Foreground: it draws after the blue and covers it
    const jage::ecs::Entity text = spawn_sprite(world, {0, 0, -1}, panel, 9, 0);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const auto front = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    const std::vector<std::string> seq = transparent_sequence(renderer);
    std::printf("    the panel on Foreground: at the centre %u %u %u, drawn last %s (panel %llu)\n", front[0], front[1], front[2], seq.empty() ? "-" : seq.back().c_str(), static_cast<unsigned long long>(text.id()));
    JAGE_CHECK(front[1] > 230 && front[0] < 30 && front[2] < 30);
    JAGE_CHECK(!seq.empty() && seq.back() == std::to_string(text.id()));
    // on Background it draws first and the blue covers it, though it is the same sprite at the same depth
    world.get<rn::SpriteRenderer>(text)->sorting_layer = 5;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const auto behind = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    const auto around = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0.8f, 0});
    std::printf("    on Background: at the centre %u %u %u, beside the blue %u %u %u\n", behind[0], behind[1], behind[2], around[0], around[1], around[2]);
    JAGE_CHECK(behind[2] > 230 && behind[0] < 30 && behind[1] < 30);
    JAGE_CHECK(around[1] > 230 && around[0] < 30 && around[2] < 30);
    // the texture drawn again: the sprite shows what it holds now
    JAGE_CHECK(paint(1, 0, 1));
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const auto repainted = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0.8f, 0});
    std::printf("    repainted: beside the blue %u %u %u\n", repainted[0], repainted[1], repainted[2]);
    JAGE_CHECK(repainted[0] > 230 && repainted[1] < 30 && repainted[2] > 230);
    renderer.destroy_sprite(panel);
    JAGE_CHECK(renderer.sprite_binding(panel) == nullptr);
}

// A runtime sprite reads its texture as it is now (manual 46, "Scripts"): a resize moves its rect into the new size, a texture too small
// for the rect or one destroyed leaves the sprite drawing nothing and its page naming no texture, and a size that fits again draws it.
JAGE_TEST(spritesgpu, a_runtime_sprite_follows_its_resized_texture_and_draws_nothing_once_it_is_gone) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "runtime sprite over a resized texture")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    renderer.set_sprite_settings(three_layers());
    const std::uint64_t texture = renderer.create_render_texture("panel", 16, 16);
    JAGE_CHECK(texture != 0);
    const std::uint16_t no_border[4] = {0, 0, 0, 0};
    const std::uint64_t panel = renderer.create_sprite(rn::Renderer::texture_reference(texture), jage::assets::SpriteRect{0, 0, 8, 8}, {0.5f, 0.5f}, 4, no_border);
    JAGE_CHECK(panel != 0);
    // on Foreground in front of the scene's blue sprite at the centre: green while it draws, the blue once it does not
    (void)spawn_sprite(world, {0, 0, -1}, panel, 9, 0);
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    const auto centre = [&] {
        JAGE_CHECK(renderer.clear_texture(texture, jage::schema::Color{0, 1, 0, 1}) || renderer.runtime_sprite_texture_size(panel)[0] == 0);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
        return pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    };
    const auto green = [](const auto& c) { return c[1] > 230 && c[0] < 30 && c[2] < 30; };
    const auto blue = [](const auto& c) { return c[2] > 230 && c[0] < 30 && c[1] < 30; };
    const auto drawn = centre();
    JAGE_CHECK(renderer.bind_render_texture(texture, 32, 32));
    const auto resized = centre();
    const rn::SpriteBinding* b = renderer.sprite_binding(panel);
    const bool moved = b != nullptr && b->page_width == 32 && b->page_height == 32 && b->y == 24 && b->width == 8 && renderer.runtime_sprite_texture_size(panel)[0] == 32;
    JAGE_CHECK(renderer.bind_render_texture(texture, 4, 4));
    const auto small = centre();
    const bool small_empty = renderer.runtime_sprite_texture_size(panel)[0] == 0 && renderer.sprite_page_block(panel) == 0;
    JAGE_CHECK(renderer.bind_render_texture(texture, 16, 16));
    const auto again = centre();
    JAGE_CHECK(renderer.destroy_texture(texture));
    const bool gone_empty = renderer.runtime_sprite_texture_size(panel)[0] == 0 && renderer.sprite_page_block(panel) == 0 && renderer.sprite_binding(panel) != nullptr && renderer.sprite_binding(panel)->width == 0;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const auto gone = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    std::printf("    centre: 16 x 16 %u %u %u, 32 x 32 %u %u %u (rect moved %d), 4 x 4 %u %u %u (empty %d), 16 x 16 again %u %u %u, destroyed %u %u %u (empty %d)\n", drawn[0], drawn[1], drawn[2], resized[0], resized[1],
                resized[2], moved ? 1 : 0, small[0], small[1], small[2], small_empty ? 1 : 0, again[0], again[1], again[2], gone[0], gone[1], gone[2], gone_empty ? 1 : 0);
    JAGE_CHECK(green(drawn) && green(resized) && moved);
    JAGE_CHECK(blue(small) && small_empty);
    JAGE_CHECK(green(again));
    JAGE_CHECK(blue(gone) && gone_empty);
    renderer.destroy_sprite(panel);
    JAGE_CHECK(renderer.sprite_binding(panel) == nullptr);
}

// Bug: on texture slots a runtime sprite over a render texture drew white: the texture is global, and a slots draw reads a global index
// only where its pass declared it. The store marks what it draws into, and a material over one holds an alias in its own window.
JAGE_TEST(sprites, a_render_texture_page_is_read_through_its_materials_window_on_texture_slots) {
    const auto page = [](jage::rhi::Device& dev, bool slots) {
        const jage::rhi::Capabilities& caps = dev.capabilities();
        rn::TextureStore textures(dev);
        rn::MaterialStore materials(dev);
        textures.set_window_registry(materials.window_registry());
        const rn::WindowRegistry& registry = *materials.window_registry();
        const std::uint32_t target = textures.add_render_texture("sprite-page/target", 16, 16);
        JAGE_CHECK(target != 0 && target < caps.bindless_global && registry.drawn_global(target));
        rn::GpuMaterial rec;
        rec.base_map = target;
        const std::uint32_t m = materials.add("sprite-page/material", rec, "Unlit", true, true);
        const rn::GpuMaterial* placed = materials.record(m);
        JAGE_CHECK(placed != nullptr);
        if (placed == nullptr) return;
        const std::uint32_t at = placed->base_map, window = materials.window(m);
        std::printf("    %s: render texture %u, the material reads %u in window %u (its window %u)\n", slots ? "texture slots" : "table", target, at, jage::rhi::bindless_window(at, caps), window);
        // table devices mirror the global range into every window, texture slots do not
        if (slots) JAGE_CHECK(at != target && jage::rhi::bindless_window(at, caps) == window && dev.bindless_alias(at, jage::rhi::kBindlessGlobalWindow) == target);
        else JAGE_CHECK(at == target);
        JAGE_CHECK(textures.remove("sprite-page/target") && !registry.drawn_global(target));
    };
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> null = jage::rhi::create_device(dd);
    JAGE_CHECK(null != nullptr);
    if (null != nullptr) page(*null, false);
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl31, jage::rhi::DeviceClass::Gl30}) {
        std::unique_ptr<jage::rhi::Device> dev = jage::test::create_gles_device(cls, "a render texture page in its material's window");
        if (dev != nullptr) page(*dev, true);
    }
}

namespace {

// The order before sorting layers, from the scene's geometry and not from the buckets' depths: queue, the view depth of a store
// bucket's instances' mean centre or a draw's bounds centre larger first, then store buckets by cull key, procedural, indirect as added.
bool pre_layer_order_holds(rn::Renderer& renderer, const jage::ecs::World& world, jage::ecs::Entity camera, const std::vector<jage::schema::Vec3>& procedural,
                           const std::vector<jage::schema::Vec3>& indirect, std::size_t& count) {
    const rn::Mat4 view = rn::Extractor::world_matrix(world, camera).inverse_rigid();
    const auto depth_of = [&](const jage::schema::Vec3& p) { return -static_cast<double>(view.transform_point(p).z); };
    struct Old { std::uint32_t queue; double depth; std::uint32_t cls; std::uint32_t key; };
    std::vector<Old> drawn;
    for (const rn::Bucket& b : renderer.buckets()) {
        if (!b.transparent) continue;
        Old o{b.queue, 0.0, b.sort_class, b.sort_class == 0 ? b.cull_key : b.sort_index};
        if (b.sort_class == 1 || b.sort_class == 2) {
            const std::vector<jage::schema::Vec3>& centres = b.sort_class == 1 ? procedural : indirect;
            if (b.sort_index >= centres.size()) return false;
            o.depth = depth_of(centres[b.sort_index]);
        } else {
            const rn::GpuMesh* mesh = renderer.meshes().mesh(b.mesh);
            if (mesh == nullptr || b.instance_count == 0) return false;
            const jage::schema::Vec3 local{(mesh->bounds_min.x + mesh->bounds_max.x) / 2, (mesh->bounds_min.y + mesh->bounds_max.y) / 2, (mesh->bounds_min.z + mesh->bounds_max.z) / 2};
            for (std::uint32_t k = 0; k < b.instance_count; ++k)
                o.depth += depth_of(rn::Extractor::world_matrix(world, jage::ecs::Entity::from_id(renderer.drawn_entity(b, k))).transform_point(local));
            o.depth /= b.instance_count;
        }
        drawn.push_back(o);
    }
    count = drawn.size();
    // depths within 1e-3 are one depth here: the renderer's float sums and this double sum differ in the last bits
    const auto before = [](const Old& x, const Old& y) {
        if (x.queue != y.queue) return x.queue < y.queue;
        if (std::fabs(x.depth - y.depth) > 1e-3) return x.depth > y.depth;
        return std::tie(x.cls, x.key) < std::tie(y.cls, y.key);
    };
    for (std::size_t i = 0; i + 1 < drawn.size(); ++i)
        if (before(drawn[i + 1], drawn[i])) { std::printf("    out of the old order at %zu: depth %.6f after %.6f\n", i, drawn[i + 1].depth, drawn[i].depth); return false; }
    return true;
}

}  // namespace

// The depth bits order as the floats did: 2 before +0 and -0, which are one depth, before -1 and -2; a NaN of either sign is one depth.
JAGE_TEST(sprites, depth_bits_order_as_the_floats) {
    JAGE_CHECK(rn::depth_order_bits(-0.0f) == rn::depth_order_bits(0.0f));
    JAGE_CHECK(rn::depth_order_bits(std::bit_cast<float>(0xFFC00001u)) == rn::depth_order_bits(std::bit_cast<float>(0x7FC00000u)));
    const auto key = [](float depth, std::uint64_t value) { rn::TransparentKey k; k.depth = rn::depth_order_bits(depth); k.cls = 1; k.value = value; return k; };
    // -0 holds the smaller value, so it draws before +0 only when both are one depth
    std::vector<rn::TransparentKey> keys{key(-2.0f, 0), key(0.0f, 2), key(-1.0f, 3), key(2.0f, 4), key(-0.0f, 1)};
    std::sort(keys.begin(), keys.end(), rn::transparent_before);
    std::string got;
    for (const rn::TransparentKey& k : keys) got += std::to_string(k.value);
    std::printf("    order of 2, -0, +0, -1, -2 by value: %s\n", got.c_str());
    JAGE_CHECK(got == "41230");
}

// At Default, order 0 and in no group, transparents draw in the order before sorting layers, computed from the scene; an equal-depth
// store bucket, particle and indirect draw keep that order, and two draws centred behind the camera draw last, the farther last.
JAGE_TEST(sprites, three_d_transparent_order_is_unchanged) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "transparent order")) return;
    Jobs jobs;
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::TestScene scene;
        JAGE_CHECK(rn::build_test_scene(renderer, world, scene, error));
        // an equal-depth triple: a transparent cube of its own material, a particle draw and an indirect draw whose bounds centre on it
        rn::GpuMaterial m;
        m.flags = rn::kTransparent;
        m.base_color[3] = 0.5f;
        const std::uint32_t pair_material = renderer.materials().add("order/pair", m, "Lit", true, false);
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity cube = world.create(types);
        world.get<jage::scene::Transform>(cube)->position = {-1, 2, -1};
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(cube);
        mr->mesh.id = 0x4F52444552000011ull; mr->material.id = 0x4F52444552000012ull;
        renderer.bind_mesh(mr->mesh.id, scene.mesh_cube);
        renderer.bind_material(mr->material.id, pair_material);
        const jage::schema::Vec3 lo{-1.5f, 1.5f, -1.5f}, hi{-0.5f, 2.5f, -0.5f}, centre{-1, 2, -1};
        // two draws around the camera (at 0, 2.2, 6.5) whose centres lie behind it: negative depths
        const jage::schema::Vec3 behind_near{0, 2.2f, 7.0f}, behind_far{0, 2.2f, 8.5f};
        FixedDraws particles;
        particles.draws.push_back(rn::ProceduralDraw{scene.mesh_cube, pair_material, 0, lo, hi, 0, 1, 0, false});
        particles.draws.push_back(rn::ProceduralDraw{scene.mesh_cube, scene.materials[6], 0, {2, 0, -6}, {3, 1, -5}, 0, 1, 0, false});
        particles.draws.push_back(rn::ProceduralDraw{scene.mesh_cube, scene.materials[6], 0, {-3, -0.8f, 4}, {3, 5.2f, 10}, 0, 1, 0, false});
        particles.draws.push_back(rn::ProceduralDraw{scene.mesh_cube, scene.materials[6], 0, {-4, -1.8f, 4.5f}, {4, 6.2f, 12.5f}, 0, 1, 0, false});
        const std::vector<jage::schema::Vec3> procedural{centre, {2.5f, 0.5f, -5.5f}, behind_near, behind_far};
        renderer.add_procedural_source(&particles);
        namespace sg = jage::shadergraph;
        sg::Graph g = sg::new_graph("order/indirect", sg::TargetMaterial::Unlit);
        g.target.surface = sg::SurfaceType::Transparent;
        g.target.alpha_mode = sg::AlphaMode::Alpha;
        jage::core::json::Value graph_material = sg::default_material(g, "order/indirect", "indirect");
        graph_material.set("textures", jage::core::json::Value(jage::core::json::Object{}));
        std::vector<std::string> issues;
        const std::uint32_t graph = rn::add_graph_material(renderer.materials(), renderer.textures(), "order/indirect", g, "order/indirect", graph_material, rn::MaterialTextureLoader{}, sg::GenerateOptions{}, issues);
        JAGE_CHECK(issues.empty() && graph != 0xFFFFFFFFu && renderer.materials().transparent(graph));
        renderer.bind_material(0x4F52444552000013ull, graph);
        const std::uint64_t buffer = renderer.create_draw_buffer("order-indirect", 1, 16);
        rn::DrawParams params;
        params.mesh = mr->mesh.id; params.material = 0x4F52444552000013ull;
        params.has_bounds = true; params.bounds_min = lo; params.bounds_max = hi;
        const rn::IndirectCommand command{0, 1, 0, 0, 0};
        world.advance_tick();
        std::vector<std::uint8_t> img;
        JAGE_CHECK(buffer != 0 && renderer.draw_mesh_indirect(params, buffer, std::span<const rn::IndirectCommand>(&command, 1)));
        JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(), img, error));
        std::size_t count = 0;
        JAGE_CHECK(pre_layer_order_holds(renderer, world, scene.camera, procedural, {centre}, count));
        const std::vector<rn::Bucket>& buckets = renderer.buckets();
        std::size_t store = buckets.size(), particle = store, indirect = store, near = store, far = store;
        for (std::size_t i = 0; i < buckets.size(); ++i) {
            const rn::Bucket& b = buckets[i];
            if (!b.transparent) continue;
            if (b.sort_class == 0 && b.instance_count == 1 && renderer.drawn_entity(b, 0) == cube.id()) store = i;
            if (b.sort_class == 1 && b.sort_index == 0) particle = i;
            if (b.sort_class == 1 && b.sort_index == 2) near = i;
            if (b.sort_class == 1 && b.sort_index == 3) far = i;
            if (b.sort_class == 2) indirect = i;
        }
        JAGE_CHECK(store < buckets.size() && particle < buckets.size() && indirect < buckets.size() && near < buckets.size() && far < buckets.size());
        if (store < buckets.size() && particle < buckets.size() && indirect < buckets.size() && near < buckets.size() && far < buckets.size()) {
            std::printf("    test scene: %zu transparent buckets; the triple at depths %.6f %.6f %.6f in places %zu %zu %zu; behind the camera %.6f %.6f in places %zu %zu\n", count,
                        static_cast<double>(buckets[store].depth), static_cast<double>(buckets[particle].depth), static_cast<double>(buckets[indirect].depth), store, particle, indirect,
                        static_cast<double>(buckets[near].depth), static_cast<double>(buckets[far].depth), near, far);
            JAGE_CHECK(std::fabs(buckets[store].depth - 7.325603f) < 1e-5f);
            JAGE_CHECK(buckets[store].depth == buckets[particle].depth && buckets[particle].depth == buckets[indirect].depth);
            JAGE_CHECK(store < particle && particle < indirect);
            JAGE_CHECK(buckets[near].depth < 0.0f && buckets[far].depth < buckets[near].depth && indirect < near && near < far);
        }
        renderer.remove_procedural_source(&particles);
        renderer.destroy_draw_buffer(buffer);
    }
    {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::UrpShaderScene scene;
        JAGE_CHECK(rn::build_urp_shader_scene(renderer, world, scene, error));
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, rn::urp_shader_scene_settings(), img, error));
        std::size_t count = 0;
        JAGE_CHECK(pre_layer_order_holds(renderer, world, scene.camera, {}, {}, count));
        std::printf("    material layers scene: %zu transparent buckets\n", count);
        JAGE_CHECK(count >= 3);
    }
}

// Each order takes a new key. Empty kinds give their keys and sorting groups back.
JAGE_TEST(sprites, an_animated_order_keeps_the_cull_keys_bounded) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "animated order")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    const ClearQuad quad = clear_quad(renderer, "animated");
    const jage::ecs::TypeId glass_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity glass = world.create(glass_types);
    world.get<jage::scene::Transform>(glass)->position = {0, 0, 0.5f};
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(glass);
    mr->mesh.id = 0x4F52444552000021ull; mr->material.id = 0x4F52444552000022ull;
    renderer.bind_mesh(mr->mesh.id, quad.mesh);
    renderer.bind_material(mr->material.id, quad.material);
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    std::uint32_t highest = 0;
    const std::uint32_t rebuilds_before = renderer.stats().cull_rebuilds;
    for (int frame = 1; frame <= 600; ++frame) {
        world.get<rn::MeshRenderer>(glass)->order_in_layer = static_cast<std::int16_t>(frame);
        world.get<rn::SpriteRenderer>(scene.red)->order_in_layer = static_cast<std::int16_t>(-frame);
        world.advance_tick();
        if (!renderer.render_to_image(world, settings, img, error)) { JAGE_CHECK(false); break; }
        std::vector<std::uint32_t> lists;
        JAGE_CHECK(renderer.cull_lists(lists, error));
        for (std::size_t i = 0; i + 3 < lists.size(); i += 4 + 2 * static_cast<std::size_t>(lists[i + 2])) highest = std::max(highest, lists[i + 1]);
    }
    const auto& c = rn::StoreRangeTest::cull(renderer);
    std::printf("    600 orders: highest camera key %u, %zu sort groups, %u table rebuilds\n", highest, c.sort_groups.size(), renderer.stats().cull_rebuilds - rebuilds_before);
    JAGE_CHECK(c.sort_groups.size() <= c.kinds.size() + 1 && c.sort_group_ids.size() <= c.kind_ids.size() + 1);
    JAGE_CHECK(highest < 600 && renderer.stats().cull_rebuilds == rebuilds_before + 1);
}

// Sprites at z = 0 under a parent turned 180 degrees about y and composed through three parents keep one sort depth: an atlas's
// sprites and a loose page's draw in two runs however they interleave in x.
JAGE_TEST(sprites, a_turned_parent_keeps_one_sort_key) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "turned parent")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    for (const jage::ecs::Entity e : {scene.red, scene.blue, scene.loose, scene.multiply}) world.destroy(e);
    // the camera close to the sprites: a view depth of 0.6, whose float steps are finer than the turns' rounding
    world.get<jage::scene::Transform>(scene.camera)->position = {0, 0, 0.6f};
    const jage::ecs::TypeId node[] = {jage::ecs::type_id<jage::scene::Transform>()};
    const float turns[3] = {3.14159265f, 1.04719755f, 2.09439510f};  // 180, then 60 and 120 degrees: a full turn about y
    jage::ecs::Entity parent{};
    for (int i = 0; i < 3; ++i) {
        const jage::ecs::Entity n = world.create(node);
        world.get<jage::scene::Transform>(n)->rotation = jage::schema::Quat{0, std::sin(turns[i] / 2), 0, std::cos(turns[i] / 2)};
        if (i != 0) JAGE_CHECK(jage::ecs::set_parent(world, n, parent));
        parent = n;
    }
    for (int i = 0; i < 24; ++i) {
        const jage::ecs::Entity s = spawn_sprite(world, {-2.4f + 0.2f * static_cast<float>(i), 0.37f * static_cast<float>(i % 5) - 0.8f, 0}, i % 2 == 0 ? rn::SpriteScene::kRed : scene.green);
        JAGE_CHECK(jage::ecs::set_parent(world, s, parent));
    }
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    std::printf("    24 sprites under a turned parent: %u visible, %u sprite draws\n", renderer.stats().visible, renderer.sprite_draws());
    JAGE_CHECK(renderer.stats().visible == 24 && renderer.sprite_draws() == 2);
}

// Runs merge across sorting layers by default; SpriteRunBreak::Rank breaks them where the rank changes.
JAGE_TEST(sprites, a_rank_break_splits_runs_at_sorting_layers) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "rank break")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    for (const jage::ecs::Entity e : {scene.loose, scene.multiply}) world.destroy(e);
    renderer.set_sprite_settings(three_layers());
    world.get<rn::SpriteRenderer>(scene.blue)->sorting_layer = 9;
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const std::uint32_t merged = renderer.sprite_draws();
    renderer.set_sprite_run_break(rn::SpriteRunBreak::Rank);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    two atlas sprites on Default and Foreground: %u draws, %u with rank breaks\n", merged, renderer.sprite_draws());
    JAGE_CHECK(merged == 1 && renderer.sprite_draws() == 2);
}

// The transparent order is one order for one worker and for four: the same scene gives the same draws in the same order.
JAGE_TEST(sprites, the_sort_is_one_order_for_one_worker_and_four) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sort workers")) return;
    if (jage::jobs::started()) jage::jobs::stop();
    const auto run = [&](unsigned workers, std::vector<std::string>& out) {
        jage::jobs::start(workers);
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::SpriteScene scene;
        JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
        renderer.set_sprite_settings(three_layers());
        const std::uint32_t layers[3] = {5, 0, 9};
        std::uint32_t lcg = 12345;
        const auto next = [&lcg] { lcg = lcg * 1664525u + 1013904223u; return lcg >> 8; };
        for (int i = 0; i < 600; ++i) {
            const jage::schema::Vec3 at{static_cast<float>(next() % 4000) / 1000.0f - 2.0f, static_cast<float>(next() % 3000) / 1000.0f - 1.5f, static_cast<float>(next() % 8) * 0.125f - 0.5f};
            const std::uint64_t sprite = i % 3 == 0 ? scene.green : i % 3 == 1 ? rn::SpriteScene::kRed : rn::SpriteScene::kBlue;
            const std::uint32_t layer = layers[next() % 3];
            (void)spawn_sprite(world, at, sprite, layer, static_cast<std::int16_t>(static_cast<int>(next() % 5) - 2));
        }
        const ClearQuad quad = clear_quad(renderer, "workers");
        const jage::ecs::TypeId glass_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        for (int i = 0; i < 40; ++i) {
            const jage::ecs::Entity glass = world.create(glass_types);
            world.get<jage::scene::Transform>(glass)->position = {static_cast<float>(i % 8) * 0.5f - 2.0f, static_cast<float>(i / 8) * 0.5f - 1.0f, static_cast<float>(i % 3) * 0.25f};
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(glass);
            mr->mesh.id = 0x4F52444552000021ull; mr->material.id = 0x4F52444552000022ull; mr->sorting_layer = layers[i % 3]; mr->order_in_layer = static_cast<std::int16_t>(i % 4 - 2);
            renderer.bind_mesh(mr->mesh.id, quad.mesh);
            renderer.bind_material(mr->material.id, quad.material);
        }
        world.advance_tick();
        const rn::RenderSettings settings = rn::sprite_scene_settings();
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
        out = transparent_sequence(renderer);
        std::printf("    %u workers: %zu transparent units, %u sprite draws\n", workers, out.size(), renderer.sprite_draws());
        jage::jobs::stop();
    };
    std::vector<std::string> one, four;
    run(1, one);
    run(4, four);
    JAGE_CHECK(one.size() > 600 && one == four);
}

namespace {

// A 16 x 16 frame with borders left 4, bottom 4, right 2, top 2: left red, right blue, bottom yellow then orange, top magenta (the
// columns first), the centre green then dark green (columns 4 to 8, 9 to 13); box-filtered mips mix the borders into a small level.
std::vector<jage::assets::Image> frame_levels() {
    std::vector<jage::assets::Image> levels(1);
    jage::assets::Image& top = levels[0];
    top.width = top.height = 16;
    top.pixels.assign(16 * 16 * 4, 255);
    for (std::uint32_t row = 0; row < 16; ++row)
        for (std::uint32_t x = 0; x < 16; ++x) {
            const std::uint32_t y = 15 - row;  // from the bottom
            const bool second = x >= 9;
            std::uint8_t c[3] = {0, static_cast<std::uint8_t>(second ? 96 : 255), 0};
            if (x < 4) { c[0] = 255; c[1] = 0; }
            else if (x >= 14) { c[1] = 0; c[2] = 255; }
            else if (y < 4) { c[0] = 255; c[1] = static_cast<std::uint8_t>(second ? 128 : 255); }
            else if (y >= 14) { c[0] = 255; c[1] = 0; c[2] = 255; }
            std::memcpy(&top.pixels[(row * 16 + x) * 4], c, 3);
        }
    while (levels.back().width > 1) {
        const jage::assets::Image& up = levels.back();
        jage::assets::Image down;
        down.width = down.height = up.width / 2;
        down.pixels.assign(static_cast<std::size_t>(down.width) * down.height * 4, 0);
        for (std::uint32_t y = 0; y < down.height; ++y)
            for (std::uint32_t x = 0; x < down.width; ++x)
                for (std::uint32_t ch = 0; ch < 4; ++ch) {
                    std::uint32_t sum = 0;
                    for (std::uint32_t k = 0; k < 4; ++k) sum += up.pixels[((y * 2 + k / 2) * up.width + x * 2 + k % 2) * 4 + ch];
                    down.pixels[(y * down.width + x) * 4 + ch] = static_cast<std::uint8_t>((sum + 2) / 4);
                }
        levels.push_back(std::move(down));
    }
    return levels;
}

jage::ecs::Entity spawn_framed(jage::ecs::World& world, std::uint64_t sprite, const jage::schema::Vec3& at, rn::SpriteDrawMode mode, jage::schema::Vec2 size, bool flip) {
    const jage::ecs::Entity e = spawn_sprite(world, at, sprite);
    rn::SpriteRenderer* sr = world.get<rn::SpriteRenderer>(e);
    sr->draw_mode = mode;
    sr->size = size;
    sr->flip_x = flip;
    return e;
}

}  // namespace

// Sliced keeps the borders at their size in units, Tiled repeats the centre with no seam where a tile wraps (the inset and the
// unwrapped gradients: the frame has mips), borders wider than the size shrink together, and a flip mirrors the unequal borders.
JAGE_TEST(spritesgpu, sliced_and_tiled_keep_borders_and_have_no_seam) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sliced and tiled")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    for (const jage::ecs::Entity e : {scene.red, scene.blue, scene.loose, scene.multiply}) world.destroy(e);
    jage::assets::SamplerSettings trilinear;
    trilinear.filter = jage::assets::TextureFilter::Trilinear;
    trilinear.wrap_u = trilinear.wrap_v = trilinear.wrap_w = jage::assets::TextureWrap::Clamp;
    renderer.textures().set_sampler_settings("sliced/frame", trilinear);
    const std::vector<jage::assets::Image> levels = frame_levels();
    JAGE_CHECK(renderer.textures().add_mips("sliced/frame", levels) != 0);
    const std::uint16_t border[4] = {4, 4, 2, 2};
    const std::uint64_t frame = renderer.create_sprite("sliced/frame", jage::assets::SpriteRect{0, 0, 16, 16}, {0.5f, 0.5f}, 16, border);
    JAGE_CHECK(frame != 0);
    // in units: borders 0.25 left and bottom, 0.125 right and top; the centre 10 texels, 0.625 units
    const jage::ecs::Entity tiled = spawn_framed(world, frame, {0, 1, 0}, rn::SpriteDrawMode::Tiled, {2.9f, 0.8f}, false);
    const jage::ecs::Entity sliced = spawn_framed(world, frame, {-1.2f, -0.8f, 0}, rn::SpriteDrawMode::Sliced, {1.6f, 1.0f}, false);
    (void)spawn_framed(world, frame, {1.2f, -0.8f, 0}, rn::SpriteDrawMode::Sliced, {1.6f, 1.0f}, true);
    const jage::ecs::Entity narrow = spawn_framed(world, frame, {0, -0.8f, 0}, rn::SpriteDrawMode::Sliced, {0.3f, 0.3f}, false);
    world.advance_tick();
    rn::RenderSettings settings = rn::sprite_scene_settings();
    settings.width = 640; settings.height = 360;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const auto at = [&](float x, float y) { return pixel_at(world, scene.camera, img, settings.width, settings.height, {x, y, 0}); };
    const auto is = [](const std::array<std::uint8_t, 4>& p, int r, int g, int b) { return std::abs(p[0] - r) < 40 && std::abs(p[1] - g) < 40 && std::abs(p[2] - b) < 40; };
    // Sliced from -2.0 to -0.4: red 0.25 wide, blue 0.125 wide, the centre stretched between (green, then dark green)
    const auto s_red = at(-1.9f, -0.8f), s_green = at(-1.65f, -0.8f), s_inner = at(-0.6f, -0.8f), s_blue = at(-0.45f, -0.8f);
    std::printf("    sliced: %u %u %u | %u %u %u | %u %u %u | %u %u %u\n", s_red[0], s_red[1], s_red[2], s_green[0], s_green[1], s_green[2], s_inner[0], s_inner[1], s_inner[2], s_blue[0], s_blue[1], s_blue[2]);
    JAGE_CHECK(is(s_red, 255, 0, 0) && is(s_green, 0, 255, 0) && is(s_inner, 0, 96, 0) && is(s_blue, 0, 0, 255));
    // flipped from 0.4 to 2.0: the narrow blue border now on the left, the wide red one on the right, the centre mirrored
    const auto f_blue = at(0.45f, -0.8f), f_green = at(0.6f, -0.8f), f_inner = at(1.65f, -0.8f), f_red = at(1.9f, -0.8f);
    std::printf("    flipped: %u %u %u | %u %u %u | %u %u %u | %u %u %u\n", f_blue[0], f_blue[1], f_blue[2], f_green[0], f_green[1], f_green[2], f_inner[0], f_inner[1], f_inner[2], f_red[0], f_red[1], f_red[2]);
    JAGE_CHECK(is(f_blue, 0, 0, 255) && is(f_green, 0, 96, 0) && is(f_inner, 0, 255, 0) && is(f_red, 255, 0, 0));
    // 0.3 wide (-0.15 to 0.15) with 0.375 of borders: they shrink in proportion to 0.2 and 0.1, so red reaches 0.05 (an even split would
    // end it at 0); no centre; outside it the clear colour
    const auto w_red = at(-0.08f, -0.8f), w_shrunk = at(0.02f, -0.8f), w_blue = at(0.11f, -0.8f), w_out = at(0.2f, -0.8f);
    std::printf("    narrow: %u %u %u | %u %u %u | %u %u %u | %u %u %u\n", w_red[0], w_red[1], w_red[2], w_shrunk[0], w_shrunk[1], w_shrunk[2], w_blue[0], w_blue[1], w_blue[2], w_out[0], w_out[1], w_out[2]);
    JAGE_CHECK(is(w_red, 255, 0, 0) && is(w_shrunk, 255, 0, 0) && is(w_blue, 0, 0, 255) && is(w_out, 0, 0, 0));
    // Tiled, -1.45 to 1.45: the centre repeats 4.04 times from -1.2 (seams -0.575, 0.05, 0.675), the bottom strip with it; tile two is
    // green from -0.575 and dark green from -0.2625; no pixel of the row, the seams included, takes a border's colour
    const auto is_centre = [](const std::array<std::uint8_t, 4>& p) { return p[0] < 40 && p[2] < 40 && p[1] >= 56; };
    std::uint32_t off = 0, seen = 0;
    const float pixel = 4.0f / static_cast<float>(settings.height);
    for (float x = -1.2f + pixel; x < 1.325f - pixel; x += pixel / 2) {
        const auto p = at(x, 1.0f);
        ++seen;
        if (!is_centre(p)) { if (off < 4) std::printf("    border colour at x %.4f: %u %u %u\n", static_cast<double>(x), p[0], p[1], p[2]); ++off; }
    }
    for (const float seam : {-0.575f, 0.05f, 0.675f}) {
        const auto p = at(seam, 1.0f);
        std::printf("    seam at %.3f: %u %u %u\n", static_cast<double>(seam), p[0], p[1], p[2]);
        JAGE_CHECK(is_centre(p));
    }
    const auto t_first = at(-0.42f, 1.0f), t_second = at(-0.11f, 1.0f), b_first = at(-0.42f, 0.72f), b_second = at(-0.11f, 0.72f);
    std::printf("    second tile: %u %u %u | %u %u %u; bottom strip: %u %u %u | %u %u %u\n", t_first[0], t_first[1], t_first[2], t_second[0], t_second[1], t_second[2], b_first[0], b_first[1], b_first[2], b_second[0], b_second[1], b_second[2]);
    JAGE_CHECK(is(t_first, 0, 255, 0) && is(t_second, 0, 96, 0) && is(b_first, 255, 255, 0) && is(b_second, 255, 128, 0));
    const auto t_red = at(-1.4f, 1.0f), t_blue = at(1.41f, 1.0f);
    std::printf("    tiled row: %u of %u samples in a border colour; ends %u %u %u and %u %u %u\n", off, seen, t_red[0], t_red[1], t_red[2], t_blue[0], t_blue[1], t_blue[2]);
    JAGE_CHECK(off == 0 && is(t_red, 255, 0, 0) && is(t_blue, 0, 0, 255));
    // the words the GPU reads: shares of the drawn size and the tiles in 16.16
    const auto unorm16 = [](double v) { return static_cast<std::uint32_t>(v * 65535.0 + 0.5); };
    const std::uint32_t want_tiled[4] = {unorm16(0.25 / 2.9) | unorm16(0.25 / 0.8) << 16, unorm16(0.125 / 2.9) | unorm16(0.125 / 0.8) << 16,
                                         static_cast<std::uint32_t>((2.9 - 0.375) / 0.625 * 65536.0 + 0.5), static_cast<std::uint32_t>((0.8 - 0.375) / 0.625 * 65536.0 + 0.5)};
    bool read = false, read_narrow = false;
    for (const rn::Bucket& b : renderer.buckets())
        for (std::uint32_t k = 0; k < b.instance_count; ++k) {
            const std::uint64_t e = renderer.drawn_entity(b, k);
            if (e != tiled.id() && e != sliced.id() && e != narrow.id()) continue;
            const rn::GpuInstance gi = renderer.drawn_record(b, k);
            const std::vector<std::uint32_t> gpu = gpu_sprite_read(*dev, gi);
            JAGE_CHECK(gpu.size() == rn::kSpriteWords + 9);
            if (gpu.size() != rn::kSpriteWords + 9) continue;
            std::printf("    %s: words 3 %08x, 8 %08x, 9 %08x, 10 %08x, 11 %08x\n", e == tiled.id() ? "tiled" : e == narrow.id() ? "narrow" : "sliced", gpu[3], gpu[8], gpu[9], gpu[10], gpu[11]);
            if (e == tiled.id()) {
                JAGE_CHECK(((gpu[3] >> 16) & 3u) == 2u);
                for (std::size_t i = 0; i < 4; ++i) {
                    const std::uint32_t lo_have = gpu[8 + i] & 0xFFFFu, lo_want = want_tiled[i] & 0xFFFFu, hi_have = gpu[8 + i] >> 16, hi_want = want_tiled[i] >> 16;
                    if (i < 2) JAGE_CHECK(std::max(lo_have, lo_want) - std::min(lo_have, lo_want) <= 1 && std::max(hi_have, hi_want) - std::min(hi_have, hi_want) <= 1);
                    else JAGE_CHECK(std::max(gpu[8 + i], want_tiled[i]) - std::min(gpu[8 + i], want_tiled[i]) <= 4);
                }
                read = true;
            } else if (e == narrow.id()) {
                // the proportional shrink: 0.25 of 0.375 of a 0.3 size, two thirds, and the right border one third
                JAGE_CHECK((gpu[8] & 0xFFFFu) == unorm16(2.0 / 3.0) && (gpu[9] & 0xFFFFu) == unorm16(1.0 / 3.0));
                read_narrow = true;
            } else {
                JAGE_CHECK(((gpu[3] >> 16) & 3u) == 1u && gpu[10] == 0 && gpu[11] == 0);
                JAGE_CHECK((gpu[8] & 0xFFFFu) == unorm16(0.25 / 1.6) && (gpu[9] & 0xFFFFu) == unorm16(0.125 / 1.6));
            }
        }
    JAGE_CHECK(read && read_narrow);
}

// The draw bound (manual 46): 10 000 sprites of one atlas of 50 layers and one material on two sorting layers at two orders, every
// third flipped, draw in one run; in two with rank breaks; in one sorted along y. The frame matches this backend's sprites-10k.
JAGE_TEST(spritesgpu, ten_thousand_sprites_in_fifty_layers_draw_in_one_draw) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "the draw bound")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteBoundScene scene;
    JAGE_CHECK(rn::build_sprite_bound_scene(renderer, world, rn::SpriteBoundOptions{}, scene, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const rn::RenderSettings settings = rn::sprite_bound_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const rn::RenderStats one = renderer.stats();
    renderer.set_sprite_run_break(rn::SpriteRunBreak::Rank);
    std::vector<std::uint8_t> ranked;
    JAGE_CHECK(renderer.render_to_image(world, settings, ranked, error));
    const rn::RenderStats two = renderer.stats();
    renderer.set_sprite_run_break(rn::SpriteRunBreak::None);
    rn::SpriteSettings y_sort = renderer.sprite_settings();
    y_sort.transparency_sort = rn::TransparencySort::CustomAxis;
    y_sort.transparency_sort_axis = {0, 1, 0};
    renderer.set_sprite_settings(y_sort);
    std::vector<std::uint8_t> sorted;
    JAGE_CHECK(renderer.render_to_image(world, settings, sorted, error));
    const rn::RenderStats axis = renderer.stats();
    std::printf("    %u atlas layers; %u sprites: %u sprite draws, %u with rank breaks, %u along y; %u draws in the frame\n", scene.layers, one.sprites, one.sprite_draws, two.sprite_draws, axis.sprite_draws, one.draws);
    JAGE_CHECK(scene.layers == 50 && one.sprites == 10000 && one.visible == 10000);
    JAGE_CHECK(one.sprite_draws == 1 && two.sprite_draws == 2 && axis.sprite_draws == 1 && renderer.sprite_draws() == 1);
    // ranks split the frame in two: Default under Layer 1, so the ranked frame is the one-run frame
    JAGE_CHECK(ranked == img);
    // the reference: the file of this backend; a run under JAGE_WRITE_REFERENCES writes it
    const jage::rhi::Backend backend = dev->capabilities().backend;
    const std::string ref_file = std::string(JAGE_RENDERER_REFS) + "/" + rn::sprite_bound_reference_name(backend);
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(ref_file, img, ref, rn::owns_reference(backend))) {
        const std::size_t diff = jage::rhi::compare_reference(img, ref, 4u);
        if (diff != 0) { std::printf("    %zu bytes differ from %s\n", diff, ref_file.c_str()); jage::test::keep_actual(ref_file, img); }
        JAGE_CHECK(diff == 0);
    }
}

namespace {

// A project of three textures in sprite mode: a sheet of four 16 x 16 frames packed by one atlas, and two Single icons outside it.
struct SpriteProject {
    std::vector<std::uint64_t> frames;  // the sheet's sprites f0 to f3: red, green, blue, white
    std::uint64_t atlas = 0, sheet = 0, icon = 0, other = 0;
};

bool make_sprite_project(const std::string& root, SpriteProject& out) {
    std::string error;
    if (!jage::scene::Project::create(root, "Sprites", error) || !p::create_directories(p::join(root, "assets/sheet")) || !p::create_directories(p::join(root, "assets/loose"))) return false;
    const auto fill = [](std::uint32_t w, std::uint32_t h, const std::vector<std::array<std::uint8_t, 3>>& cells) {
        a::Image img;
        img.width = w; img.height = h; img.format = a::PixelFormat::RGBA8; img.srgb = true;
        img.pixels.assign(static_cast<std::size_t>(w) * h * 4u, 255);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) std::memcpy(&img.pixels[(static_cast<std::size_t>(y) * w + x) * 4u], cells[x / 16].data(), 3);
        return a::encode_png(img);
    };
    if (!p::write_file(p::join(root, "assets/sheet/frames.png"), fill(64, 16, {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}})) ||
        !p::write_file(p::join(root, "assets/loose/icon.png"), fill(16, 16, {{255, 255, 0}})) || !p::write_file(p::join(root, "assets/loose/other.png"), fill(16, 16, {{255, 0, 255}})) ||
        !p::write_text(p::join(root, "assets/sheet/frames.spriteatlas.json"), R"({"include": ["sheet"], "compression": "none", "filter_mode": "point"})"))
        return false;
    a::Database db(root);
    if (!db.open()) return false;
    db.scan();
    const auto set = [&](std::string_view path, std::string_view settings) {
        jage::core::json::Value v;
        jage::core::json::ParseError pe;
        const auto rec = db.find_path(path);
        return rec != nullptr && jage::core::json::parse(settings, v, pe) && db.set_entry_settings(rec->id, v);
    };
    if (!set("sheet/frames.png", R"({"sprite_mode": "multiple", "pixels_per_unit": 16, "filter_mode": "point", "sprites": [{"name": "f0", "rect": [0, 0, 16, 16]}, {"name": "f1", "rect": [16, 0, 16, 16]}, {"name": "f2", "rect": [32, 0, 16, 16]}, {"name": "f3", "rect": [48, 0, 16, 16]}]})") ||
        !set("loose/icon.png", R"({"sprite_mode": "single", "pixels_per_unit": 16, "filter_mode": "point"})") || !set("loose/other.png", R"({"sprite_mode": "single", "pixels_per_unit": 16, "filter_mode": "point"})"))
        return false;
    db.scan();
    if (!db.save()) return false;
    const auto sheet = db.find_path("sheet/frames.png");
    const auto atlas = db.find_path("sheet/frames.spriteatlas.json");
    const auto icon = db.find_path("loose/icon.png");
    const auto other = db.find_path("loose/other.png");
    if (sheet == nullptr || atlas == nullptr || icon == nullptr || other == nullptr) return false;
    out.sheet = sheet->id.value; out.atlas = atlas->id.value; out.icon = icon->id.value; out.other = other->id.value;
    for (const char* name : {"f0", "f1", "f2", "f3"}) out.frames.push_back(a::AssetId::sub(sheet->id, a::sprite_subasset_name(name)).value);
    return true;
}

jage::ecs::Entity sprite_camera(jage::ecs::World& world) {
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity e = world.create(types);
    world.get<jage::scene::Transform>(e)->position = {0, 0, 5};
    rn::Camera* c = world.get<rn::Camera>(e);
    c->orthographic = true; c->ortho_size = 2;
    c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1}; c->main = true; c->post_processing = false;
    return e;
}

// Upload steps until the streamer has nothing pending; false after 30 s.
bool drain_sprites(rn::StreamedAssets& sa) {
    const std::int64_t t0 = jage::platform::monotonic_ns();
    while (sa.assets_pending() != 0 && jage::platform::monotonic_ns() - t0 < 30'000'000'000LL) {
        sa.upload();
        jage::platform::sleep_ns(1'000'000);
    }
    sa.upload();
    return sa.assets_pending() == 0;
}

}  // namespace

// A scene's sprites bind with their pages for the scenes; a release frees what no entity names, and a page with its last sprite,
// so the texture store holds as many textures as before the scene.
JAGE_TEST(spritesgpu, a_released_scene_frees_its_pages) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite release")) return;
    Jobs jobs;
    rn::link_renderer_components();
    const jage::test::TempDir root_tmp("renderer-sprite-release", false);
    SpriteProject sp;
    JAGE_CHECK(make_sprite_project(root_tmp.path(), sp));
    if (sp.frames.size() != 4) return;
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(root_tmp.path(), error));
    a::Database db(root_tmp.path());
    JAGE_CHECK(db.open());
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    (void)sprite_camera(world);
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::size_t before = renderer.textures().count();
    // the scene names one frame of the atlas and the icon: the binder binds both pages and every sprite of each
    jage::scene::Document doc;
    const char* const refs[] = {"f1", "icon"};
    for (const char* name : refs) {
        const std::uint64_t id = std::string_view(name) == "icon" ? sp.icon : sp.frames[1];
        jage::core::json::Value v;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(std::string(R"({"sprite": ")") + a::AssetId{id}.str() + "\"}", v, pe));
        doc.create(name, jage::scene::LocalId{}).components["SpriteRenderer"] = v;
    }
    JAGE_CHECK(rn::bind_project_assets(renderer, project, db, doc, error, nullptr, rn::Renderer::AssetOwner::Scenes));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const jage::ecs::Entity frame = spawn_sprite(world, {-1, 0, 0}, sp.frames[1]);
    const jage::ecs::Entity icon = spawn_sprite(world, {1, 0, 0}, sp.icon);
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::size_t bound = renderer.textures().count();
    std::printf("    textures before %zu, with the scene %zu; pages %zu, sprites %zu, the atlas page counts %u\n", before, bound, renderer.sprite_page_count(), renderer.sprite_count(), renderer.sprite_page_sprites(sp.atlas));
    JAGE_CHECK(bound == before + 2 && renderer.sprite_page_count() == 2 && renderer.sprite_page_sprites(sp.atlas) == 4 && renderer.sprite_draws() >= 1);
    const auto release = [&] {
        jage::scene::AssetUsers users(renderer.scene_asset_ids());
        jage::scene::count_asset_users(world, users);
        renderer.release_unused_assets(users);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    };
    // the frame's entity goes: the atlas's four sprites are unused and its page goes with the last of them
    world.destroy(frame);
    release();
    std::printf("    without the frame: textures %zu, pages %zu, sprites %zu\n", renderer.textures().count(), renderer.sprite_page_count(), renderer.sprite_count());
    JAGE_CHECK(renderer.textures().count() == before + 1 && renderer.sprite_page_count() == 1 && renderer.sprite_binding(sp.frames[1]) == nullptr && renderer.sprite_binding(sp.icon) != nullptr);
    // a runtime sprite over the icon's page texture keeps the texture when the icon's page goes, until it is destroyed
    const std::string icon_key(renderer.sprite_page_texture(sp.icon));
    const std::uint16_t no_border[4] = {0, 0, 0, 0};
    const std::uint64_t runtime = renderer.create_sprite(icon_key, a::SpriteRect{0, 0, 16, 16}, {0.5f, 0.5f}, 16, no_border);
    world.destroy(icon);
    release();
    const bool kept_for_runtime = runtime != 0 && renderer.textures().find(icon_key) != 0 && renderer.sprite_page_block(sp.icon) == 0;
    renderer.destroy_sprite(runtime);
    release();
    std::printf("    without both: icon texture kept for a runtime sprite %d; textures %zu, pages %zu, sprites %zu, freed textures %llu\n", kept_for_runtime ? 1 : 0, renderer.textures().count(), renderer.sprite_page_count(), renderer.sprite_count(), static_cast<unsigned long long>(renderer.asset_counts().freed_textures));
    JAGE_CHECK(kept_for_runtime);
    JAGE_CHECK(renderer.textures().count() == before && renderer.sprite_page_count() == 0 && renderer.sprite_count() == 0);
    // the caller binds the atlas by its id: every sprite of it is the caller's, so a release frees none of them
    JAGE_CHECK(rn::bind_sprite_asset(renderer, db, sp.atlas, error));
    release();
    std::printf("    a caller's atlas after a release: page sprites %u, frame 0 bound %d, atlas bound %d\n", renderer.sprite_page_sprites(sp.atlas), renderer.sprite_binding(sp.frames[0]) != nullptr ? 1 : 0, renderer.asset_bound_now(sp.atlas) ? 1 : 0);
    JAGE_CHECK(renderer.sprite_page_sprites(sp.atlas) == 4 && renderer.sprite_binding(sp.frames[0]) != nullptr && renderer.asset_bound_now(sp.atlas));
}

JAGE_TEST(streamedassets, a_texture_answer_arriving_across_an_index_change_asks_again_for_the_sprite) {
    auto dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite on a changed index")) return;
    rn::link_renderer_components();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    constexpr std::uint64_t id = 0x4abc;
    std::size_t reads = 0;
    renderer.set_asset_awaiter([&](std::span<const std::uint64_t> ids) { if (std::ranges::find(ids, id) != ids.end()) ++reads; });
    renderer.set_await_assets(true);
    jage::ecs::World world;
    (void)sprite_camera(world);
    (void)spawn_sprite(world, {0, 0, 0}, id);
    world.advance_tick();
    std::vector<std::uint8_t> img;
    const auto frame = [&] { return renderer.render_to_image(world, rn::sprite_scene_settings(), img, error); };
    JAGE_CHECK(frame() && reads == 1 && renderer.awaits_asset(id));
    // The texture was read just before the index with its sprite arrived. The next frame takes both.
    renderer.finish_awaited_asset(id, true);
    renderer.take_new_index();
    JAGE_CHECK(frame() && reads == 2 && renderer.awaits_asset(id));
    JAGE_CHECK(frame() && reads == 2 && renderer.await_counts().pending == 1);
    renderer.finish_awaited_asset(id, false);
    JAGE_CHECK(frame() && renderer.await_counts().pending == 0 && reads == 2);
}

// A sprite code names that nothing bound waits through the gate, reaches the streamer, whose read of its page binds it with every
// sprite of the page off the frame; the frame after draws it, and no binder bound anything on a frame.
JAGE_TEST(streamedassets, a_coded_sprite_binds_through_the_streamer) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite streamer")) return;
    Jobs jobs;
    rn::link_renderer_components();
    const jage::test::TempDir root_tmp("renderer-sprite-streamer", false);
    SpriteProject sp;
    JAGE_CHECK(make_sprite_project(root_tmp.path(), sp));
    if (sp.frames.size() != 4) return;
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(root_tmp.path(), error));
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    rn::StreamedAssets sa(renderer, project);
    JAGE_CHECK(sa.start(error));
    renderer.set_asset_awaiter([&sa](std::span<const std::uint64_t> ids) { sa.want_assets(ids); });
    renderer.set_await_assets(true);
    std::vector<std::uint64_t> asked;
    renderer.set_asset_binder([&](std::uint64_t id, rn::Renderer::MissedAsset) { asked.push_back(id); return false; });
    jage::ecs::World world;
    const jage::ecs::Entity camera = sprite_camera(world);
    const jage::ecs::Entity e = spawn_sprite(world, {0, 0, 0}, sp.frames[2]);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::uint32_t withheld = renderer.stats().extract.instances == 0 && renderer.sprite_draws() == 0 ? 1u : 0u;
    const std::uint64_t awaited = sa.counters().assets_awaited;
    JAGE_CHECK(drain_sprites(sa));
    const bool bound = renderer.sprite_binding(sp.frames[2]) != nullptr;
    const std::size_t page_sprites = renderer.sprite_page_sprites(sp.atlas);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const auto centre = pixel_at(world, camera, img, settings.width, settings.height, {0, 0, 0});
    std::printf("    first frame withheld %u, awaited %llu; bound off the frame %d with %zu sprites of its page; then %u rows, %u sprite draws, centre %u %u %u; binder asked %zu\n", withheld,
                static_cast<unsigned long long>(awaited), bound ? 1 : 0, page_sprites, renderer.stats().extract.instances, renderer.sprite_draws(), centre[0], centre[1], centre[2], asked.size());
    JAGE_CHECK(withheld == 1 && awaited == 1 && bound && page_sprites == 4);
    JAGE_CHECK(renderer.stats().extract.instances == 1 && renderer.sprite_draws() == 1 && centre[2] > 200 && centre[0] < 40 && centre[1] < 40);
    JAGE_CHECK(asked.empty() && renderer.asset_counts().rebound == 0);
    // Assets.Bind of a sprite id: bound ahead through the same read, its group ends without a failure
    const std::uint64_t ahead[] = {sp.other};
    sa.bind_ahead(7, ahead);
    JAGE_CHECK(drain_sprites(sa));
    const rn::StreamedAssets::AheadState state = sa.ahead_state(7);
    std::printf("    bound ahead: pending %u, failed %u, bound %d\n", state.pending, state.failed, renderer.sprite_binding(sp.other) != nullptr ? 1 : 0);
    JAGE_CHECK(state.pending == 0 && state.failed == 0 && renderer.sprite_binding(sp.other) != nullptr && renderer.asset_bound_now(sp.other));
    sa.drop_ahead(7);
    // an atlas id bound ahead: its group ends without a failure and Assets.IsBound answers for it
    const std::uint64_t atlas_ahead[] = {sp.atlas};
    sa.bind_ahead(8, atlas_ahead);
    JAGE_CHECK(drain_sprites(sa));
    const rn::StreamedAssets::AheadState atlas_state = sa.ahead_state(8);
    std::printf("    atlas bound ahead: pending %u, failed %u, bound %d\n", atlas_state.pending, atlas_state.failed, renderer.asset_bound_now(sp.atlas) ? 1 : 0);
    JAGE_CHECK(atlas_state.pending == 0 && atlas_state.failed == 0 && renderer.asset_bound_now(sp.atlas));
    sa.drop_ahead(8);
    (void)e;
    renderer.set_asset_awaiter({});
    renderer.set_asset_binder({});
}

// A flipbook's frames preloaded before it plays bind ahead and stay pinned: no frame of it is withheld, while a sprite nothing
// preloaded is withheld the frame code names it; a release keeps the pinned frames until the preload is released.
JAGE_TEST(sprites, a_preloaded_flipbook_never_withholds_a_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite preload")) return;
    Jobs jobs;
    rn::link_renderer_components();
    const jage::test::TempDir root_tmp("renderer-sprite-preload", false);
    SpriteProject sp;
    JAGE_CHECK(make_sprite_project(root_tmp.path(), sp));
    if (sp.frames.size() != 4) return;
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(root_tmp.path(), error));
    a::Database db(root_tmp.path());
    JAGE_CHECK(db.open());
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    rn::StreamedAssets sa(renderer, project);
    JAGE_CHECK(sa.start(error));
    renderer.set_asset_awaiter([&sa](std::span<const std::uint64_t> ids) { sa.want_assets(ids); });
    renderer.set_await_assets(true);
    jage::ecs::World world;
    (void)sprite_camera(world);
    JAGE_CHECK(rn::bind_sprite_asset(renderer, db, sp.icon, error, {}, rn::Renderer::AssetOwner::Scenes));
    const jage::ecs::Entity e = spawn_sprite(world, {0, 0, 0}, sp.icon);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    // the flipbook's frames ahead of it, by their ids; the streamer reads their page once
    renderer.preload_sprites(sp.frames);
    JAGE_CHECK(drain_sprites(sa));
    std::vector<std::uint32_t> withheld;
    for (int loop = 0; loop < 2; ++loop)
        for (const std::uint64_t f : sp.frames) {
            world.get<rn::SpriteRenderer>(e)->sprite.id = f;
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
            // the entity's one row: extracted and drawn, or withheld
            withheld.push_back(renderer.stats().extract.instances == 1 && renderer.sprite_draws() == 1 ? 0u : 1u);
            // a release between frames keeps what the preload pins, though no entity names the other frames
            jage::scene::AssetUsers users(renderer.scene_asset_ids());
            jage::scene::count_asset_users(world, users);
            renderer.release_unused_assets(users);
        }
    // a sprite nothing preloaded: withheld the frame code names it
    world.get<rn::SpriteRenderer>(e)->sprite.id = sp.other;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::uint32_t unpreloaded = renderer.stats().extract.instances == 0 && renderer.sprite_draws() == 0 ? 1u : 0u;
    std::string shown;
    for (const std::uint32_t w : withheld) shown += std::to_string(w) + " ";
    std::printf("    withheld per flipbook frame: %s; a sprite nothing preloaded: %u; pinned %zu\n", shown.c_str(), unpreloaded, renderer.pinned_assets());
    JAGE_CHECK(withheld.size() == 8 && std::ranges::all_of(withheld, [](std::uint32_t w) { return w == 0; }));
    JAGE_CHECK(unpreloaded == 1 && renderer.pinned_assets() == 4);
    // released, the frames go at the next release
    renderer.release_preloaded_sprites(sp.frames);
    jage::scene::AssetUsers users(renderer.scene_asset_ids());
    jage::scene::count_asset_users(world, users);
    renderer.release_unused_assets(users);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    JAGE_CHECK(renderer.sprite_binding(sp.frames[0]) == nullptr && renderer.sprite_page_block(sp.atlas) == 0);
    // the atlas preloaded by its id: all its sprites bind, and its pin keeps every one through a release
    const std::uint64_t atlas[] = {sp.atlas};
    renderer.preload_sprites(atlas);
    JAGE_CHECK(drain_sprites(sa));
    jage::scene::AssetUsers atlas_users(renderer.scene_asset_ids());
    jage::scene::count_asset_users(world, atlas_users);
    renderer.release_unused_assets(atlas_users);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::uint32_t kept = renderer.sprite_page_sprites(sp.atlas);
    const bool atlas_bound = renderer.asset_bound_now(sp.atlas);
    renderer.release_preloaded_sprites(atlas);
    jage::scene::AssetUsers after(renderer.scene_asset_ids());
    jage::scene::count_asset_users(world, after);
    renderer.release_unused_assets(after);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    atlas preloaded: %u sprites kept through a release, bound %d; released: page %llu, bound %d\n", kept, atlas_bound ? 1 : 0, static_cast<unsigned long long>(renderer.sprite_page_block(sp.atlas)), renderer.asset_bound_now(sp.atlas) ? 1 : 0);
    JAGE_CHECK(kept == 4 && atlas_bound && renderer.sprite_page_block(sp.atlas) == 0 && !renderer.asset_bound_now(sp.atlas));
    renderer.set_asset_awaiter({});
}

// An atlas a chunk streams is the streamer's with all its sprites: the chunk's release frees the page, unless a pin on the atlas
// keeps it; then the first scene release after the unpin frees it.
JAGE_TEST(streamedassets, a_streamed_atlas_is_the_streamers_and_a_pin_keeps_it) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "streamed atlas")) return;
    Jobs jobs;
    rn::link_renderer_components();
    const jage::test::TempDir root_tmp("renderer-sprite-streamed-atlas", false);
    SpriteProject sp;
    JAGE_CHECK(make_sprite_project(root_tmp.path(), sp));
    if (sp.frames.size() != 4) return;
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(root_tmp.path(), error));
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    rn::StreamedAssets sa(renderer, project);
    JAGE_CHECK(sa.start(error));
    jage::ecs::World world;
    (void)sprite_camera(world);
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::size_t before = renderer.textures().count();
    const auto cycle = [&](std::uint32_t chunk) {
        const std::uint64_t ids[] = {sp.atlas};
        sa.want(chunk, ids);
        for (const jage::test::HangDeadline deadline; !sa.ready(chunk) && deadline.open();) {
            sa.upload();
            jage::platform::sleep_ns(1'000'000);
        }
        JAGE_CHECK(sa.ready(chunk));
        const bool streamed = renderer.streamed_asset(sp.atlas) && std::ranges::all_of(sp.frames, [&](std::uint64_t f) { return renderer.streamed_asset(f); });
        std::printf("    chunk %u: page sprites %u, atlas bound %d, the streamer's %d\n", chunk, renderer.sprite_page_sprites(sp.atlas), renderer.asset_bound_now(sp.atlas) ? 1 : 0, streamed ? 1 : 0);
        JAGE_CHECK(renderer.sprite_page_sprites(sp.atlas) == 4 && renderer.asset_bound_now(sp.atlas) && streamed);
    };
    // released with its chunk: the page and its texture go
    cycle(1);
    sa.release(1);
    sa.upload();
    std::printf("    released: page %llu, textures %zu of %zu before\n", static_cast<unsigned long long>(renderer.sprite_page_block(sp.atlas)), renderer.textures().count(), before);
    JAGE_CHECK(renderer.sprite_page_block(sp.atlas) == 0 && !renderer.asset_bound_now(sp.atlas) && renderer.textures().count() == before);
    // pinned when its chunk goes: kept, then freed by the first release after the unpin
    cycle(2);
    renderer.pin_asset(sp.atlas);
    sa.release(2);
    sa.upload();
    const std::uint32_t pinned = renderer.sprite_page_sprites(sp.atlas);
    renderer.unpin_asset(sp.atlas);
    jage::scene::AssetUsers users(renderer.scene_asset_ids());
    jage::scene::count_asset_users(world, users);
    renderer.release_unused_assets(users);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    pinned through the chunk's release: %u sprites; after the unpin and a release: page %llu, textures %zu\n", pinned, static_cast<unsigned long long>(renderer.sprite_page_block(sp.atlas)), renderer.textures().count());
    JAGE_CHECK(pinned == 4 && renderer.sprite_page_block(sp.atlas) == 0 && renderer.textures().count() == before);
}

// A bound atlas re-packed (a member's texels changed) and read again takes the new page: a new store key, the old texture freed,
// the same sprites with their owners, and the frame draws the new texels.
JAGE_TEST(sprites, a_repacked_atlas_rebinds_its_page) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite re-pack")) return;
    Jobs jobs;
    rn::link_renderer_components();
    const jage::test::TempDir root_tmp("renderer-sprite-repack", false);
    SpriteProject sp;
    JAGE_CHECK(make_sprite_project(root_tmp.path(), sp));
    if (sp.frames.size() != 4) return;
    std::string error;
    a::Database db(root_tmp.path());
    JAGE_CHECK(db.open());
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    const jage::ecs::Entity camera = sprite_camera(world);
    (void)spawn_sprite(world, {0, 0, 0}, sp.frames[1]);
    world.advance_tick();
    JAGE_CHECK(rn::bind_sprite_asset(renderer, db, sp.frames[1], error, {}, rn::Renderer::AssetOwner::Caller));
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::string first(renderer.sprite_page_texture(sp.atlas));
    const std::size_t count = renderer.textures().count();
    // the second frame turns from green to blue
    a::Image sheet;
    sheet.width = 64; sheet.height = 16; sheet.format = a::PixelFormat::RGBA8; sheet.srgb = true;
    sheet.pixels.assign(64u * 16u * 4u, 255);
    const std::array<std::uint8_t, 3> cells[4] = {{255, 0, 0}, {0, 0, 255}, {0, 0, 255}, {255, 255, 255}};
    for (std::uint32_t y = 0; y < 16; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) std::memcpy(&sheet.pixels[(static_cast<std::size_t>(y) * 64 + x) * 4u], cells[x / 16].data(), 3);
    JAGE_CHECK(p::write_file(p::join(root_tmp.path(), "assets/sheet/frames.png"), a::encode_png(sheet)));
    db.scan();
    JAGE_CHECK(rn::refresh_sprite_page(renderer, db, sp.frames[1], error));
    const std::string second(renderer.sprite_page_texture(sp.atlas));
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const auto centre = pixel_at(world, camera, img, settings.width, settings.height, {0, 0, 0});
    const std::uint32_t page_sprites = renderer.sprite_page_sprites(sp.atlas);
    // the caller's sprite survives a release with nothing naming it
    jage::scene::AssetUsers users(renderer.scene_asset_ids());
    renderer.release_unused_assets(users);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    re-packed: key %s -> %s, textures %zu -> %zu, page sprites %u, centre %u %u %u, frame 1 bound after a release %d\n", first.c_str(), second.c_str(), count, renderer.textures().count(),
                page_sprites, centre[0], centre[1], centre[2], renderer.sprite_binding(sp.frames[1]) != nullptr ? 1 : 0);
    JAGE_CHECK(!first.empty() && !second.empty() && first != second && renderer.textures().find(first) == 0 && renderer.textures().count() == count);
    JAGE_CHECK(page_sprites == 4 && centre[2] > 200 && centre[1] < 40 && renderer.sprite_binding(sp.frames[1]) != nullptr);
}

// The CLI twins of the sprite and sorting layer commands (D329 sections 8.3 and 8.4): jage sprite info and pack, and through
// jage edit sorting_layers.add and list and sprite.reset_size, each answering as its editor command does.
JAGE_TEST(spritescli, sorting_layer_and_sprite_commands) {
    const jage::test::TempDir tmp("sprites-cli");
    const std::string root = tmp.child("project");
    SpriteProject sp;
    JAGE_CHECK(make_sprite_project(root, sp));
    // a scene with a Sliced renderer of the sheet's second frame drawn at 3 x 2 units
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
    jage::core::json::Value renderer;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(R"({"sprite": ")" + a::AssetId{sp.frames[1]}.str() + R"(", "draw_mode": "Sliced", "size": [3.0, 2.0]})", renderer, pe));
    jage::scene::Entity& panel = doc.create("Panel", jage::scene::LocalId{});
    panel.components["Transform"] = jage::core::json::Value(jage::core::json::Object{});
    panel.components["SpriteRenderer"] = renderer;
    const std::string panel_id = panel.id.str();
    JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    p::ProcessResult res;
    const std::string_view info[] = {"sprite", "info", root, "sheet/frames.png", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, info, res));
    jage::core::json::Value table;
    JAGE_CHECK(jage::core::json::parse(res.stdout_text, table, pe) && table.find("sprites") != nullptr && table.find("sprites")->as_array().size() == 4);
    const std::string_view pack[] = {"sprite", "pack", root, "sheet/frames.spriteatlas.json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, pack, res) && res.stdout_text.find("4 sprites in 1 layers") != std::string::npos);
    std::printf("    jage sprite pack: %s", res.stdout_text.c_str());
    const std::string_view add[] = {"edit", "sorting_layers.add", "--project", root, "name=Front"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, add, res) && res.stdout_text.find("\"id\": 1") != std::string::npos);
    const std::string_view list[] = {"edit", "sorting_layers.list", "--project", root};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, list, res) && res.stdout_text.find("\"Front\"") != std::string::npos && res.stdout_text.find("\"Default\"") != std::string::npos);
    std::printf("    sorting_layers.list: %s", res.stdout_text.c_str());
    const std::string id_arg = "id=" + panel_id;
    const std::string_view reset[] = {"edit", "sprite.reset_size", "--project", root, "--scene", "main", id_arg};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, reset, res));
    std::printf("    sprite.reset_size: %s", res.stdout_text.c_str());
    jage::scene::Document saved;
    JAGE_CHECK(saved.load(p::join(root, "scenes/main"), issues));
    const jage::scene::Entity* e = saved.find(jage::scene::LocalId::parse(panel_id));
    const jage::core::json::Value* size = e != nullptr && e->components.contains("SpriteRenderer") ? e->components.at("SpriteRenderer").find("size") : nullptr;
    // 16 texels at 16 pixels per unit: one unit each way
    JAGE_CHECK(size != nullptr && size->type() == jage::core::json::Type::Array && size->as_array().size() == 2 && size->as_array()[0].as_double() == 1.0 && size->as_array()[1].as_double() == 1.0);
    // an entity without a sprite renderer is refused, naming it
    const std::string_view refused[] = {"edit", "sprite.reset_size", "--project", root, "--scene", "main", "id=0000000000000001"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, refused, res, 1) && res.stdout_text.find("refused:") != std::string::npos);
}

namespace {

struct Diagnostics {
    std::mutex mu;
    std::vector<std::string> warnings;
    static void listener(const jage::core::Diagnostic& d, void* user, void*) {
        auto* self = static_cast<Diagnostics*>(user);
        const std::lock_guard lock(self->mu);
        if (d.severity == jage::core::Severity::Warning) self->warnings.emplace_back(d.message);
    }
    Diagnostics() { jage::core::set_diagnostic_listener(&listener, this, nullptr); }
    ~Diagnostics() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    Diagnostics(const Diagnostics&) = delete;
    Diagnostics& operator=(const Diagnostics&) = delete;
    std::size_t count(std::string_view needle) {
        const std::lock_guard lock(mu);
        return static_cast<std::size_t>(std::count_if(warnings.begin(), warnings.end(), [&](const std::string& w) { return w.find(needle) != std::string::npos; }));
    }
};

// The mask event draws of the last frame: per push (1) or pop (2) run the entities it draws.
std::vector<std::pair<std::uint8_t, std::vector<std::uint64_t>>> mask_runs(const rn::Renderer& renderer) {
    std::vector<std::pair<std::uint8_t, std::vector<std::uint64_t>>> out;
    for (const rn::Bucket& b : renderer.buckets()) {
        if (b.sprite_stencil != 1 && b.sprite_stencil != 2) continue;
        std::vector<std::uint64_t> ids;
        for (std::uint32_t k = 0; k < b.instance_count; ++k) ids.push_back(renderer.drawn_entity(b, k));
        out.emplace_back(b.sprite_stencil, std::move(ids));
    }
    return out;
}

jage::ecs::Entity spawn_mask(jage::ecs::World& world, const jage::schema::Vec3& at, float scale, bool custom, std::int16_t back, std::int16_t front) {
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::SpriteMask>()};
    const jage::ecs::Entity e = world.create(types);
    jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
    t->position = at;
    t->scale = {scale, scale, 1};
    rn::SpriteMask* m = world.get<rn::SpriteMask>(e);
    m->sprite.id = rn::SpriteMaskScene::kDisc;
    m->custom_range = custom;
    m->back_order = back;
    m->front_order = front;
    return e;
}

jage::ecs::Entity spawn_group(jage::ecs::World& world, std::int16_t order, jage::ecs::Entity parent = {}, bool at_root = false) {
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::SortingGroup>()};
    const jage::ecs::Entity e = world.create(types);
    world.get<rn::SortingGroup>(e)->order_in_layer = order;
    world.get<rn::SortingGroup>(e)->sort_at_root = at_root;
    if (parent.valid()) JAGE_CHECK(jage::ecs::set_parent(world, e, parent));
    return e;
}

jage::ecs::Entity child_sprite(jage::ecs::World& world, jage::ecs::Entity parent, const jage::schema::Vec3& at, std::uint64_t sprite, std::int16_t order) {
    const jage::ecs::Entity e = spawn_sprite(world, at, sprite, 0, order);
    if (parent.valid()) JAGE_CHECK(jage::ecs::set_parent(world, e, parent));
    return e;
}

// Whether the renderer has its stencil target; without one the device must lack D32FloatS8, else a test would pass silently.
bool stencil_on(const rn::Renderer& renderer, jage::rhi::Device& device) {
    if (renderer.stencil_active()) return true;
    std::printf("    no stencil format on this device: masks draw nothing (manual 46)\n");
    JAGE_CHECK(!device.supports_format(jage::rhi::Format::D32FloatS8, jage::rhi::TextureUsage::DepthStencil));
    return false;
}

std::string hex_of(std::uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%x", v);
    return text;
}

std::string ids_of(const std::vector<std::string>& seq) {
    std::string out;
    for (const std::string& x : seq) out += x + " ";
    return out;
}

}  // namespace

// A disc mask of the range (Default 0, Default 2] shows a red sprite inside it and a blue one outside it at order 1; a sprite inside
// it at order 3 is past the range and hidden, a plain one draws. The frame matches this backend's sprite-masks reference.
JAGE_TEST(spritesgpu, a_sprite_mask_shows_inside_and_outside_within_its_range) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sprite masks")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    if (!stencil_on(renderer, *dev)) return;
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    std::string why;
    const bool matches = rn::sprite_mask_scene_matches(world, scene, img, settings.width, settings.height, why);
    if (!matches) std::printf("    %s\n", why.c_str());
    const auto runs = mask_runs(renderer);
    std::printf("    %u sprite draws, %u mask draws, %zu event runs\n", renderer.sprite_draws(), renderer.mask_draws(), runs.size());
    JAGE_CHECK(matches && renderer.mask_draws() == 2 && runs.size() == 2);
    if (runs.size() == 2) JAGE_CHECK(runs[0].first == 1 && runs[1].first == 2 && runs[0].second == std::vector<std::uint64_t>{scene.mask.id()} && runs[1].second == runs[0].second);
    // the mask's events stay out of the editor's id pass and keep their own stencil states
    for (const rn::Bucket& b : renderer.buckets()) if (b.sprite_stencil == 1 || b.sprite_stencil == 2) JAGE_CHECK(b.id_skip && b.stencil_state == rn::sprite_mask_stencil(b.sprite_stencil == 1 ? 0 : 2));
    const jage::rhi::Backend backend = dev->capabilities().backend;
    const std::string ref_file = std::string(JAGE_RENDERER_REFS) + "/" + rn::sprite_mask_reference_name(backend);
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(ref_file, img, ref, rn::owns_reference(backend))) {
        const std::size_t diff = jage::rhi::compare_reference(img, ref, 4u);
        if (diff != 0) { std::printf("    %zu bytes differ from %s\n", diff, ref_file.c_str()); jage::test::keep_actual(ref_file, img); }
        JAGE_CHECK(diff == 0);
    }
}

// A custom range whose front key is not above its back key emits no event and warns once per mask; equal keys are empty alike.
JAGE_TEST(sprites, an_inverted_range_emits_nothing) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "inverted mask range")) return;
    Jobs jobs;
    Diagnostics diagnostics;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    if (!stencil_on(renderer, *dev)) return;
    rn::SpriteMask* m = world.get<rn::SpriteMask>(scene.mask);
    m->back_order = 2;
    m->front_order = 0;
    const jage::ecs::Entity same = spawn_mask(world, {1.2f, 0, 0}, 1, true, 1, 1);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    // nothing pushed: the inside sprite is hidden everywhere, the outside one shows at the disc's centre
    const auto centre = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    const std::size_t warned = diagnostics.count("its custom range is empty or inverted");
    std::printf("    %u mask draws, %zu event runs, %zu warnings, centre %u %u %u (entities %llu and %llu)\n", renderer.mask_draws(), mask_runs(renderer).size(), warned, centre[0], centre[1], centre[2],
                static_cast<unsigned long long>(scene.mask.id()), static_cast<unsigned long long>(same.id()));
    JAGE_CHECK(renderer.mask_draws() == 0 && mask_runs(renderer).empty() && warned == 2);
    JAGE_CHECK(centre[2] > 230 && centre[0] < 30 && centre[1] < 30);
}

// Masks push and pop with depth test Always: a transparent that writes depth in front of the mask inside its range cannot make the
// pop fail, so the stencil after the range is what it was before it (read back by an outside-mask sprite after the range).
JAGE_TEST(spritesgpu, a_depth_writing_transparent_inside_a_range_leaks_nothing) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "mask depth")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    if (!stencil_on(renderer, *dev)) return;
    // JAGE/Water writes depth: a sheet facing the camera at order 1, in front of the mask
    rn::MaterialAsset water;
    water.shader = std::string(rn::kJageWater);
    water.water.kind = rn::WaterSurfaceKind::Lake;
    water.water.foam = 0.0f;
    water.water.normal_strength = 0.0f;
    water.water.render_queue = 3000;
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader no_texture = [](const std::string&, jage::assets::Image&) { return false; };
    const std::uint32_t water_material = rn::add_material_asset(renderer.materials(), renderer.textures(), "mask-depth/water", water, no_texture, issues);
    JAGE_CHECK(issues.empty() && renderer.materials().record(water_material) != nullptr && rn::unpack_render_state(renderer.materials().record(water_material)->render_state).depth_write);
    const std::uint32_t sheet = renderer.meshes().add_primitive("mask-depth/sheet", rn::make_plane(4.0f, 1));
    const jage::ecs::TypeId sheet_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity front = world.create(sheet_types);
    jage::scene::Transform* t = world.get<jage::scene::Transform>(front);
    t->position = {0, 0, 1};
    t->rotation = jage::schema::Quat{0.70710678f, 0, 0, 0.70710678f};
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(front);
    mr->mesh.id = 0x4D41534B44000001ull; mr->material.id = 0x4D41534B44000002ull; mr->order_in_layer = 1;
    mr->shadow_casting_mode = rn::ShadowCastingMode::Off;
    renderer.bind_mesh(mr->mesh.id, sheet);
    renderer.bind_material(mr->material.id, water_material);
    // after the range, in front of the sheet: a sprite visible only where the stencil is 0 again
    world.destroy(scene.past_range);
    const jage::ecs::Entity probe = spawn_sprite(world, {0, 0, 2}, rn::SpriteMaskScene::kGreen, 0, 3);
    world.get<jage::scene::Transform>(probe)->scale = {2, 2, 1};
    world.get<rn::SpriteRenderer>(probe)->mask_interaction = rn::SpriteMaskInteraction::VisibleOutsideMask;
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const std::vector<std::string> seq = transparent_sequence(renderer);
    const auto centre = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    std::printf("    order %s(sheet %llu, probe %llu); at the disc's centre after the range %u %u %u\n", ids_of(seq).c_str(), static_cast<unsigned long long>(front.id()), static_cast<unsigned long long>(probe.id()), centre[0], centre[1], centre[2]);
    // the sheet draws inside the range, between the push and the pop
    const auto at = [&](jage::ecs::Entity e) { return std::find(seq.begin(), seq.end(), std::to_string(e.id())) - seq.begin(); };
    const auto mask_at = [&](std::size_t nth) { std::size_t seen = 0; for (std::size_t i = 0; i < seq.size(); ++i) if (seq[i] == std::to_string(scene.mask.id()) && seen++ == nth) return static_cast<std::ptrdiff_t>(i); return std::ptrdiff_t{-1}; };
    JAGE_CHECK(mask_at(0) >= 0 && mask_at(0) < at(front) && at(front) < mask_at(1) && mask_at(1) < at(probe));
    JAGE_CHECK(centre[1] > 230 && centre[0] < 30 && centre[2] < 30);
}

// A stencil-8 material beside a mask is cut to 0xF0 with one Warning, so an outside-mask sprite still shows beside the disc; a
// material that keeps to 0xF0 is not cut: it writes 0x80, and a yellow quad reading Equal 0x80 on 0xF0 shows after the range.
JAGE_TEST(spritesgpu, a_stencil_material_and_masks_share_the_plane_without_collision) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "mask collision")) return;
    Jobs jobs;
    Diagnostics diagnostics;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    if (!stencil_on(renderer, *dev)) return;
    // an invisible quad over the whole view at order -10 that writes stencil 8 (Always, Replace, masks 255)
    const ClearQuad quad = clear_quad(renderer, "collision");
    renderer.materials().set_stencil(quad.material, rn::pack_stencil_state(rn::MaterialStencil{rn::StencilCompare::Always, 8, 255, 255, rn::StencilOp::Replace, rn::StencilOp::Keep, rn::StencilOp::Keep}), 8);
    const jage::ecs::TypeId glass_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity glass = world.create(glass_types);
    world.get<jage::scene::Transform>(glass)->position = {0, 0, -1};
    world.get<jage::scene::Transform>(glass)->scale = {10, 10, 1};
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(glass);
    mr->mesh.id = 0x4D41534B43000001ull; mr->material.id = 0x4D41534B43000002ull; mr->order_in_layer = -10;
    renderer.bind_mesh(mr->mesh.id, quad.mesh);
    renderer.bind_material(mr->material.id, quad.material);
    // the high bits' writer over the whole view at order -5 (Always, Replace 0x80 on 0xF0) and a yellow reader at order 5
    const ClearQuad high = clear_quad(renderer, "collision-high");
    const std::uint32_t high_state = rn::pack_stencil_state(rn::MaterialStencil{rn::StencilCompare::Always, 0x80, 0xF0, 0xF0, rn::StencilOp::Replace, rn::StencilOp::Keep, rn::StencilOp::Keep});
    renderer.materials().set_stencil(high.material, high_state, 0x80);
    rn::GpuMaterial yellow;
    yellow.flags = rn::kTransparent | rn::kUnlit;
    yellow.base_color[0] = 1; yellow.base_color[1] = 1; yellow.base_color[2] = 0; yellow.base_color[3] = 1;
    const std::uint32_t reader = renderer.materials().add("collision-high/reader", yellow, "Unlit", true, false);
    const std::uint32_t reader_state = rn::pack_stencil_state(rn::MaterialStencil{rn::StencilCompare::Equal, 0x80, 0xF0, 0, rn::StencilOp::Keep, rn::StencilOp::Keep, rn::StencilOp::Keep});
    renderer.materials().set_stencil(reader, reader_state, 0x80);
    const auto quad_at = [&](const jage::schema::Vec3& at, float scale, std::int16_t order, std::uint64_t mesh_id, std::uint64_t material_id, std::uint32_t material) {
        const jage::ecs::Entity e = world.create(glass_types);
        world.get<jage::scene::Transform>(e)->position = at;
        world.get<jage::scene::Transform>(e)->scale = {scale, scale, 1};
        rn::MeshRenderer* q = world.get<rn::MeshRenderer>(e);
        q->mesh.id = mesh_id; q->material.id = material_id; q->order_in_layer = order;
        renderer.bind_mesh(mesh_id, high.mesh);
        renderer.bind_material(material_id, material);
        return e;
    };
    (void)quad_at({0, 0, -0.9f}, 10, -5, 0x4D41534B43000003ull, 0x4D41534B43000004ull, high.material);
    const jage::schema::Vec3 read_at{-1.2f, 1.2f, 0.5f};
    (void)quad_at(read_at, 0.4f, 5, 0x4D41534B43000005ull, 0x4D41534B43000006ull, reader);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    std::string why;
    const bool matches = rn::sprite_mask_scene_matches(world, scene, img, settings.width, settings.height, why);
    std::uint32_t cut = 0, high_drawn = 0, reader_drawn = 0;
    for (const rn::Bucket& b : renderer.buckets()) {
        if (b.material == quad.material) cut = b.stencil_state;
        if (b.material == high.material) high_drawn = b.stencil_state;
        if (b.material == reader) reader_drawn = b.stencil_state;
    }
    const std::size_t warned = diagnostics.count("sprite masks own stencil bits 0x0F");
    const auto read = pixel_at(world, scene.camera, img, settings.width, settings.height, read_at);
    std::printf("    %s; the quad draws with stencil state %08x (cut %08x), %zu warnings; the 0xF0 pair draws %08x and %08x, the reader shows %u %u %u\n", matches ? "the scene's samples hold" : why.c_str(), cut,
                rn::stencil_outside_sprite_masks(renderer.materials().stencil_state(quad.material)), warned, high_drawn, reader_drawn, read[0], read[1], read[2]);
    JAGE_CHECK(matches && warned == 1);
    const rn::MaterialStencil cut_masks = rn::unpack_material_stencil(cut);
    JAGE_CHECK(cut != 0 && cut == rn::stencil_outside_sprite_masks(renderer.materials().stencil_state(quad.material)) && cut_masks.read_mask == 0xF0u && cut_masks.write_mask == 0xF0u);
    JAGE_CHECK(cut_masks.compare == rn::StencilCompare::Always && cut_masks.pass == rn::StencilOp::Replace);
    // the high-bit pair keeps its states and works beside the masks
    JAGE_CHECK(high_drawn == high_state && reader_drawn == reader_state);
    JAGE_CHECK(read[0] > 230 && read[1] > 230 && read[2] < 30);
}

// Of 16 open default-range masks in a group the sixteenth is dropped with both events and one Warning per frame, the rest push and
// pop as one draw each; an outside-mask sprite after the group shows the plane at 0 where only the dropped mask lies.
JAGE_TEST(sprites, a_sixteenth_open_mask_is_dropped_whole) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "mask count bound")) return;
    Jobs jobs;
    Diagnostics diagnostics;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    if (!stencil_on(renderer, *dev)) return;
    world.destroy(scene.mask);
    const jage::ecs::Entity group = spawn_group(world, 0);
    std::vector<std::uint64_t> masks;
    for (int i = 0; i < 16; ++i) {
        const jage::ecs::Entity e = spawn_mask(world, {-1.5f + 0.2f * static_cast<float>(i), 0, 0}, 0.5f, false, 0, 0);
        JAGE_CHECK(jage::ecs::set_parent(world, e, group));
        masks.push_back(e.id());
    }
    // the sixteenth's disc (x 1.5, radius 0.19) alone covers x 1.62; the probe draws after the group over the whole view
    const jage::ecs::Entity probe = spawn_sprite(world, {0, 0, 1}, rn::SpriteMaskScene::kGreen, 0, 5);
    world.get<jage::scene::Transform>(probe)->scale = {4, 4, 1};
    world.get<rn::SpriteRenderer>(probe)->mask_interaction = rn::SpriteMaskInteraction::VisibleOutsideMask;
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const auto runs = mask_runs(renderer);
    const std::size_t warned = diagnostics.count("more than 15 sprite masks open at once");
    const auto dropped_at = pixel_at(world, scene.camera, img, settings.width, settings.height, {1.62f, 0, 0});
    const auto kept_at = pixel_at(world, scene.camera, img, settings.width, settings.height, {-1.5f, 0, 0});
    std::printf("    16 masks: %u mask draws, %zu runs of %zu and %zu, %zu warnings over two frames; after the group %u %u %u where the dropped mask lies, %u %u %u at a kept one\n", renderer.mask_draws(), runs.size(),
                runs.empty() ? 0 : runs[0].second.size(), runs.size() < 2 ? 0 : runs[1].second.size(), warned, dropped_at[0], dropped_at[1], dropped_at[2], kept_at[0], kept_at[1], kept_at[2]);
    JAGE_CHECK(renderer.mask_draws() == 2 && runs.size() == 2 && warned == 2);
    JAGE_CHECK(dropped_at[1] > 230 && dropped_at[0] < 30 && dropped_at[2] < 30 && kept_at[1] > 230 && kept_at[0] < 30 && kept_at[2] < 30);
    if (runs.size() != 2) return;
    std::vector<std::uint64_t> pushed = runs[0].second, popped = runs[1].second;
    std::sort(pushed.begin(), pushed.end());
    std::sort(popped.begin(), popped.end());
    JAGE_CHECK(runs[0].first == 1 && runs[1].first == 2 && pushed.size() == 15 && pushed == popped);
    // the one left out is left out of both: at equal depth the masks push in entity order, so the last is the sixteenth
    std::sort(masks.begin(), masks.end());
    JAGE_CHECK(std::find(pushed.begin(), pushed.end(), masks.back()) == pushed.end());
}

// Fifty masks of one range push in one draw and pop in one draw; fifteen of them are open at once, the rest dropped by the bound.
JAGE_TEST(sprites, fifty_masks_of_one_range_draw_in_two_draws) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "fifty masks")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    if (!stencil_on(renderer, *dev)) return;
    for (int i = 0; i < 50; ++i) (void)spawn_mask(world, {-1.8f + 0.072f * static_cast<float>(i), 0.3f * static_cast<float>(i % 7) - 0.9f, 0.01f * static_cast<float>(i % 5)}, 0.5f, true, 0, 2);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const auto runs = mask_runs(renderer);
    std::printf("    51 masks of one range: %u mask draws, %zu runs, %u sprite draws\n", renderer.mask_draws(), runs.size(), renderer.sprite_draws());
    JAGE_CHECK(renderer.mask_draws() == 2 && runs.size() == 2);
    if (runs.size() == 2) JAGE_CHECK(runs[0].second.size() == 15 && runs[1].second.size() == 15);
}

// A sorting group sorts its subtree as one unit at its own key: its members (sprites, a transparent mesh, a particle draw and a nested
// group) draw together in their own order; a nested group with sort_at_root sorts in the root list instead.
JAGE_TEST(spritesgpu, a_sorting_group_sorts_its_subtree_as_one_unit) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "sorting groups")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    for (const jage::ecs::Entity e : {scene.red, scene.blue, scene.loose, scene.multiply}) world.destroy(e);
    // root: C (order 5) and the group G (order 1); G holds A (10), B (-5), H (order 0, holding D at 100), a mesh (50), a particle
    // draw's entity (20) and R (sort_at_root, order 7, holding E at -100)
    const jage::ecs::Entity c = child_sprite(world, {}, {0.3f, 0, 0}, rn::SpriteScene::kRed, 5);
    const jage::ecs::Entity g = spawn_group(world, 1);
    const jage::ecs::Entity a = child_sprite(world, g, {0, 0, 0}, rn::SpriteScene::kBlue, 10);
    const jage::ecs::Entity b = child_sprite(world, g, {-1.2f, 0.8f, 0}, rn::SpriteScene::kRed, -5);
    const jage::ecs::Entity h = spawn_group(world, 0, g);
    const jage::ecs::Entity d = child_sprite(world, h, {1.2f, 0.8f, 0}, scene.green, 100);
    const jage::ecs::Entity r = spawn_group(world, 7, g, true);
    const jage::ecs::Entity e = child_sprite(world, r, {-1.2f, -0.8f, 0}, scene.grey, -100);
    const ClearQuad quad = clear_quad(renderer, "groups");
    const jage::ecs::TypeId glass_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity glass = world.create(glass_types);
    world.get<jage::scene::Transform>(glass)->position = {1.2f, -0.8f, 0};
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(glass);
    mr->mesh.id = 0x47524F5550000001ull; mr->material.id = 0x47524F5550000002ull; mr->order_in_layer = 50;
    renderer.bind_mesh(mr->mesh.id, quad.mesh);
    renderer.bind_material(mr->material.id, quad.material);
    JAGE_CHECK(jage::ecs::set_parent(world, glass, g));
    const jage::ecs::TypeId node[] = {jage::ecs::type_id<jage::scene::Transform>()};
    const jage::ecs::Entity emitter = world.create(node);
    JAGE_CHECK(jage::ecs::set_parent(world, emitter, g));
    FixedDraws particles;
    rn::ProceduralDraw pd{quad.mesh, quad.material, 0, {-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}, 0, 1, emitter.id(), false};
    pd.order_in_layer = 20;
    particles.draws.push_back(pd);
    renderer.add_procedural_source(&particles);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const std::vector<std::string> seq = transparent_sequence(renderer);
    const auto id = [](jage::ecs::Entity x) { return std::to_string(x.id()); };
    std::printf("    order %s(A %s, B %s, C %s, D %s, E %s, mesh %s)\n", ids_of(seq).c_str(), id(a).c_str(), id(b).c_str(), id(c).c_str(), id(d).c_str(), id(e).c_str(), id(glass).c_str());
    const std::vector<std::string> want{id(b), id(d), id(a), "p0", id(glass), id(c), id(e)};
    JAGE_CHECK(seq == want);
    // C after A: the red sprite at order 5 covers the blue one at order 10 where they overlap
    const auto over = pixel_at(world, scene.camera, img, settings.width, settings.height, {0.15f, 0, 0});
    std::printf("    where A and C overlap %u %u %u\n", over[0], over[1], over[2]);
    JAGE_CHECK(over[0] > 230 && over[1] < 30 && over[2] < 30);
    JAGE_CHECK(renderer.extractor().sorting_groups.size() == 3 && renderer.extractor().sorting_group_of(e.id()) != renderer.extractor().sorting_group_of(a.id()));
    renderer.remove_procedural_source(&particles);
}

// A plain node moved from one group to another takes its sprite along: the next frame sorts the sprite in the new group.
JAGE_TEST(sprites, a_node_moved_between_groups_changes_membership) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "group membership")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    for (const jage::ecs::Entity e : {scene.red, scene.blue, scene.loose, scene.multiply}) world.destroy(e);
    const jage::ecs::Entity first = spawn_group(world, 0), second = spawn_group(world, 10);
    const jage::ecs::Entity middle = child_sprite(world, {}, {0.5f, 0, 0}, rn::SpriteScene::kRed, 5);
    const jage::ecs::TypeId node_types[] = {jage::ecs::type_id<jage::scene::Transform>()};
    const jage::ecs::Entity node = world.create(node_types);
    JAGE_CHECK(jage::ecs::set_parent(world, node, first));
    const jage::ecs::Entity moved = child_sprite(world, node, {0, 0, 0}, rn::SpriteScene::kBlue, 0);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const std::vector<std::string> before = transparent_sequence(renderer);
    const std::uint32_t group_before = renderer.extractor().sorting_group_of(moved.id());
    JAGE_CHECK(jage::ecs::set_parent(world, node, second));
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::vector<std::string> after = transparent_sequence(renderer);
    const std::uint32_t group_after = renderer.extractor().sorting_group_of(moved.id());
    std::printf("    before %s, after %s (moved %llu, middle %llu); group %u then %u\n", ids_of(before).c_str(), ids_of(after).c_str(), static_cast<unsigned long long>(moved.id()), static_cast<unsigned long long>(middle.id()), group_before, group_after);
    const std::string m = std::to_string(moved.id()), x = std::to_string(middle.id());
    JAGE_CHECK((before == std::vector<std::string>{m, x}) && (after == std::vector<std::string>{x, m}));
    JAGE_CHECK(group_before != 0 && group_after != 0 && group_before != group_after);
    JAGE_CHECK(renderer.extractor().sorting_groups[group_after - 1].entity == second.id());
}

// A hundred groups of five sprites of one atlas draw in one draw: runs merge across group boundaries.
JAGE_TEST(sprites, one_hundred_groups_of_one_atlas_draw_in_one_draw) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "a hundred groups")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    for (const jage::ecs::Entity e : {scene.red, scene.blue, scene.loose, scene.multiply}) world.destroy(e);
    for (int i = 0; i < 100; ++i) {
        const jage::ecs::Entity g = spawn_group(world, static_cast<std::int16_t>(i % 3));
        world.get<jage::scene::Transform>(g)->position = {static_cast<float>(i % 10) * 0.4f - 1.8f, static_cast<float>(i / 10) * 0.4f - 1.8f, 0};
        for (int part = 0; part < 5; ++part) (void)child_sprite(world, g, {0.05f * static_cast<float>(part), 0, 0}, part % 2 == 0 ? rn::SpriteScene::kRed : rn::SpriteScene::kBlue, static_cast<std::int16_t>(part));
    }
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    std::printf("    100 groups of 5: %u sprites, %u sprite draws, %zu groups\n", renderer.stats().sprites, renderer.sprite_draws(), renderer.extractor().sorting_groups.size());
    JAGE_CHECK(renderer.stats().sprites == 500 && renderer.sprite_draws() == 1 && renderer.extractor().sorting_groups.size() == 100);
}

// A project whose scene holds a SpriteMask, or a sprite with a mask interaction, turns stencil on; one without keeps it off.
JAGE_TEST(rendersettings, a_scene_with_a_sprite_mask_turns_stencil_on) {
    const jage::test::TempDir root_tmp("renderer-mask-stencil", false);
    const std::string root = root_tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Masks", error));
    JAGE_CHECK(!rn::project_uses_stencil(root));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
    jage::scene::Entity& sprite = doc.create("Inside", {});
    sprite.components["SpriteRenderer"] = jage::core::json::Value(jage::core::json::Object{{"mask_interaction", jage::core::json::Value(std::string("VisibleInsideMask"))}});
    JAGE_CHECK(rn::document_uses_sprite_masks(doc));
    JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    const bool interaction = rn::project_uses_stencil(root);
    sprite.components["SpriteRenderer"] = jage::core::json::Value(jage::core::json::Object{});
    JAGE_CHECK(!rn::document_uses_sprite_masks(doc));
    JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    const bool none = rn::project_uses_stencil(root);
    jage::scene::Entity& mask = doc.create("Mask", {});
    mask.components["SpriteMask"] = jage::core::json::Value(jage::core::json::Object{});
    JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    const bool masked = rn::project_uses_stencil(root);
    std::printf("    interaction %d, none %d, a SpriteMask %d\n", interaction ? 1 : 0, none ? 1 : 0, masked ? 1 : 0);
    JAGE_CHECK(interaction && !none && masked && rn::document_uses_sprite_masks(doc));
    // a build that leaves the scene out ships no mask; its answers are kept, so the players it starts read no file
    rn::forget_project_stencil_scans();
    (void)p::remove_file(p::join(root, "cache/stencil-scan.json"));
    JAGE_CHECK(!rn::project_uses_stencil(root, nullptr, jage::scene::LeftOutFiles{{"scenes/main/"}}) && rn::project_uses_stencil(root, nullptr, jage::scene::LeftOutFiles{{"scenes/mai/"}}));
    rn::forget_project_stencil_scans();
    const std::uint64_t kept = rn::project_stencil_reads();
    JAGE_CHECK(!rn::project_uses_stencil(root, nullptr, jage::scene::LeftOutFiles{{"scenes/main/"}}) && rn::project_uses_stencil(root) && rn::project_stencil_reads() == kept);
    JAGE_CHECK(p::exists(p::join(root, "cache/stencil-scan.json")));
}

// Bug: a census player read 100,000 scene files one after the other without a step, and its build ended it as standing still.
JAGE_TEST(rendersettings, a_scan_of_many_slow_files_tells_its_steps_and_reads_them_beside_each_other) {
    const jage::test::TempDir tmp("renderer-slow-scan", false);
    const std::string root = tmp.child("project"), mount = tmp.child("slow");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Many", error));
    JAGE_CHECK(p::create_directories(p::join(root, "prefabs/parts")));
    for (int i = 0; i < 150; ++i)
        JAGE_CHECK(p::write_text(p::join(root, "prefabs/parts/part-" + std::to_string(i) + ".json"), i == 149 ? "{\"components\":{\"Water\":{},\"SpriteMask\":{}}}\n" : "{\"components\":{}}\n"));
    for (const char* workers : {"", "4"}) {
        // two scans of 3 s and more on one thread, watched by a limit of 1.5 s
        const std::vector<std::string> given{"slow-scans", root, mount, workers};
        const std::vector<std::string_view> args(given.begin(), workers[0] == '\0' ? given.end() - 1 : given.end());
        const p::ProcessWatch watch{tmp.child("steps.txt"), 1500, {}};
        p::ProcessResult r;
        JAGE_CHECK(p::run_watched(p::ProgramClass::Engine, p::executable_path(), args, watch, r));
        std::printf("    %s workers: %lld ms, longest step \"%s\" %lld ms, %s", workers[0] == '\0' ? "no" : workers, static_cast<long long>(r.ran_ms), r.longest_step.c_str(), static_cast<long long>(r.longest_step_ms), r.stdout_text.c_str());
        JAGE_CHECK(!r.stalled && r.exit_code == 0 && r.stdout_text.starts_with("stencil 1 water 1 "));
        JAGE_CHECK((r.stdout_text.find(" at once 1\n") != std::string::npos) == (workers[0] == '\0'));
    }
}

// A second ask of an unchanged project reads no file again; a scene saved since is read again and answers for its new content.
JAGE_TEST(rendersettings, the_stencil_scan_reads_the_files_once_per_content) {
    const jage::test::TempDir root_tmp("renderer-stencil-key", false);
    const std::string root = root_tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Keyed", error));
    const std::uint64_t before = rn::project_stencil_scans();
    JAGE_CHECK(!rn::project_uses_stencil(root) && !rn::project_uses_stencil(root));
    const std::uint64_t once = rn::project_stencil_scans();
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
    doc.create("Mask", {}).components["SpriteMask"] = jage::core::json::Value(jage::core::json::Object{});
    JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    const bool masked = rn::project_uses_stencil(root);
    const bool again = rn::project_uses_stencil(root);
    std::printf("    scans: %llu for two asks, %llu after the save and two more\n", static_cast<unsigned long long>(once - before), static_cast<unsigned long long>(rn::project_stencil_scans() - once));
    JAGE_CHECK(once - before == 1 && rn::project_stencil_scans() - once == 1 && masked && again);
}

// The answers per file outlive the process in the project's cache: a new process reads no file, a changed scene alone is read again.
JAGE_TEST(rendersettings, the_stencil_answers_outlive_the_process_and_only_a_changed_file_is_read) {
    const jage::test::TempDir root_tmp("renderer-stencil-cache", false);
    const std::string root = root_tmp.child("project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Cached", error));
    jage::scene::Document other;
    other.create("Plain", {});
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(other.save(p::join(root, "scenes/other"), issues));
    const std::uint64_t first = rn::project_stencil_reads();
    JAGE_CHECK(!rn::project_uses_stencil(root));
    const std::uint64_t scanned = rn::project_stencil_reads() - first;
    rn::forget_project_stencil_scans();
    const std::uint64_t before = rn::project_stencil_reads();
    JAGE_CHECK(!rn::project_uses_stencil(root));
    const std::uint64_t restarted = rn::project_stencil_reads() - before;
    jage::scene::Document doc;
    JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
    doc.create("Mask", {}).components["SpriteMask"] = jage::core::json::Value(jage::core::json::Object{});
    JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    rn::forget_project_stencil_scans();
    const std::uint64_t edited = rn::project_stencil_reads();
    const bool masked = rn::project_uses_stencil(root);
    std::printf("    files read: %llu by the first scan, %llu by a new process, %llu after a mask was added to one scene (stencil %d)\n", static_cast<unsigned long long>(scanned), static_cast<unsigned long long>(restarted),
                static_cast<unsigned long long>(rn::project_stencil_reads() - edited), masked ? 1 : 0);
    // the new object's file and the scene file that lists it; the other scene's files keep their answers
    JAGE_CHECK(scanned >= 3 && restarted == 0 && rn::project_stencil_reads() - edited == 2 && masked);
}

// The project's files read side by side give what one thread gives: the answers, their file's text and the number of reads, and the census's list of components.
JAGE_TEST(rendersettings, the_scans_of_a_project_answer_the_same_on_one_and_on_eight_threads) {
    const jage::test::TempDir root_tmp("renderer-stencil-side-by-side", false);
    const std::string root = root_tmp.child("project"), answers = p::join(root, "cache/stencil-scan.json");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Wide", error));
    constexpr std::array<const char*, 5> kHeld{"Water", "Decal", "Camera", "Sprite", "ReflectionProbe"};
    for (int i = 0; i < 300; ++i) {
        jage::scene::Document scene;
        jage::scene::Entity& object = scene.create("Object", {});
        if (i % 60 == 37) object.components[kHeld[static_cast<std::size_t>(i / 60)]] = jage::core::json::Value(jage::core::json::Object{});
        if (i == 237) object.components["SpriteMask"] = jage::core::json::Value(jage::core::json::Object{});
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(scene.save(p::join(root, "scenes/wide_" + std::to_string(i)), issues));
    }
    struct Scan {
        bool uses = false;
        std::uint64_t reads = 0;
        std::string file, unknown;
        std::set<std::string, std::less<>> components;
        bool known = false, sky = false, post = false;
        std::uint32_t msaa = 0;
        bool operator==(const Scan&) const = default;
    };
    const auto scan = [&](unsigned threads) {
        jage::jobs::start(threads);
        rn::forget_project_stencil_scans();
        if (p::exists(answers)) JAGE_CHECK(p::remove_file(answers));
        Scan s;
        const std::uint64_t before = rn::project_stencil_reads();
        s.uses = rn::project_uses_stencil(root);
        s.reads = rn::project_stencil_reads() - before;
        JAGE_CHECK(p::read_text(answers, s.file));
        jage::scene::Project project;
        JAGE_CHECK(project.open(root, error));
        rn::ShaderCensus census;
        rn::scan_census_content(project, census);
        jage::jobs::stop();
        s.unknown = census.content_unknown;
        s.components = census.content_components;
        s.known = census.content_known;
        s.sky = census.camera_sky;
        s.post = census.camera_post;
        s.msaa = census.camera_msaa;
        return s;
    };
    JAGE_CHECK(!jage::jobs::started());
    const Scan one = scan(1), eight = scan(8);
    std::printf("    one thread: %llu files read, stencil %d, %zu components; eight: %llu, %d, %zu\n", static_cast<unsigned long long>(one.reads), one.uses ? 1 : 0, one.components.size(),
                static_cast<unsigned long long>(eight.reads), eight.uses ? 1 : 0, eight.components.size());
    JAGE_CHECK(one.reads > 300 && one.uses && one.known && one.components.contains("Water") && one.components.contains("Camera") && eight == one);
    // of two files that do not parse the reason names the same one
    for (const char* broken : {"scenes/wide_70", "scenes/wide_250"}) JAGE_CHECK(p::write_text(p::join(root, std::string(broken) + "/broken.json"), "{"));
    const Scan first = scan(1), again = scan(8);
    std::printf("    %s\n", first.unknown.c_str());
    JAGE_CHECK(!first.known && !first.unknown.empty() && again == first);
}

// Bug: in a pool of one thread nobody ran the scan's jobs: the ask never had an answer, and a project with masks drew none.
JAGE_TEST(rendersettings, a_scan_answers_in_a_pool_of_one_thread_and_of_two) {
    const jage::test::TempDir tmp("renderer-scan-lanes", false);
    JAGE_CHECK(!jage::jobs::started());
    for (const unsigned threads : {1u, 2u}) {
        jage::jobs::start(threads);
        for (const bool masks : {true, false}) {
            const std::string root = tmp.child(std::to_string(threads) + (masks ? "-masks" : "-none"));
            const std::string text = masks ? R"({"components": {"SpriteMask": {}}})" : "{}";
            JAGE_CHECK(p::create_directories(p::join(root, "prefabs")) && p::write_text(p::join(root, "prefabs/part.json"), text + "\n"));
            std::optional<bool> answer;
            int asks = 0;
            for (; !answer && asks < 5000; ++asks) {
                answer = rn::project_uses_stencil_async(root);
                if (!answer) p::sleep_ns(1'000'000);
            }
            std::printf("    %u threads, %s: %s after %d asks\n", threads, masks ? "a mask" : "no mask", !answer ? "no answer" : *answer ? "stencil" : "none", asks);
            JAGE_CHECK(answer == std::optional<bool>(masks) && (threads > 1 || asks == 1));
        }
        jage::jobs::stop();
    }
}

// Bug: a scan that ended while its player closed wrote its answers afterwards, into a project folder that was gone by then.
JAGE_TEST(rendersettings, a_stopped_scan_writes_nothing_below_the_project_any_more) {
    const jage::test::TempDir tmp("renderer-stopped-scan", false);
    constexpr int kScans = 300, kWhole = 10;
    std::vector<std::string> answers;
    std::vector<bool> written;
    JAGE_CHECK(!jage::jobs::started());
    jage::jobs::start(4);
    std::int64_t whole = 1'000'000'000;  // what a scan takes that nobody stops
    for (int i = 0; i < kWhole + kScans; ++i) {
        const std::string root = tmp.child("project-" + std::to_string(i));
        JAGE_CHECK(p::create_directories(p::join(root, "prefabs")) && p::write_text(p::join(root, "prefabs/part.json"), "{}\n"));
        const std::int64_t began = p::monotonic_ns();
        (void)rn::project_uses_stencil_async(root);
        if (i < kWhole) {
            while (!rn::project_uses_stencil_async(root)) {}
            whole = std::min(whole, p::monotonic_ns() - began);
            continue;
        }
        while (p::monotonic_ns() - began < 2 * whole * (i - kWhole) / kScans) {}  // stopped at every place of a scan and of its write
        rn::stop_stencil_scans();
        answers.push_back(p::join(root, "cache/stencil-scan.json"));
        written.push_back(p::exists(answers.back()));
    }
    jage::jobs::stop();
    int late = 0;
    for (std::size_t i = 0; i < answers.size(); ++i) late += p::exists(answers[i]) && !written[i] ? 1 : 0;
    std::printf("    %d scans of %lld us: %d wrote before their stop, %d after it\n", kScans, static_cast<long long>(whole / 1000), static_cast<int>(std::ranges::count(written, true)), late);
    JAGE_CHECK(late == 0);
}

// Under Y-sort a group and a loose sprite keep their order when the camera and both stand 2000 units up: the render origin moves to
// 2048 and the group's position moves with it as the sprites' do.
JAGE_TEST(sprites, a_sorting_group_keeps_its_order_past_the_render_origin) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "groups past the render origin")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    for (const jage::ecs::Entity e : {scene.red, scene.blue, scene.loose, scene.multiply}) world.destroy(e);
    rn::SpriteSettings y_sort = renderer.sprite_settings();
    y_sort.transparency_sort = rn::TransparencySort::CustomAxis;
    y_sort.transparency_sort_axis = {0, 1, 0};
    renderer.set_sprite_settings(y_sort);
    const jage::ecs::Entity group = spawn_group(world, 0);
    world.get<jage::scene::Transform>(group)->position = {0, 0.2f, 0};
    const jage::ecs::Entity member = child_sprite(world, group, {0, 0, 0}, rn::SpriteScene::kBlue, 0);
    const jage::ecs::Entity loose = child_sprite(world, {}, {0.3f, 0.5f, 0}, rn::SpriteScene::kRed, 0);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const std::vector<std::string> near = transparent_sequence(renderer);
    world.advance_tick();
    for (const jage::ecs::Entity e : {scene.camera, group, loose}) world.get<jage::scene::Transform>(e)->position.y += 2000;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::vector<std::string> far = transparent_sequence(renderer);
    std::printf("    at y 0 %s, at y 2000 %s (loose %llu, member %llu), render origin y %.0f\n", ids_of(near).c_str(), ids_of(far).c_str(), static_cast<unsigned long long>(loose.id()), static_cast<unsigned long long>(member.id()),
                static_cast<double>(renderer.render_origin().y));
    JAGE_CHECK(renderer.render_origin().y == 2048);
    JAGE_CHECK((near == std::vector<std::string>{std::to_string(loose.id()), std::to_string(member.id())}) && far == near);
}

// A mask whose pop pipeline is not ready (here refused, as one still in the making on the worker is not ready) draws neither event:
// nothing is pushed, so the inside-mask sprite past the range stays hidden at the disc's centre and the outside one shows there.
JAGE_TEST(spritesgpu, a_mask_whose_pop_is_not_ready_draws_neither_event) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "mask pipelines")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    if (!stencil_on(renderer, *dev)) return;
    const std::string push = "stencil " + hex_of(rn::sprite_mask_stencil(0)), pop = "stencil " + hex_of(rn::sprite_mask_stencil(2));
    JAGE_CHECK(push.find(pop) == std::string::npos && pop.find(push) == std::string::npos);
    renderer.refuse_pipelines(pop);
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const auto centre = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    const auto beside = pixel_at(world, scene.camera, img, settings.width, settings.height, {1.2f, 0, 0});
    std::size_t refused = 0;
    for (const std::string& f : renderer.failed_pipelines()) refused += f.find(pop) != std::string::npos ? 1u : 0u;
    std::printf("    %zu pop pipelines refused; at the disc's centre %u %u %u, beside it %u %u %u\n", refused, centre[0], centre[1], centre[2], beside[0], beside[1], beside[2]);
    JAGE_CHECK(refused >= 1);
    JAGE_CHECK(centre[2] > 230 && centre[0] < 30 && centre[1] < 30 && beside[2] > 230 && beside[0] < 30 && beside[1] < 30);
}

// A mask's push and pop and the sprites it cuts keep their form together while the worker makes the one other targets ask, one job a frame.
JAGE_TEST(spritesgpu, a_mask_cuts_the_same_picture_while_the_frames_targets_change) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "mask forms")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    if (!stencil_on(renderer, *dev)) return;
    rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    settings.msaa = 4;
    std::vector<std::uint8_t> before, img;
    for (int k = 0; k < 2; ++k) JAGE_CHECK(renderer.render_to_image(world, settings, before, error));
    const bool hdr = renderer.scene_hdr_active(settings), independent = dev->capabilities().independent_blend;
    const bool change = hdr && independent;
    const rn::RenderStats& st = renderer.stats();
    JAGE_CHECK(!st.motion_depth && rn::sprite_mask_scene_matches(world, scene, before, settings.width, settings.height, error));
    if (renderer.buckets().empty()) { JAGE_CHECK(!renderer.buckets().empty()); return; }
    const auto colour = renderer.buckets().front().form;
    renderer.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    settings.forward_targets = rn::ForwardTargets::Depth;
    int frames = 0, kept = 0, changed = 0;
    for (bool more = true; more; more = renderer.step_threaded_pipelines(), ++frames) {
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().dropped_loads == 0);
        JAGE_CHECK(renderer.mask_draws() == 2);
        kept += st.kept_forms > 0 ? 1 : 0;
        changed += img == before ? 0 : 1;
    }
    std::printf("    HDR %d, independent blend %d, depth %d, split %d: %d frames, %d with kept forms, %d with another picture\n",
                st.scene_hdr, independent, st.motion_depth, st.forward_split, frames, kept, changed);
    JAGE_CHECK(st.scene_hdr == hdr && st.motion_depth == hdr && !st.velocity && st.forward_split == (hdr && !independent));
    JAGE_CHECK(change ? kept > 0 : (frames == 1 && kept == 0));
    JAGE_CHECK(st.kept_forms == 0 && changed == 0 && dev->gpu_errors() == 0u);
    for (const rn::Bucket& b : renderer.buckets()) JAGE_CHECK((b.form != colour) == change);
    renderer.set_threaded_pipelines(false);
}

// A camera that draws a mask interaction but no mask still cuts a material's stencil to 0xF0: a material that writes stencil 8 over
// the view leaves the masks' bits at 0, so the outside-mask sprite shows everywhere and the inside-mask one nowhere; one Warning.
JAGE_TEST(spritesgpu, a_stencil_material_is_cut_beside_mask_interactions_without_a_mask) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "mask interactions without a mask")) return;
    Jobs jobs;
    Diagnostics diagnostics;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    if (!stencil_on(renderer, *dev)) return;
    world.destroy(scene.mask);
    world.destroy(scene.past_range);
    const ClearQuad quad = clear_quad(renderer, "interaction-cut");
    renderer.materials().set_stencil(quad.material, rn::pack_stencil_state(rn::MaterialStencil{rn::StencilCompare::Always, 8, 255, 255, rn::StencilOp::Replace, rn::StencilOp::Keep, rn::StencilOp::Keep}), 8);
    const jage::ecs::TypeId glass_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity glass = world.create(glass_types);
    world.get<jage::scene::Transform>(glass)->position = {0, 0, -1};
    world.get<jage::scene::Transform>(glass)->scale = {10, 10, 1};
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(glass);
    mr->mesh.id = 0x4D41534B49000001ull; mr->material.id = 0x4D41534B49000002ull; mr->order_in_layer = -10;
    renderer.bind_mesh(mr->mesh.id, quad.mesh);
    renderer.bind_material(mr->material.id, quad.material);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const auto centre = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    const auto beside = pixel_at(world, scene.camera, img, settings.width, settings.height, {1.2f, 0, 0});
    std::uint32_t drawn = 0;
    for (const rn::Bucket& b : renderer.buckets()) if (b.material == quad.material) drawn = b.stencil_state;
    const std::size_t warned = diagnostics.count("sprite masks own stencil bits 0x0F");
    std::printf("    %u mask draws; the material draws with %08x, %zu warnings; at the centre %u %u %u, beside it %u %u %u\n", renderer.mask_draws(), drawn, warned, centre[0], centre[1], centre[2], beside[0], beside[1], beside[2]);
    JAGE_CHECK(renderer.mask_draws() == 0 && warned == 1 && drawn == rn::stencil_outside_sprite_masks(renderer.materials().stencil_state(quad.material)));
    JAGE_CHECK(centre[2] > 230 && centre[0] < 30 && centre[1] < 30 && beside[2] > 230 && beside[0] < 30 && beside[1] < 30);
}

// A node moved between groups rebuilds only the chunk of the sprite whose group changed: a loose sprite's chunk and a group member
// of another archetype keep their extract.
JAGE_TEST(sprites, a_membership_change_rebuilds_only_its_chunks) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "group membership chunks")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteScene scene;
    JAGE_CHECK(rn::build_sprite_scene(renderer, world, scene, error));
    for (const jage::ecs::Entity e : {scene.red, scene.blue, scene.loose, scene.multiply}) world.destroy(e);
    const jage::ecs::Entity first = spawn_group(world, 0), second = spawn_group(world, 10);
    (void)child_sprite(world, {}, {0.5f, 0, 0}, rn::SpriteScene::kRed, 5);
    // a member of the first group with a RendererUserValue: an archetype of its own
    const jage::ecs::TypeId valued[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::SpriteRenderer>(), jage::ecs::type_id<rn::RendererUserValue>()};
    const jage::ecs::Entity kept = world.create(valued);
    world.get<rn::SpriteRenderer>(kept)->sprite.id = rn::SpriteScene::kBlue;
    JAGE_CHECK(jage::ecs::set_parent(world, kept, first));
    const jage::ecs::TypeId node_types[] = {jage::ecs::type_id<jage::scene::Transform>()};
    const jage::ecs::Entity node = world.create(node_types);
    JAGE_CHECK(jage::ecs::set_parent(world, node, first));
    const jage::ecs::Entity moved = child_sprite(world, node, {0, 0, 0}, rn::SpriteScene::kBlue, 0);
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const auto rebuilt_chunks = [&] { return static_cast<std::uint32_t>(std::count_if(renderer.extractor().spans.begin(), renderer.extractor().spans.end(), [](const rn::Extractor::Span& sp) { return sp.rebuilt; })); };
    const std::uint32_t still = rebuilt_chunks(), chunks = static_cast<std::uint32_t>(renderer.extractor().spans.size());
    JAGE_CHECK(jage::ecs::set_parent(world, node, second));
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::uint32_t rebuilt = rebuilt_chunks();
    std::printf("    %u renderer chunks: %u rebuilt in a still frame, %u after the move\n", chunks, still, rebuilt);
    JAGE_CHECK(chunks >= 3 && still == 0 && rebuilt == 1);
    JAGE_CHECK(renderer.extractor().sorting_group_of(moved.id()) != 0 && renderer.extractor().sorting_groups[renderer.extractor().sorting_group_of(moved.id()) - 1].entity == second.id());
    JAGE_CHECK(renderer.extractor().sorting_groups[renderer.extractor().sorting_group_of(kept.id()) - 1].entity == first.id());
}

// Without a stencil target masks draw nothing and every sprite draws as if it had no mask interaction: the inside-mask sprite shows
// beside the disc, the one past the range at its centre; one Warning over two frames.
JAGE_TEST(spritesgpu, without_a_stencil_target_masks_draw_nothing) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "masks without a stencil target")) return;
    Jobs jobs;
    Diagnostics diagnostics;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    renderer.configure_stencil(false);
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    JAGE_CHECK(!renderer.stencil_active() && renderer.scene_depth_format() == jage::rhi::Format::D32Float);
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const auto centre = pixel_at(world, scene.camera, img, settings.width, settings.height, {0, 0, 0});
    const auto beside = pixel_at(world, scene.camera, img, settings.width, settings.height, {1.2f, 0, 0});
    std::uint32_t stencilled = 0;
    for (const rn::Bucket& b : renderer.buckets()) stencilled += b.stencil_state != 0 || b.sprite_stencil != 0 ? 1u : 0u;
    const std::size_t warned = diagnostics.count("sprite masks need a stencil target");
    std::printf("    %u mask draws, %u stencilled draws, %zu warnings over two frames; at the centre %u %u %u, beside it %u %u %u\n", renderer.mask_draws(), stencilled, warned, centre[0], centre[1], centre[2], beside[0], beside[1], beside[2]);
    JAGE_CHECK(renderer.mask_draws() == 0 && mask_runs(renderer).empty() && stencilled == 0 && warned == 1);
    JAGE_CHECK(centre[1] > 230 && centre[0] < 30 && centre[2] < 30 && beside[0] > 230 && beside[1] < 30 && beside[2] < 30);
}

// A SpriteMask on an entity that draws a SpriteRenderer or a MeshRenderer masks nothing: one Warning per entity over two frames.
JAGE_TEST(sprites, a_sprite_mask_beside_a_renderer_warns_once) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("sprite-tests", true);
    if (!jage::test::require_graphics_device(dev, "a mask beside a renderer")) return;
    Jobs jobs;
    Diagnostics diagnostics;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::SpriteMaskScene scene;
    JAGE_CHECK(rn::build_sprite_mask_scene(renderer, world, scene, error));
    const jage::ecs::TypeId sprite_and_mask[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::SpriteRenderer>(), jage::ecs::type_id<rn::SpriteMask>()};
    const jage::ecs::Entity a = world.create(sprite_and_mask);
    world.get<rn::SpriteRenderer>(a)->sprite.id = rn::SpriteMaskScene::kGreen;
    world.get<rn::SpriteMask>(a)->sprite.id = rn::SpriteMaskScene::kDisc;
    const jage::ecs::TypeId mesh_and_mask[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::SpriteMask>()};
    const jage::ecs::Entity b = world.create(mesh_and_mask);
    world.get<rn::SpriteMask>(b)->sprite.id = rn::SpriteMaskScene::kDisc;
    world.advance_tick();
    const rn::RenderSettings settings = rn::sprite_mask_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const std::size_t warned = diagnostics.count("a SpriteMask beside a renderer masks nothing");
    const std::size_t named = diagnostics.count("entity " + std::to_string(a.id()) + ": a SpriteMask beside") + diagnostics.count("entity " + std::to_string(b.id()) + ": a SpriteMask beside");
    std::printf("    %zu warnings over two frames, %zu naming the two entities\n", warned, named);
    JAGE_CHECK(warned == 2 && named == 2);
}

JAGE_TEST(spritesgpu, lit_sheet_with_three_kinds_mirrored_normals_and_a_moving_shutter) {
    auto dev = jage::test::try_create_native_device("sprite-lighting", true);
    if (!jage::test::require_graphics_device(dev, "sprite lights")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    jage::ecs::World w;
    rn::SpriteScene scene;
    if (!rn::build_sprite_scene(renderer, w, scene, error)) { JAGE_CHECK(false); return; }
    for (auto e : {scene.red, scene.loose, scene.blue}) w.destroy(e);
    using Transform = jage::scene::Transform;
    auto& plane = *w.get<Transform>(scene.multiply);
    plane.position = {};
    plane.scale = {4, 4, 1};
    std::vector<std::uint8_t> normals;
    for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
        const auto nx = static_cast<std::uint8_t>(x < 4 ? 72 : 202);
        normals.insert(normals.end(), {nx, 128, 233, 255});
    }
    rn::GpuMaterial mat;
    mat.flags = rn::kTransparent | rn::kUnlit | rn::kDoubleSided;
    mat.render_state = rn::make_render_state(rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Alpha, false, rn::RenderFace::Both));
    mat.bump_map = renderer.textures().add_rgba8("sprite-tests/normals", 8, 8, normals, false);
    JAGE_CHECK(mat.bump_map != 0);
    const auto slot = renderer.materials().add("sprite-tests/lit", mat, rn::kSpriteShader, true, true);
    renderer.bind_material(987654, slot);
    w.get<rn::SpriteRenderer>(scene.multiply)->material.id = 987654;
    auto settings = rn::sprite_scene_settings();
    settings.width = settings.height = 128;
    const auto light = [&](rn::LightKind kind, jage::schema::Vec3 pos, jage::schema::Color color) {
        auto e = w.create<Transform, rn::Light2D>();
        w.get<Transform>(e)->position = pos;
        auto& l = *w.get<rn::Light2D>(e);
        l.kind = kind;
        l.color = color;
        l.range = 4;
        l.height = 1.5f;
        l.intensity = 2;
        l.softness = 0.35f;
        return e;
    };
    const auto point = light(rn::LightKind::Point, {-1, 1, 0}, {1, 0, 0, 1});
    const auto spot = light(rn::LightKind::Spot, {1, 1.5f, 0}, {0, 1, 0, 1});
    const auto sun = light(rn::LightKind::Directional, {}, {0, 0, 1, 1});
    w.get<rn::Light2D>(sun)->direction = {1, 0};
    const auto edge = w.create<Transform, rn::Occluder2D>();
    w.get<Transform>(edge)->position = {-0.75f, 0.25f, 0};
    const auto draw = [&](std::vector<std::uint8_t>& out) {
        w.advance_tick();
        if (renderer.render_to_image(w, settings, out, error)) return true;
        std::printf("    %s\n", error.c_str());
        return false;
    };
    std::vector<std::uint8_t> image, alt;
    if (!draw(image)) { JAGE_CHECK(false); return; }
    const auto channel = [](const auto& pixels, int x, int y, int c) {
        return static_cast<int>(pixels[static_cast<std::size_t>((y * 128 + x) * 4 + c)]);
    };
    const auto delta = [&](const auto& pixels, int c) {
        int changed = 0;
        for (int y = 0; y < 128; ++y) for (int x = 0; x < 128; ++x)
            if (std::abs(channel(image, x, y, c) - channel(pixels, x, y, c)) > 4) ++changed;
        return changed;
    };
    const auto backend = dev->capabilities().backend;
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/sprite-lighting.rgba";
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(file, image, ref, backend == jage::rhi::Backend::Metal)) {
        const auto diff = jage::rhi::compare_reference(image, ref, backend == jage::rhi::Backend::Metal ? 1u : 4u);
        JAGE_CHECK(diff <= (backend == jage::rhi::Backend::Metal ? 0u : 80u));
    }
    JAGE_CHECK(channel(image, 32, 32, 0) > channel(image, 32, 108, 0) + 60);
    JAGE_CHECK(channel(image, 96, 48, 1) > channel(image, 32, 48, 1) + 40);
    JAGE_CHECK(channel(image, 16, 40, 2) > channel(image, 112, 40, 2) + 25);
    w.get<rn::Light2D>(point)->softness = 0;
    JAGE_CHECK(draw(alt) && delta(alt, 0) > 40);
    w.get<rn::Light2D>(point)->softness = 0.35f;
    w.get<Transform>(edge)->position.x += 3;
    JAGE_CHECK(draw(alt) && delta(alt, 0) > 300);
    w.get<Transform>(edge)->position.x -= 3;
    w.get<rn::SpriteRenderer>(scene.multiply)->flip_x = true;
    JAGE_CHECK(draw(alt) && delta(alt, 2) > 1000);
    w.get<rn::SpriteRenderer>(scene.multiply)->flip_x = false;
    w.get<rn::Light2D>(spot)->layers = 2;
    JAGE_CHECK(draw(alt) && delta(alt, 1) > 300 && delta(alt, 0) == 0);
    w.get<rn::Light2D>(spot)->layers = 1;
    std::vector<jage::ecs::Entity> lamps{point, spot, sun};
    for (int j = 0; j < 7; ++j) {
        const float x = 0.4f * static_cast<float>(j - 3);
        for (auto kind : {rn::LightKind::Point, rn::LightKind::Spot, rn::LightKind::Directional})
            lamps.push_back(light(kind, {x, 1, 0}, {0.1f, 0.1f, 0.1f, 1}));
    }
    settings.width = settings.height = 640;
    const auto measure = [&](bool enabled) {
        for (auto e : lamps) w.set_enabled(e, enabled);
        const auto start = p::monotonic_ns();
        JAGE_CHECK(draw(alt));
        return static_cast<std::int64_t>(p::monotonic_ns() - start);
    };
    (void)measure(false);
    (void)measure(true);
    std::array<std::int64_t, 15> unlit{}, lit_times{}, paired{};
    for (std::size_t k = 0; k < paired.size(); ++k) {
        if (k % 2 == 0) unlit[k] = measure(false);
        lit_times[k] = measure(true);
        if (k % 2 != 0) unlit[k] = measure(false);
        paired[k] = (lit_times[k] - unlit[k]) / 24;
    }
    std::sort(unlit.begin(), unlit.end());
    std::sort(lit_times.begin(), lit_times.end());
    std::sort(paired.begin(), paired.end());
    const auto base = unlit[7], lit = lit_times[7];
    std::printf("    640x640, 15 pairs: unlit %lld ns, 24 lights %lld ns, delta per light %lld ns, centre %u %u %u\n",
                static_cast<long long>(base), static_cast<long long>(lit), static_cast<long long>(paired[7]),
                static_cast<unsigned>(channel(image, 64, 64, 0)), static_cast<unsigned>(channel(image, 64, 64, 1)), static_cast<unsigned>(channel(image, 64, 64, 2)));
}

JAGE_TEST(sprites, pixel_camera_reference_sequence) {
    auto dev = jage::test::try_create_native_device("camera-2d", true);
    if (!jage::test::require_graphics_device(dev, "camera-2d")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    const bool ready = renderer.init(error);
    JAGE_CHECK(ready);
    if (!ready) return;
    jage::ecs::World world;
    rn::SpriteScene scene;
    const bool built = rn::build_sprite_scene(renderer, world, scene, error);
    JAGE_CHECK(built);
    if (!built) return;
    const auto start = p::monotonic_ns();
    const bool ok = rn::camera_2d_sequence(renderer, world, scene, error);
    std::printf("    pixel camera sequence: %lld us, %s\n", static_cast<long long>((p::monotonic_ns() - start) / 1000), error.c_str());
    JAGE_CHECK(ok);
}

// A virtual camera's view of a pixel camera goes back onto the grid, on the screen and in a second camera's region.
JAGE_TEST(sprites, a_view_override_of_a_pixel_camera_stays_on_the_pixel_grid) {
    auto dev = jage::test::try_create_native_device("view-camera-2d", true);
    if (!jage::test::require_graphics_device(dev, "view-camera-2d")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    jage::ecs::World world;
    rn::SpriteScene scene;
    const bool built = renderer.init(error) && rn::build_sprite_scene(renderer, world, scene, error);
    JAGE_CHECK(built);
    if (!built) return;
    using jage::scene::Camera2D;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>(), jage::ecs::type_id<Camera2D>()};
    const auto right = world.create(types);
    JAGE_CHECK(world.add(scene.camera, jage::ecs::type_id<Camera2D>()));
    for (const auto camera : {scene.camera, right}) {
        auto* grid = world.get<Camera2D>(camera);
        grid->reference_width = 96;
        grid->reference_height = 64;
    }
    world.get<rn::Camera>(scene.camera)->viewport = {0, 0, 0.5f, 1};
    *world.get<rn::Camera>(right) = *world.get_read<rn::Camera>(scene.camera);
    world.get<rn::Camera>(right)->priority = 1;
    world.get<rn::Camera>(right)->viewport.x = 0.5f;
    world.get<jage::scene::Transform>(right)->position = {0, 0, 5};
    static float eye = 0;
    eye = 0;
    renderer.set_presentation_source([](const jage::ecs::World&) {
        rn::Renderer::PresentedFrame frame;
        frame.view = [](const jage::ecs::World&, const rn::ExtractedCamera&, float, bool, bool) {
            rn::ViewOverride view;
            view.active = true;
            view.position = {static_cast<double>(eye), 0, 5};
            return view;
        };
        return frame;
    });
    auto settings = rn::sprite_scene_settings();
    settings.width = 576; settings.height = 192;
    std::vector<std::uint8_t> on_grid, between;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, on_grid, error) && renderer.camera().world.m[12] == 0);
    eye = 0.4f / 16;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, between, error) && renderer.camera().world.m[12] == 0);
    JAGE_CHECK(!on_grid.empty() && on_grid == between);
    eye = 0.6f / 16;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, between, error) && renderer.camera().world.m[12] == 1.0f / 16);
    JAGE_CHECK(on_grid != between);
}

JAGE_TEST(sprites, split_cameras_do_not_share_parallax_displacements) {
    auto dev = jage::test::try_create_native_device("split-camera-2d", true);
    if (!jage::test::require_graphics_device(dev, "split-camera-2d")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    const bool ready = renderer.init(error);
    JAGE_CHECK(ready);
    if (!ready) return;
    jage::ecs::World world;
    rn::SpriteScene scene;
    const bool built = rn::build_sprite_scene(renderer, world, scene, error);
    JAGE_CHECK(built);
    if (!built) return;
    using jage::scene::Camera2D;
    using jage::scene::Parallax2D;
    using jage::scene::Transform;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<Transform>(), jage::ecs::type_id<rn::Camera>(), jage::ecs::type_id<Camera2D>()};
    const auto right = world.create(types);
    JAGE_CHECK(world.add(scene.camera, jage::ecs::type_id<Camera2D>()));
    JAGE_CHECK(world.add(scene.red, jage::ecs::type_id<Parallax2D>()));
    world.get<Parallax2D>(scene.red)->factor = {0, 0};
    for (const auto camera : {scene.camera, right}) {
        auto* grid = world.get<Camera2D>(camera);
        grid->reference_width = 96;
        grid->reference_height = 64;
    }
    world.get<rn::Camera>(scene.camera)->viewport = {0, 0, 0.5f, 1};
    *world.get<rn::Camera>(right) = *world.get_read<rn::Camera>(scene.camera);
    world.get<rn::Camera>(right)->priority = 1;
    world.get<rn::Camera>(right)->viewport.x = 0.5f;
    world.get<Transform>(right)->position = {2, 0, 5};
    world.advance_tick();
    auto settings = rn::sprite_scene_settings();
    settings.width = 384; settings.height = 128;
    std::vector<std::uint8_t> pixels;
    const bool rendered = renderer.render_to_image(world, settings, pixels, error);
    JAGE_CHECK(rendered);
    if (!rendered) return;
    for (const std::size_t x : {48u, 240u}) {
        const auto* p = &pixels[(54 * settings.width + x) * 4];
        JAGE_CHECK(p[0] > 230 && p[1] < 30 && p[2] < 30);
    }
    JAGE_CHECK(world.get_read<Transform>(scene.red)->position.x == -1.5f);
}

// Bug: the animator was registered by an object library the client loop left out, so a server package carried rows no server knows.
JAGE_TEST(sprites, an_animator_stays_out_of_a_server_package_as_its_renderer_does) {
    const jage::schema::Type* animator = jage::schema::find_type("SpriteAnimator");
    const jage::schema::Type* drawn = jage::schema::find_type("SpriteRenderer");
    JAGE_CHECK(animator != nullptr && drawn != nullptr);
    if (animator == nullptr || drawn == nullptr) return;
    JAGE_CHECK(animator->client && drawn->client);
    JAGE_CHECK(!jage::streaming::is_server_component(*animator) && !jage::streaming::is_server_component(*drawn));
}

JAGE_TEST(sprites, named_flipbook_states_emit_once_on_entry_and_cancel_interrupted_strikes) {
    Jobs jobs;
    using namespace jage;
    ecs::World world;
    const auto actor = world.create<rn::SpriteAnimator, rn::SpriteRenderer>();
    const auto idle = schema::intern("idle"), strike = schema::intern("strike"), hit = schema::intern("hit");
    const auto sheet = a::AssetId{0x151f};
    const auto key = [&](schema::StringId clip, std::uint32_t order, const char* name, schema::StringId marker, schema::StringId next) {
        const auto child = world.create<rn::SpriteFrame2D>();
        JAGE_CHECK(ecs::set_parent(world, child, actor));
        auto& row = *world.get<rn::SpriteFrame2D>(child);
        row.clip = clip;
        row.index = order;
        row.ticks = 2;
        row.sprite.id = a::AssetId::sub(sheet, a::sprite_subasset_name(name)).value;
        row.marker = marker;
        row.next = next;
        return child;
    };
    const auto contact = key(strike, 1, "hit", hit, idle);
    const auto ready = key(idle, 0, "still", {}, {});
    const auto windup = key(strike, 0, "windup", {}, {});
    rn::Flipbook a1, a2;
    std::string error;
    JAGE_CHECK(rn::derive_flipbook(world, actor, a1, error));
    JAGE_CHECK(ecs::detach(world, contact) && ecs::set_parent(world, contact, actor));
    JAGE_CHECK(rn::derive_flipbook(world, actor, a2, error) && a1.hash == a2.hash && a2.clips.size() == 2);
    std::printf("    sheet hash %016llx\n", static_cast<unsigned long long>(a1.hash));
    sim::Simulation clock(world, 60);
    auto step = [&](ecs::Entity expected, std::size_t count) {
        JAGE_CHECK(clock.step_once() == 1);
        JAGE_CHECK(world.get_read<rn::SpriteRenderer>(actor)->sprite.id == world.get_read<rn::SpriteFrame2D>(expected)->sprite.id);
        const auto events = rn::sprite_events(world);
        JAGE_CHECK(events.size() == count);
        if (!events.empty()) JAGE_CHECK(events[0].actor.id == actor.id() && events[0].marker == hit && events[0].frame == 1 && events[0].serial == 1);
    };
    step(ready, 0);
    world.get<rn::SpriteAnimator>(actor)->request = strike;
    step(windup, 0);
    step(windup, 0);
    world.get<rn::SpriteAnimator>(actor)->request = idle;
    step(ready, 0);
    world.get<rn::SpriteAnimator>(actor)->request = strike;
    step(windup, 0);
    step(windup, 0);
    step(contact, 1);
    step(contact, 0);
    step(ready, 0);
    world.get<rn::SpriteFrame2D>(ready)->hold = true;
    step(ready, 0);
    step(ready, 0);
    JAGE_CHECK(!world.get_read<rn::SpriteAnimator>(actor)->playing);
    // a paused animator writes neither of its columns
    const auto writes = [&] {
        ecs::Query query(world, ecs::QueryDesc{{ecs::type_id<rn::SpriteAnimator>(), ecs::type_id<rn::SpriteRenderer>()}, {}, {}, {}, false});
        std::uint64_t n = 0;
        for (auto chunk : query.chunks()) n += chunk.write_stamp(ecs::type_id<rn::SpriteAnimator>()) + chunk.write_stamp(ecs::type_id<rn::SpriteRenderer>());
        return n;
    };
    const auto before = writes();
    step(ready, 0);
    JAGE_CHECK(writes() == before);
    world.get<rn::SpriteFrame2D>(contact)->index = 0;
    JAGE_CHECK(!rn::derive_flipbook(world, actor, a1, error) && a1.clips.empty());
    world.get<rn::SpriteFrame2D>(contact)->index = 1;
    world.get<rn::SpriteFrame2D>(contact)->next = schema::intern("absent");
    JAGE_CHECK(!rn::derive_flipbook(world, actor, a1, error));
    world.get<rn::SpriteFrame2D>(contact)->ticks = 0;
    JAGE_CHECK(!rn::derive_flipbook(world, actor, a1, error));
    // a broken library is reported once, not at every step
    static std::atomic<int> warnings;
    warnings = 0;
    core::set_diagnostic_listener([](const core::Diagnostic& d, void*, void*) { if (d.message.find("sprite frame needs") != std::string_view::npos) ++warnings; }, nullptr, nullptr);
    world.get<rn::SpriteAnimator>(actor)->playing = true;
    (void)clock.run(3);
    core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(warnings == 1);
    // a request made while the library is broken starts its clip when the library reads again
    world.get<rn::SpriteAnimator>(actor)->request = strike;
    (void)clock.run(2);
    JAGE_CHECK(world.get_read<rn::SpriteAnimator>(actor)->request == strike);
    world.get<rn::SpriteFrame2D>(contact)->ticks = 2;
    world.get<rn::SpriteFrame2D>(contact)->next = idle;
    JAGE_CHECK(clock.step_once() == 1 && world.get_read<rn::SpriteAnimator>(actor)->clip == strike && world.get_read<rn::SpriteAnimator>(actor)->request.empty());
    // an actor disabled in its marker step does not repeat the event when it is enabled again
    (void)clock.run(2);
    JAGE_CHECK(rn::sprite_events(world).size() == 1);
    world.set_enabled(actor, false);
    (void)clock.run(1);
    world.set_enabled(actor, true);
    JAGE_CHECK(rn::sprite_events(world).empty());
}
