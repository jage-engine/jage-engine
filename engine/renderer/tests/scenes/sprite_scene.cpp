// source: own, manual 46 "Drawing sprites"

// The sprite scene (manual 46, "Drawing sprites"): an atlas page and a loose page, a flip and a Multiply sprite; the project binder.
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "probe_failure.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {

namespace {

SpriteBinding binding_of(const assets::SpriteAtlasBlob& blob, const assets::SpriteAtlasEntry& e, std::uint64_t page) {
    SpriteBinding b;
    b.page = page;
    b.layer = e.layer;
    b.x = e.x; b.y = e.y; b.width = e.width; b.height = e.height;
    b.page_width = b.page_height = static_cast<std::uint16_t>(blob.layer_size);
    b.trim_x = e.trim_x; b.trim_y = e.trim_y;
    b.untrimmed_width = e.untrimmed_width; b.untrimmed_height = e.untrimmed_height;
    for (int i = 0; i < 4; ++i) b.border[i] = e.border[i];
    b.pivot = {e.pivot.x, e.pivot.y};
    b.pixels_per_unit = e.pixels_per_unit;
    return b;
}

// An atlas blob as one page: its layers as a 2D array texture under `key`, sampled with the atlas's filter and clamped edges.
bool add_atlas_page(Renderer& renderer, const assets::SpriteAtlasBlob& blob, std::uint64_t page, const std::string& key) {
    if (renderer.textures().find(key) == 0) {
        assets::SamplerSettings sampler;
        sampler.filter = blob.filter;
        sampler.wrap_u = sampler.wrap_v = sampler.wrap_w = assets::TextureWrap::Clamp;
        renderer.textures().set_sampler_settings(key, sampler);
        if (renderer.textures().add_encoded_array(key, blob.layers) == 0) return false;
    }
    if (renderer.add_sprite_page(page, key, true) == 0) return false;
    for (const assets::SpriteAtlasEntry& e : blob.entries) (void)renderer.bind_sprite(e.sprite.value, binding_of(blob, e, page));
    return true;
}

assets::Image square(std::uint32_t side, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint32_t inset) {
    assets::Image img;
    img.width = img.height = side; img.format = assets::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(static_cast<std::size_t>(side) * side * 4, 0);
    for (std::uint32_t y = inset; y < side - inset; ++y)
        for (std::uint32_t x = inset; x < side - inset; ++x) {
            std::uint8_t* t = img.pixels.data() + (static_cast<std::size_t>(y) * side + x) * 4;
            t[0] = r; t[1] = g; t[2] = b; t[3] = 255;
        }
    return img;
}

ecs::Entity spawn_sprite(ecs::World& world, const schema::Vec3& at, std::uint64_t sprite) {
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<SpriteRenderer>()};
    const ecs::Entity e = world.create(types);
    world.get<scene::Transform>(e)->position = at;
    world.get<SpriteRenderer>(e)->sprite.id = sprite;
    return e;
}

}  // namespace

bool build_sprite_scene(Renderer& renderer, ecs::World& world, SpriteScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    // the atlas: a red square and a blue one inside a transparent frame that trim removes, packed lossless for point sampling
    const assets::Image red = square(16, 255, 0, 0, 0), blue = square(16, 0, 0, 255, 2);
    assets::SpriteAtlasInput in;
    in.label = "sprite-scene.spriteatlas.json";
    if (!assets::parse_sprite_atlas(R"({"include": ["x"], "padding": 2, "compression": "none", "filter_mode": "point"})", in.doc, error)) return false;
    const assets::Image* images[] = {&red, &blue};
    for (std::uint64_t i = 0; i < 2; ++i) {
        assets::SpriteAtlasMember m;
        m.sprite = assets::AssetId{SpriteScene::kRed + i};
        m.texture = assets::AssetId{SpriteScene::kAtlas + 1 + i};
        m.def.rect = assets::SpriteRect{0, 0, 16, 16};
        m.pixels_per_unit = 16;
        m.image = images[i];
        m.filter = assets::TextureFilter::Point;
        m.label = i == 0 ? "red" : "blue";
        in.members.push_back(m);
    }
    assets::SpriteAtlasBlob blob;
    if (!assets::pack_sprite_atlas(in, "desktop", blob, error)) return false;
    if (!add_atlas_page(renderer, blob, SpriteScene::kAtlas, "sprite-scene/atlas")) { error = "the sprite scene's atlas did not upload"; return false; }
    // a loose page: a green texture and a grey one the Multiply sprite draws
    const assets::Image green = square(8, 0, 255, 0, 0), grey = square(8, 128, 128, 128, 0);
    if (renderer.textures().add_rgba8("sprite-scene/green", 8, 8, green.pixels, true) == 0 || renderer.textures().add_rgba8("sprite-scene/grey", 8, 8, grey.pixels, true) == 0) { error = "the sprite scene's textures did not upload"; return false; }
    const std::uint16_t no_border[4] = {0, 0, 0, 0};
    out.green = renderer.create_sprite("sprite-scene/green", assets::SpriteRect{0, 0, 8, 8}, {0.5f, 0.5f}, 8, no_border);
    out.grey = renderer.create_sprite("sprite-scene/grey", assets::SpriteRect{0, 0, 8, 8}, {0.5f, 0.5f}, 8, no_border);
    if (out.green == 0 || out.grey == 0) { error = "the sprite scene's runtime sprites did not bind"; return false; }
    // a Multiply material: its colour is a factor on what lies behind, exposed once
    GpuMaterial m;
    m.flags = kTransparent | kUnlit | kDoubleSided | kAlphaModulate;
    m.render_state = make_render_state(urp_render_state(SurfaceType::Transparent, BlendMode::Multiply, false, RenderFace::Both));
    const std::uint32_t multiply = renderer.materials().add("sprite-scene/multiply", m, kSpriteShader, true, true);
    renderer.materials().set_queue(multiply, 3000);
    renderer.bind_material(SpriteScene::kMultiply, multiply);
    out.red = spawn_sprite(world, {-1.5f, 0, 0}, SpriteScene::kRed);
    out.blue = spawn_sprite(world, {0, 0, 0}, SpriteScene::kBlue);
    world.get<SpriteRenderer>(out.blue)->flip_x = true;
    out.loose = spawn_sprite(world, {1.5f, 0, 0}, out.green);
    out.multiply = spawn_sprite(world, {-1.5f, -0.5f, 0.1f}, out.grey);
    world.get<SpriteRenderer>(out.multiply)->material.id = SpriteScene::kMultiply;
    out.samples[0] = {-1.5f, 0.3f, 0}; out.samples[1] = {0, 0, 0}; out.samples[2] = {1.5f, 0, 0}; out.samples[3] = {-1.5f, -0.25f, 0}; out.samples[4] = {0, 1.5f, 0};
    const ecs::TypeId camera_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    out.camera = world.create(camera_types);
    world.get<scene::Transform>(out.camera)->position = {0, 0, 5};
    Camera* c = world.get<Camera>(out.camera);
    c->orthographic = true; c->ortho_size = 2;
    c->clear_flags = CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1}; c->main = true; c->post_processing = false;
    world.advance_tick();
    return true;
}

RenderSettings sprite_scene_settings() { return test_scene_settings(); }

SpriteSettings sprite_bound_layers(std::uint32_t count) {
    SpriteSettings s;
    for (std::uint32_t id = 1; id < count && id < kMaxSortingLayers; ++id) s.sorting_layers.push_back({id, "Layer " + std::to_string(id)});
    s.next_sorting_layer_id = s.sorting_layers.size();
    return s;
}

RenderSettings sprite_bound_scene_settings() {
    RenderSettings s = test_scene_settings();
    s.width = s.height = 320;
    return s;
}

std::string sprite_bound_reference_name(rhi::Backend backend) { return "sprites-10k" + std::string(rhi::reference_suffix(backend)) + ".rgba"; }

namespace {

// Layers of 512 while a row holds two cells, else of 2048, so every size_px from 4 to 510 fits one atlas of 800 images.
std::uint32_t sprite_bound_page(std::uint32_t size_px) { return 2 * (size_px + 2) <= 512 ? 512 : 2048; }

bool sprite_bound_fits(const SpriteBoundOptions& o, std::string& error) {
    const std::uint32_t page = sprite_bound_page(o.size_px), per_row = page / (o.size_px + 2), per_atlas = (o.images + o.atlases - 1) / o.atlases;
    const std::uint32_t needed = (per_atlas + per_row * per_row - 1) / (per_row * per_row);
    if (needed <= assets::kMaxSpriteAtlasLayers) return true;
    error = "sprite bound scene: " + std::to_string(per_atlas) + " images of " + std::to_string(o.size_px) + " texels need " + std::to_string(needed) + " layers of " + std::to_string(page) +
            " in one atlas, more than " + std::to_string(assets::kMaxSpriteAtlasLayers) + ": raise atlases or lower size_px";
    return false;
}

}  // namespace

bool build_sprite_bound_scene(Renderer& renderer, ecs::World& world, const SpriteBoundOptions& o, SpriteBoundScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    if (o.count == 0 || o.images == 0 || o.atlases == 0 || o.atlases > o.images || o.size_px < 4 || o.size_px > 2040 || o.sorting_layers == 0 || o.sorting_layers > kMaxSortingLayers) {
        error = "sprite bound scene: count, images and atlases from 1 (atlases at most images), size_px 4 to 2040, sorting layers 1 to 255";
        return false;
    }
    // each image one colour of its own: the frame shows the order where sprites overlap, and no texel edge inside a sprite, which point
    // sampling at this minification would place a pixel apart on another GPU
    const std::uint32_t s = o.size_px;
    std::vector<assets::Image> images(o.images);
    for (std::uint32_t i = 0; i < o.images; ++i)
        images[i] = square(s, static_cast<std::uint8_t>(64 + (i * 53u) % 192u), static_cast<std::uint8_t>(64 + (i * 97u) % 192u), static_cast<std::uint8_t>(64 + (i * 29u) % 192u), 0);
    const std::uint16_t border = o.mode == SpriteDrawMode::Simple ? 0 : static_cast<std::uint16_t>(s / 8);
    const std::uint32_t page = sprite_bound_page(s);
    const std::uint64_t kAtlasBase = 0x5350524954423000ull, kSpriteBase = 0x5350524954420000ull, kTextureBase = 0x5350524954410000ull;
    const std::uint32_t per_atlas = (o.images + o.atlases - 1) / o.atlases;
    if (!sprite_bound_fits(o, error)) return false;
    out = SpriteBoundScene{};
    for (std::uint32_t a = 0; a < o.atlases; ++a) {
        assets::SpriteAtlasInput in;
        in.label = "sprite-bound-" + std::to_string(a) + ".spriteatlas.json";
        const std::string doc = R"({"include": ["x"], "max_page_size": )" + std::to_string(page) + R"(, "padding": 2, "compression": "none", "filter_mode": "point"})";
        if (!assets::parse_sprite_atlas(doc, in.doc, error)) return false;
        for (std::uint32_t i = a * per_atlas; i < std::min(o.images, (a + 1) * per_atlas); ++i) {
            assets::SpriteAtlasMember m;
            m.sprite = assets::AssetId{kSpriteBase + i};
            m.texture = assets::AssetId{kTextureBase + i};
            m.def.rect = assets::SpriteRect{0, 0, s, s};
            for (std::uint16_t& b : m.def.border) b = border;
            m.pixels_per_unit = static_cast<float>(s);
            m.image = &images[i];
            m.filter = assets::TextureFilter::Point;
            m.label = "image_" + std::to_string(i);
            in.members.push_back(m);
        }
        assets::SpriteAtlasBlob blob;
        if (!assets::pack_sprite_atlas(in, "desktop", blob, error)) return false;
        if (!add_atlas_page(renderer, blob, kAtlasBase + a, "sprite-bound/atlas-" + std::to_string(a))) { error = "the sprite bound scene's atlas " + std::to_string(a) + " did not upload"; return false; }
        out.layers += static_cast<std::uint32_t>(blob.layers.size());
    }
    renderer.set_sprite_settings(sprite_bound_layers(o.sorting_layers));
    // a square grid half a unit apart, the sprites a unit wide, so neighbours overlap and the order shows
    std::uint32_t side = 1, framed = 1;
    while (side * side < o.count) ++side;
    while (framed * framed < std::max(o.count, o.frame_count)) ++framed;
    out.sprites.reserve(o.count);
    for (std::uint32_t i = 0; i < o.count; ++i) {
        const float x = (static_cast<float>(i % side) - static_cast<float>(side - 1) / 2.0f) * 0.5f, y = (static_cast<float>(i / side) - static_cast<float>(side - 1) / 2.0f) * 0.5f;
        const ecs::Entity e = spawn_sprite(world, {x, y, 0}, kSpriteBase + (i * 7919u) % o.images);
        SpriteRenderer* sr = world.get<SpriteRenderer>(e);
        sr->sorting_layer = i % o.sorting_layers;
        sr->order_in_layer = static_cast<std::int16_t>((i / o.sorting_layers) & 1u);
        sr->flip_x = i % 3 == 0;
        sr->draw_mode = o.mode;
        if (o.mode != SpriteDrawMode::Simple) sr->size = {1.5f, 1.0f};
        if (o.masks != 0 && i % 4 == 0) sr->mask_interaction = SpriteMaskInteraction::VisibleInsideMask;
        out.sprites.push_back(e);
    }
    // sorting groups at the origin, each the parent of every groups-th sprite, so the sprites keep their places
    if (o.groups != 0) {
        const ecs::TypeId group_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<SortingGroup>()};
        for (std::uint32_t g = 0; g < o.groups; ++g) {
            const ecs::Entity e = world.create(group_types);
            world.get<SortingGroup>(e)->order_in_layer = static_cast<std::int16_t>(g % 3);
            out.groups.push_back(e);
        }
        for (std::uint32_t i = 0; i < out.sprites.size(); ++i)
            if (!ecs::set_parent(world, out.sprites[i], out.groups[i % o.groups])) { error = "sprite bound scene: a sprite did not take its group"; return false; }
    }
    // masks of one image spread over the grid, two units wide; mask m covers the even sort key 2 (m mod keys / 2), whose range ends
    // where the next one's begins only after a key between them, so the ranges never overlap and at most masks / (keys / 2) are open
    if (o.masks != 0) {
        const std::uint32_t ranges = std::max(1u, o.sorting_layers);
        renderer.configure_stencil(true);
        const ecs::TypeId mask_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<SpriteMask>()};
        std::uint32_t across = 1;
        while (across * across < o.masks) ++across;
        const float span = static_cast<float>(side) * 0.5f;
        for (std::uint32_t m = 0; m < o.masks; ++m) {
            const ecs::Entity e = world.create(mask_types);
            scene::Transform* t = world.get<scene::Transform>(e);
            t->position = {(static_cast<float>(m % across) + 0.5f) / static_cast<float>(across) * span - span / 2, (static_cast<float>(m / across) + 0.5f) / static_cast<float>(across) * span - span / 2, 0};
            t->scale = {2, 2, 1};
            SpriteMask* sm = world.get<SpriteMask>(e);
            sm->sprite.id = kSpriteBase;
            // the even key 2r is (layer r, order 0): the range runs from (layer r - 1, order 1), or order -1 on the first layer
            const std::uint32_t r = m % ranges;
            sm->custom_range = true;
            sm->front_sorting_layer = r; sm->front_order = 0;
            sm->back_sorting_layer = r == 0 ? 0 : r - 1; sm->back_order = r == 0 ? -1 : 1;
            out.masks.push_back(e);
        }
    }
    const ecs::TypeId camera_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    out.camera = world.create(camera_types);
    world.get<scene::Transform>(out.camera)->position = {0, 0, 10};
    Camera* c = world.get<Camera>(out.camera);
    c->orthographic = true; c->ortho_size = static_cast<float>(framed) * 0.25f + 0.75f;
    c->clear_flags = CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1}; c->main = true; c->post_processing = false;
    world.advance_tick();
    return true;
}

namespace {

// a white disc of radius 6 texels in a 16 x 16 image, alpha 0 around it
assets::Image disc() {
    assets::Image img = square(16, 255, 255, 255, 0);
    for (std::uint32_t y = 0; y < 16; ++y)
        for (std::uint32_t x = 0; x < 16; ++x) {
            const int dx = static_cast<int>(x) * 2 - 15, dy = static_cast<int>(y) * 2 - 15;
            if (dx * dx + dy * dy > 12 * 12) img.pixels[(static_cast<std::size_t>(y) * 16 + x) * 4 + 3] = 0;
        }
    return img;
}

ecs::Entity spawn_scaled(ecs::World& world, const schema::Vec3& at, float scale, std::uint64_t sprite, std::int16_t order, SpriteMaskInteraction interaction) {
    const ecs::Entity e = spawn_sprite(world, at, sprite);
    world.get<scene::Transform>(e)->scale = {scale, scale, 1};
    SpriteRenderer* sr = world.get<SpriteRenderer>(e);
    sr->order_in_layer = order;
    sr->mask_interaction = interaction;
    return e;
}

}  // namespace

bool build_sprite_mask_scene(Renderer& renderer, ecs::World& world, SpriteMaskScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    renderer.configure_stencil(true);
    const assets::Image shape = disc(), red = square(16, 255, 0, 0, 0), blue = square(16, 0, 0, 255, 0), green = square(16, 0, 255, 0, 0);
    assets::SpriteAtlasInput in;
    in.label = "sprite-masks.spriteatlas.json";
    if (!assets::parse_sprite_atlas(R"({"include": ["x"], "padding": 2, "compression": "none", "filter_mode": "point"})", in.doc, error)) return false;
    const assets::Image* images[] = {&shape, &red, &blue, &green};
    static constexpr const char* kLabels[] = {"disc", "red", "blue", "green"};
    for (std::uint64_t i = 0; i < 4; ++i) {
        assets::SpriteAtlasMember m;
        m.sprite = assets::AssetId{SpriteMaskScene::kDisc + i};
        m.texture = assets::AssetId{SpriteMaskScene::kAtlas + 16 + i};
        m.def.rect = assets::SpriteRect{0, 0, 16, 16};
        m.pixels_per_unit = 16;
        m.image = images[i];
        m.filter = assets::TextureFilter::Point;
        m.label = kLabels[i];
        in.members.push_back(m);
    }
    assets::SpriteAtlasBlob blob;
    if (!assets::pack_sprite_atlas(in, "desktop", blob, error)) return false;
    if (!add_atlas_page(renderer, blob, SpriteMaskScene::kAtlas, "sprite-masks/atlas")) { error = "the sprite mask scene's atlas did not upload"; return false; }
    // the disc, 1.5 units across, masks the units after (Default, 0) up to (Default, 2)
    const ecs::TypeId mask_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<SpriteMask>()};
    out.mask = world.create(mask_types);
    world.get<scene::Transform>(out.mask)->scale = {2, 2, 1};
    SpriteMask* m = world.get<SpriteMask>(out.mask);
    m->sprite.id = SpriteMaskScene::kDisc;
    m->custom_range = true;
    m->back_order = 0;
    m->front_order = 2;
    out.inside = spawn_scaled(world, {0, 0, 0}, 3, SpriteMaskScene::kRed, 1, SpriteMaskInteraction::VisibleInsideMask);
    out.outside = spawn_scaled(world, {0, 0, -0.2f}, 3, SpriteMaskScene::kBlue, 1, SpriteMaskInteraction::VisibleOutsideMask);
    out.past_range = spawn_scaled(world, {0, 0, 0.1f}, 1, SpriteMaskScene::kGreen, 3, SpriteMaskInteraction::VisibleInsideMask);
    out.plain = spawn_scaled(world, {1.6f, -1.6f, 0}, 0.5f, SpriteMaskScene::kGreen, 3, SpriteMaskInteraction::None);
    out.samples[0] = {0, 0, 0}; out.samples[1] = {1.2f, 0, 0}; out.samples[2] = {0, -1.2f, 0}; out.samples[3] = {1.6f, -1.6f, 0}; out.samples[4] = {-1.8f, 1.8f, 0};
    const ecs::TypeId camera_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    out.camera = world.create(camera_types);
    world.get<scene::Transform>(out.camera)->position = {0, 0, 5};
    Camera* c = world.get<Camera>(out.camera);
    c->orthographic = true; c->ortho_size = 2;
    c->clear_flags = CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1}; c->main = true; c->post_processing = false;
    world.advance_tick();
    return true;
}

RenderSettings sprite_mask_scene_settings() {
    RenderSettings s = test_scene_settings();
    s.width = s.height = 128;
    return s;
}

std::string sprite_mask_reference_name(rhi::Backend backend) { return "sprite-masks" + std::string(rhi::reference_suffix(backend)) + ".rgba"; }

bool sprite_mask_scene_matches(const ecs::World& world, const SpriteMaskScene& scene, const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height, std::string& why) {
    const Camera* c = world.get_read<Camera>(scene.camera);
    if (c == nullptr || rgba.size() != static_cast<std::size_t>(width) * height * 4u) { why = "no camera or no frame"; return false; }
    const Mat4 cw = Extractor::world_matrix(world, scene.camera);
    static constexpr const char* kWant[] = {"red (inside the mask)", "blue (outside it)", "blue (outside it)", "green (no interaction)", "the clear colour"};
    for (int i = 0; i < 5; ++i) {
        const schema::Vec3 v = world_to_viewport_point(*c, cw, camera_aspect(*c, width, height), scene.samples[i]);
        const auto x = static_cast<std::uint32_t>(std::clamp(v.x * static_cast<float>(width), 0.0f, static_cast<float>(width - 1)));
        const auto y = static_cast<std::uint32_t>(std::clamp(v.y * static_cast<float>(height), 0.0f, static_cast<float>(height - 1)));
        const std::uint8_t* p = &rgba[(static_cast<std::size_t>(y) * width + x) * 4u];
        const bool ok = i == 0 ? p[0] > 230 && p[1] < 30 && p[2] < 30 : i <= 2 ? p[2] > 230 && p[0] < 30 && p[1] < 30 : i == 3 ? p[1] > 230 && p[0] < 30 && p[2] < 30 : p[0] < 20 && p[1] < 20 && p[2] < 20;
        if (!ok) { why = "sample " + std::to_string(i) + " at " + std::to_string(x) + "," + std::to_string(y) + " is " + std::to_string(p[0]) + " " + std::to_string(p[1]) + " " + std::to_string(p[2]) + ", not " + kWant[i]; return false; }
    }
    return true;
}

bool sprite_scene_matches(const ecs::World& world, const SpriteScene& scene, const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height, std::string& why) {
    const Camera* c = world.get_read<Camera>(scene.camera);
    if (c == nullptr || rgba.size() != static_cast<std::size_t>(width) * height * 4u) { why = "no camera or no frame"; return false; }
    const Mat4 cw = Extractor::world_matrix(world, scene.camera);
    static constexpr const char* kWant[] = {"red", "blue", "green", "half red (Multiply)", "the clear colour"};
    for (int i = 0; i < 5; ++i) {
        const schema::Vec3 v = world_to_viewport_point(*c, cw, camera_aspect(*c, width, height), scene.samples[i]);
        const auto x = static_cast<std::uint32_t>(std::clamp(v.x * static_cast<float>(width), 0.0f, static_cast<float>(width - 1)));
        const auto y = static_cast<std::uint32_t>(std::clamp(v.y * static_cast<float>(height), 0.0f, static_cast<float>(height - 1)));
        const std::uint8_t* p = &rgba[(static_cast<std::size_t>(y) * width + x) * 4u];
        const bool ok = i == 0 ? p[0] > 230 && p[1] < 30 && p[2] < 30 : i == 1 ? p[2] > 230 && p[0] < 30 && p[1] < 30 : i == 2 ? p[1] > 230 && p[0] < 30 && p[2] < 30
                      : i == 3 ? p[0] > 40 && p[0] < 200 && p[1] < 30 && p[2] < 30 : p[0] < 20 && p[1] < 20 && p[2] < 20;
        if (!ok) { why = "sample " + std::to_string(i) + " at " + std::to_string(x) + "," + std::to_string(y) + " is " + std::to_string(p[0]) + " " + std::to_string(p[1]) + " " + std::to_string(p[2]) + ", not " + kWant[i]; return false; }
    }
    return true;
}

bool camera_2d_sequence(Renderer& renderer, ecs::World& world, const SpriteScene& sample, std::string& error) {
    if (!world.add(sample.camera, ecs::type_id<scene::Camera2D>()) || !world.add(sample.red, ecs::type_id<scene::Parallax2D>())) {
        error = "camera or parallax component missing";
        return false;
    }
    auto& grid = *world.get<scene::Camera2D>(sample.camera);
    grid.reference_width = 96;
    grid.reference_height = 64;
    world.get<scene::Parallax2D>(sample.red)->factor = {0.5f, 1};
    RenderSettings settings = sprite_scene_settings();
    settings.width = 301; settings.height = 203;
    std::vector<std::uint8_t> pixels;
    // The red square's left edge at 3x, including the six-pixel gutter.
    constexpr int expected[] = {54, 54, 51, 51, 51, 51, 48, 48, 54};
    constexpr float steps[] = {0, 0.24f, 0.6f, 1.4f, 1.75f, 2.4f, 3.7f, 4.1f, 0};
    for (std::size_t i = 0; i < std::size(steps); ++i) {
        world.get<scene::Transform>(sample.camera)->position.x = steps[i] / 16;
        world.get<scene::Transform>(sample.red)->position.y = i % 2 ? 0.018f : -0.018f;
        world.advance_tick();
        if (!renderer.render_to_image(world, settings, pixels, error)) return false;
        for (int y = 60; y < 100; ++y) {
            for (int x = 20; x < 120; ++x) {
                const auto* p = &pixels[(static_cast<std::size_t>(y) * settings.width + static_cast<std::size_t>(x)) * 4];
                const bool red = p[0] > 230 && p[1] < 30 && p[2] < 30;
                if (red != (x >= expected[i] && x < expected[i] + 48 && y >= 77)) {
                    error = "unexpected red coverage in frame " + std::to_string(i) + " at " + std::to_string(x) + "," + std::to_string(y);
                    return false;
                }
            }
        }
    }
    return true;
}

namespace {

// An atlas sprite, a flipped trimmed one, a loose runtime sprite and a Multiply sprite draw where they stand, in one forward pass.
bool probe_sprites() {
    constexpr std::string_view kProbe = "sprites";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    SpriteScene scene;
    if (!build_sprite_scene(renderer, world, scene, error)) return probe_failed(kProbe, "scene: " + error);
    const RenderSettings settings = sprite_scene_settings();
    std::vector<std::uint8_t> pixels;
    if (!renderer.render_to_image(world, settings, pixels, error)) return probe_failed(kProbe, "frame: " + error);
    std::string why;
    if (!sprite_scene_matches(world, scene, pixels, settings.width, settings.height, why)) return probe_failed(kProbe, why);
    if (renderer.stats().visible != 4) return probe_failed(kProbe, std::to_string(renderer.stats().visible) + " renderers visible, 4 expected");
    if (!camera_2d_sequence(renderer, world, scene, error)) return probe_failed(kProbe, error);
    return true;
}

// A disc mask shows the red sprite inside it and the blue one outside it within its range; a sprite past the range is hidden.
bool probe_sprite_masks() {
    constexpr std::string_view kProbe = "sprite-masks";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    SpriteMaskScene scene;
    if (!build_sprite_mask_scene(renderer, world, scene, error)) return probe_failed(kProbe, "scene: " + error);
    if (!renderer.stencil_active()) return true;  // a device without a stencil format draws no mask (manual 46)
    const RenderSettings settings = sprite_mask_scene_settings();
    std::vector<std::uint8_t> pixels;
    if (!renderer.render_to_image(world, settings, pixels, error)) return probe_failed(kProbe, "frame: " + error);
    std::string why;
    if (!sprite_mask_scene_matches(world, scene, pixels, settings.width, settings.height, why)) return probe_failed(kProbe, why);
    if (renderer.mask_draws() != 2) return probe_failed(kProbe, std::to_string(renderer.mask_draws()) + " mask draws, 2 expected");
    return true;
}

// The low profile's SPIR-V: the sprite stages compile clean and uniform (the GL ES slots are shaders.gles's row).
bool probe_sprites_low_profile() {
    const std::string lib = shaders::engine_library_path();
    const std::pair<const char*, shaders::Stage> entries[] = {{"vsSprite", shaders::Stage::Vertex}, {"fsSprite", shaders::Stage::Fragment}, {"vsSpriteMask", shaders::Stage::Vertex}, {"fsSpriteMask", shaders::Stage::Fragment}};
    for (const auto& [entry, stage] : entries) {
        shaders::CompileRequest req;
        req.source_path = platform::join(platform::join(lib, "renderer"), "sprite.slang");
        req.search_paths = {platform::join(lib, "rhi"), platform::join(lib, "renderer")};
        req.entry = entry;
        req.stage = stage;
        req.target = shaders::Target::Spirv;
        req.profile = "low";
        if (!probe_compiles_clean("sprites-low-profile", req)) return false;
    }
    return true;
}

// The draw-bound scene stepped for the bench track: per step the sprites drawn, their runs and the store's bytes; the zones
// sprite-sort and cull-camera and the forward pass's GPU time come with the record.
core::BenchOutcome run_sprite_bench(core::BenchSession& session, const void*, std::string& error) {
    std::int64_t count = 0, atlases = 0, layers = 0, moving = 0, size_px = 0, masks = 0, groups = 0;
    if (!session.integer("count", 1, 1000000, count, error) || !session.integer("atlases", 1, 800, atlases, error) || !session.integer("layers", 1, 255, layers, error) ||
        !session.integer("moving", 0, 1, moving, error) || !session.integer("size_px", 4, 510, size_px, error) || !session.integer("masks", 0, 10000, masks, error) ||
        !session.integer("groups", 0, 100000, groups, error))
        return core::BenchOutcome::BadInput;
    const std::string_view mode = session.text("mode"), sort = session.text("sort");
    if (mode != "simple" && mode != "sliced" && mode != "tiled") { error = "mode: simple, sliced or tiled"; return core::BenchOutcome::BadInput; }
    if (sort != "default" && sort != "custom_axis") { error = "sort: default or custom_axis"; return core::BenchOutcome::BadInput; }
    SpriteBoundOptions fit;
    fit.atlases = static_cast<std::uint32_t>(atlases);
    fit.size_px = static_cast<std::uint32_t>(size_px);
    if (!sprite_bound_fits(fit, error)) return core::BenchOutcome::BadInput;
    const jobs::ScopedStart pool;
    core::BenchOutcome outcome = core::BenchOutcome::Failed;
    std::unique_ptr<rhi::Device> dev = create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return core::BenchOutcome::Failed;
    ecs::World world;
    SpriteBoundOptions o;
    o.count = static_cast<std::uint32_t>(count);
    o.atlases = static_cast<std::uint32_t>(atlases);
    o.sorting_layers = static_cast<std::uint32_t>(layers);
    o.size_px = static_cast<std::uint32_t>(size_px);
    o.mode = mode == "sliced" ? SpriteDrawMode::Sliced : mode == "tiled" ? SpriteDrawMode::Tiled : SpriteDrawMode::Simple;
    o.masks = static_cast<std::uint32_t>(masks);
    o.groups = static_cast<std::uint32_t>(groups);
    // a fixed camera: a sprite covers the same pixels at any count, so the cost per 1 000 includes their fill
    o.frame_count = 10000;
    SpriteBoundScene scene;
    if (!build_sprite_bound_scene(renderer, world, o, scene, error)) return core::BenchOutcome::Failed;
    if (sort == "custom_axis") {
        SpriteSettings s = renderer.sprite_settings();
        s.transparency_sort = TransparencySort::CustomAxis;
        s.transparency_sort_axis = {0, 1, 0};
        renderer.set_sprite_settings(s);
    }
    RenderSettings settings = sprite_bound_scene_settings();
    settings.width = session.setup().width;
    settings.height = session.setup().height;
    struct State { Renderer* renderer; ecs::World* world; SpriteBoundScene* scene; core::BenchSession* session; bool moving; };
    State state{&renderer, &world, &scene, &session, moving != 0};
    BenchFrameHooks hooks;
    hooks.user = &state;
    hooks.before_step = [](void* u, std::uint64_t step) {
        auto* st = static_cast<State*>(u);
        if (!st->moving) return;
        // every sprite moves a little each step, so every record is written again
        const float dy = (step & 1u) != 0 ? 0.01f : -0.01f;
        for (const ecs::Entity e : st->scene->sprites) st->world->get<scene::Transform>(e)->position.y += dy;
        st->world->advance_tick();
    };
    hooks.after_step = [](void* u, std::uint64_t) {
        auto* st = static_cast<State*>(u);
        const RenderStats& s = st->renderer->stats();
        st->session->counter("sprites", s.sprites);
        st->session->counter("sprite_draws", s.sprite_draws);
        st->session->counter("mask_draws", st->renderer->mask_draws());
        st->session->counter("store_bytes", static_cast<std::int64_t>(s.store_bytes));
    };
    session.fact("atlas_layers", core::json::Value(static_cast<std::int64_t>(scene.layers)));
    return run_bench_frames(session, *dev, renderer, world, settings, hooks, error);
}

constexpr core::BenchParameter kSpriteBenchParams[] = {
    {"count", "10000", "sprites, 1 to 1 000 000"},
    {"atlases", "1", "atlases the 800 images are packed into, 1 to 800"},
    {"layers", "2", "sorting layers the sprites take in turn, 1 to 255"},
    {"moving", "0", "1: every sprite moves each step"},
    {"size_px", "120", "the images' side in texels, 4 to 510 (layers of 2048 from 255)"},
    {"mode", "simple", "draw mode: simple, sliced or tiled (1.5 x 1 units, borders of an eighth)"},
    {"sort", "default", "transparency sort: default or custom_axis (0, 1, 0)"},
    {"masks", "0", "sprite masks over the grid, 0 to 10 000, each covering order 0 of one sorting layer in turn; every fourth sprite draws inside them (more than 15 on one layer: the rest are dropped)"},
    {"groups", "0", "sorting groups at the origin the sprites are children of in turn, 0 to 100 000"},
};

}  // namespace

}  // namespace jage::renderer

JAGE_BENCH_SCENE({
    .name = "renderer/sprites",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "the sprite draw-bound scene: sprites over generated atlas images on sorting layers at z = 0",
    .steps = 600,
    .warmup = 30,
    .width = 1280,
    .height = 720,
    .tiers = {},
    .parameters = jage::renderer::kSpriteBenchParams,
    .run = &jage::renderer::run_sprite_bench,
});
JAGE_TEST_SCENE_PROBE("sprites", "renderer", &jage::renderer::probe_sprites);
JAGE_TEST_SCENE_PROBE("sprites-low-profile", "renderer", &jage::renderer::probe_sprites_low_profile);
JAGE_TEST_SCENE_PROBE("sprite-masks", "renderer", &jage::renderer::probe_sprite_masks);
