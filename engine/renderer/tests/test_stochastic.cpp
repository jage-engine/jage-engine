// Stochastic sampling against visible tiling (manual 15, "Stochastic sampling"): the 100 m ground, the cells' view, no seam at cell borders.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/texture.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace rn = jage::renderer;
namespace ecs = jage::ecs;

namespace {
constexpr std::uint32_t kWidth = 320, kHeight = 180, kSeamWidth = 640, kSeamHeight = 360;
constexpr const char* kTexture = "stochastic/ground";

// A 256 x 256 grey of whole sine periods (so it tiles) without an edge: a step between two pixels of one cell is the blend's, not the texture's
jage::assets::Image smooth_texture() {
    constexpr std::uint32_t kSide = 256;
    jage::assets::Image img;
    img.width = img.height = kSide; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(static_cast<std::size_t>(kSide) * kSide * 4);
    const float turn = 6.2831853f / static_cast<float>(kSide);
    for (std::uint32_t y = 0; y < kSide; ++y) for (std::uint32_t x = 0; x < kSide; ++x) {
        const float v = 0.5f + 0.2f * jage::core::detmath::sinf(turn * static_cast<float>(2 * x)) + 0.2f * jage::core::detmath::sinf(turn * static_cast<float>(x + 2 * y));
        const auto g = static_cast<std::uint8_t>(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f));
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * kSide + x) * 4;
        px[0] = px[1] = px[2] = g; px[3] = 255;
    }
    return img;
}
// A 64 x 64 checker of 4 x 4 squares, dark and light grey: its edges show which way a layer is stretched
jage::assets::Image checker_texture() {
    jage::assets::Image img;
    img.width = img.height = 64; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(64 * 64 * 4);
    for (std::uint32_t y = 0; y < 64; ++y) for (std::uint32_t x = 0; x < 64; ++x) {
        std::uint8_t* px = img.pixels.data() + (static_cast<std::size_t>(y) * 64 + x) * 4;
        px[0] = px[1] = px[2] = ((x / 16) + (y / 16)) % 2 == 0 ? 60 : 200; px[3] = 255;
    }
    return img;
}

struct Ground {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    ecs::World world;
    ecs::Entity camera{}, floor{}, sun{};
    std::uint32_t plain = 0, cells = 0, marked = 0, smooth_plain = 0, smooth_cells = 0;
    // the native device, or a GL class's device where the machine has OpenGL ES 3
    bool open(const char* name, jage::rhi::DeviceClass gl = jage::rhi::DeviceClass::None) {
        if (gl != jage::rhi::DeviceClass::None) {
            jage::rhi::DeviceDesc dd;
            dd.name = name;
            dev = jage::test::create_gles_device(dd, gl, "stochastic sampling");
            if (dev == nullptr) return false;
        } else {
            dev = jage::test::try_create_native_device(name, true);
            if (!jage::test::require_graphics_device(dev != nullptr, "stochastic sampling")) return false;
        }
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) { std::printf("    renderer: %s\n", error.c_str()); JAGE_CHECK(false); return false; }
        renderer->bind_mesh(25700, renderer->meshes().add_primitive("test/stochastic-ground", rn::make_plane(100.0f, 4)));
        // the plane's uv runs 0 to 4: 12.5 repeats a unit put one 2 m texture repeat on the 100 m ground
        rn::MaterialAsset ground;
        ground.shader = "Lit";
        ground.surface.smoothness = 0.2f;
        ground.surface.base_map_st = {12.5f, 12.5f, 0, 0};
        ground.textures["_BaseMap"] = kTexture;
        const rn::MaterialTextureLoader load = [](const std::string& reference, jage::assets::Image& out) {
            if (reference != kTexture) return false;
            out = rn::stochastic_ground_texture();
            return true;
        };
        std::vector<std::string> issues;
        plain = rn::add_material_asset(renderer->materials(), renderer->textures(), "0000000000025701", ground, load, issues);
        ground.surface.stochastic.enabled = true;
        cells = rn::add_material_asset(renderer->materials(), renderer->textures(), "0000000000025702", ground, load, issues);
        for (const std::string& issue : issues) std::printf("    %s\n", issue.c_str());
        JAGE_CHECK(issues.empty());
        // the same ground whose levels from 2 x 2 down are magenta: a pixel that reads them is a seam's mip jump
        std::vector<jage::assets::Image> mips = jage::assets::build_mips(rn::stochastic_ground_texture(), jage::assets::TextureRole::Color, 0);
        for (std::size_t level = 7; level < mips.size(); ++level)
            for (std::size_t i = 0; i < mips[level].pixels.size(); i += 4) { mips[level].pixels[i] = 255; mips[level].pixels[i + 1] = 0; mips[level].pixels[i + 2] = 255; }
        // the smooth grey, plain and through cells of one repeat with a band of 0.3
        ground.textures["_BaseMap"] = "stochastic/smooth";
        const rn::MaterialTextureLoader smooth = [](const std::string& reference, jage::assets::Image& out) {
            if (reference != "stochastic/smooth") return false;
            out = smooth_texture();
            return true;
        };
        ground.surface.stochastic.band = 0.3f;
        smooth_cells = rn::add_material_asset(renderer->materials(), renderer->textures(), "0000000000025705", ground, smooth, issues);
        ground.surface.stochastic.enabled = false;
        smooth_plain = rn::add_material_asset(renderer->materials(), renderer->textures(), "0000000000025704", ground, smooth, issues);
        ground.textures["_BaseMap"] = kTexture;
        ground.surface.stochastic = {};
        ground.surface.stochastic.enabled = true;
        JAGE_CHECK(issues.empty());
        const std::uint32_t texture = renderer->textures().add_mips("stochastic/ground-marked", mips);
        rn::GpuMaterial rec = ground.record();
        rec.base_map = texture;
        rec.sampler = renderer->textures().sampler();
        rec.stochastic[1] = rn::stochastic_mean_rgb_word(renderer->textures().mean(texture).rgba);
        marked = renderer->materials().add("0000000000025703", rec, "Lit", false, false);
        renderer->bind_material(25701, plain);
        renderer->bind_material(25702, cells);
        renderer->bind_material(25703, marked);
        renderer->bind_material(25704, smooth_plain);
        renderer->bind_material(25705, smooth_cells);
        const ecs::TypeId cam_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        camera = world.create(cam_t);
        world.get<rn::Camera>(camera)->clear_color = {0.55f, 0.70f, 0.95f, 1.0f};
        const ecs::TypeId light_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Light>()};
        sun = world.create(light_t);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-50, 30, 0);
        rn::Light* light = world.get<rn::Light>(sun);
        light->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*light, 1.5f);
        const ecs::TypeId mesh_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        floor = world.create(mesh_t);
        world.get<rn::MeshRenderer>(floor)->mesh.id = 25700;
        return true;
    }
    // the post's views: from 15 m over the near ground, from 80 m over the whole of it; the seam's from 3 m, where no pixel reads the last levels
    void view(float height, std::uint64_t material) {
        world.get<jage::scene::Transform>(camera)->position = {0, height, 40.0f};
        world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(height < 5.0f ? -20.0f : height < 40.0f ? -25.0f : -60.0f, 0, 0);
        world.get<rn::MeshRenderer>(floor)->material.id = material;
        world.advance_tick();
    }
    bool frame(std::uint32_t debug_view, std::vector<std::uint8_t>& out, std::uint32_t width = kWidth, std::uint32_t height = kHeight) {
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = width;
        s.height = height;
        s.shadows = false;
        s.environment_amortised = false;
        s.debug_view = debug_view;
        std::string error;
        bool ok = true;
        for (std::uint32_t f = 0; f <= renderer->still_frames(); ++f) ok = renderer->render_to_image(world, s, out, error) && ok;
        if (!ok) std::printf("    %s\n", error.c_str());
        return ok;
    }
};

// The backend's own file of a stem, held to the frame within two levels on Metal (its GPU families round apart) and four elsewhere
void compare_with_reference(const Ground& g, const char* stem, const std::vector<std::uint8_t>& frame) {
    const jage::rhi::Backend backend = g.dev->capabilities().backend;
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/" + stem + std::string(jage::rhi::reference_suffix(backend)) + ".rgba";
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(file, frame, ref, rn::owns_reference(backend))) {
        const std::size_t diff = jage::rhi::compare_reference(frame, ref, backend == jage::rhi::Backend::Metal ? 2 : 4);
        if (diff != 0) { std::printf("    %s: %zu bytes beyond the bound\n", file.c_str(), diff); jage::test::keep_actual(file, frame); }
        JAGE_CHECK(diff == 0);
    }
}

// red and blue both above twice the green: the magenta levels, which no blend of the ground's own colours reaches
bool magenta(const std::vector<std::uint8_t>& px, std::size_t i) { return px[i] > 2 * px[i + 1] && px[i + 2] > 2 * px[i + 1]; }
double luma(const std::vector<std::uint8_t>& px, std::size_t i) { return 0.2126 * px[i] + 0.7152 * px[i + 1] + 0.0722 * px[i + 2]; }
bool same_cell(const std::vector<std::uint8_t>& cells, std::size_t a, std::size_t b) { return cells[a] == cells[b] && cells[a + 1] == cells[b + 1] && cells[a + 2] == cells[b + 2]; }

// The near half of the frame: pixels at a cell border (a neighbour lies in another cell) and inside cells, and how many read a magenta level
struct Seams { std::size_t border = 0, inside = 0, border_marked = 0, inside_marked = 0; };
Seams seams(const std::vector<std::uint8_t>& lit, const std::vector<std::uint8_t>& cells) {
    Seams s;
    for (std::uint32_t y = kSeamHeight / 2; y + 1 < kSeamHeight; ++y)
        for (std::uint32_t x = 1; x + 1 < kSeamWidth; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kSeamWidth + x) * 4, row = static_cast<std::size_t>(kSeamWidth) * 4;
            const bool border = !same_cell(cells, i, i + 4) || !same_cell(cells, i, i - 4) || !same_cell(cells, i, i + row) || !same_cell(cells, i, i - row);
            (border ? s.border : s.inside) += 1;
            if (magenta(lit, i)) (border ? s.border_marked : s.inside_marked) += 1;
        }
    return s;
}
}  // namespace

JAGE_TEST(urpshadersgpu, stochastic_sampling_breaks_the_repeat_of_a_2_m_texture_on_100_m_of_ground_from_15_and_80_m) {
    const jage::test::QuietDevices quiet;
    Ground g;
    if (!g.open("stochastic-ground")) return;
    JAGE_CHECK((rn::lit_material_bits(*g.renderer->materials().record(g.cells)) & rn::kLitStochastic) != 0);
    JAGE_CHECK((rn::lit_material_bits(*g.renderer->materials().record(g.plain)) & rn::kLitStochastic) == 0);
    for (const auto& [height, stem] : {std::pair{15.0f, "stochastic-ground-15m"}, std::pair{80.0f, "stochastic-ground-80m"}}) {
        std::vector<std::uint8_t> tiled, broken, again;
        g.view(height, 25701);
        JAGE_CHECK(g.frame(0, tiled));
        g.view(height, 25702);
        JAGE_CHECK(g.frame(0, broken));
        JAGE_CHECK(g.frame(0, again));
        // the same ground, its mean kept: the cells move the texture, not its brightness
        double plain_sum = 0, cells_sum = 0;
        std::size_t moved = 0;
        for (std::size_t i = 0; i < tiled.size(); i += 4) {
            plain_sum += luma(tiled, i);
            cells_sum += luma(broken, i);
            if (tiled[i] != broken[i] || tiled[i + 1] != broken[i + 1] || tiled[i + 2] != broken[i + 2]) ++moved;
        }
        const double pixels = static_cast<double>(tiled.size() / 4);
        std::printf("    %.0f m: %zu of %.0f pixels differ from plain tiling, mean luma %.2f plain, %.2f stochastic\n", static_cast<double>(height), moved, pixels, plain_sum / pixels, cells_sum / pixels);
        JAGE_CHECK(static_cast<double>(moved) > 0.3 * pixels);
        JAGE_CHECK(std::fabs(plain_sum - cells_sum) / pixels < 2.0);
        JAGE_CHECK(broken == again);
        compare_with_reference(g, stem, broken);
    }
    std::vector<std::uint8_t> cells_view;
    g.view(15.0f, 25702);
    JAGE_CHECK(g.frame(rn::kStochasticDebugView, cells_view));
    compare_with_reference(g, "stochastic-cells", cells_view);
}

JAGE_TEST(urpshadersgpu, stochastic_sampling_draws_no_line_at_the_cell_borders) {
    const jage::test::QuietDevices quiet;
    Ground g;
    if (!g.open("stochastic-seam")) return;
    g.view(3.0f, 25703);
    std::vector<std::uint8_t> lit, cells;
    JAGE_CHECK(g.frame(0, lit, kSeamWidth, kSeamHeight));
    JAGE_CHECK(g.frame(rn::kStochasticDebugView, cells, kSeamWidth, kSeamHeight));
    const Seams s = seams(lit, cells);
    const double border = static_cast<double>(s.border_marked) / static_cast<double>(std::max<std::size_t>(s.border, 1)), inside = static_cast<double>(s.inside_marked) / static_cast<double>(std::max<std::size_t>(s.inside, 1));
    std::printf("    near half: %zu of %zu border pixels and %zu of %zu inside pixels read the magenta levels (%.3f %% and %.3f %%)\n", s.border_marked, s.border, s.inside_marked, s.inside, border * 100.0, inside * 100.0);
    JAGE_CHECK(s.border > 1000 && s.inside > 10000);
    // a seam is a line of pixels whose quad spans two cells and so reads the last levels: magenta on the borders, not inside
    JAGE_CHECK(border <= inside + 0.002);
}

// The step of luma between two neighbours (right and down) of the near half: the largest of all pairs, or of the pairs inside one cell
struct Steps { double largest = 0; std::size_t pairs = 0, over = 0; };
Steps near_steps(const std::vector<std::uint8_t>& lit, const std::vector<std::uint8_t>* cells, double bound) {
    Steps s;
    const std::size_t row = static_cast<std::size_t>(kSeamWidth) * 4;
    for (std::uint32_t y = kSeamHeight / 2; y + 1 < kSeamHeight; ++y)
        for (std::uint32_t x = 0; x + 1 < kSeamWidth; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kSeamWidth + x) * 4;
            for (const std::size_t j : {i + 4, i + row}) {
                if (cells != nullptr && !same_cell(*cells, i, j)) continue;
                const double step = std::fabs(luma(lit, i) - luma(lit, j));
                ++s.pairs;
                s.largest = std::max(s.largest, step);
                if (step > bound) ++s.over;
            }
        }
    return s;
}

// The blend's weights reach 0 before a cell leaves the blended set: no step of content inside a cell, near its Voronoi vertices
// either, where the second and third nearest feature points trade places; a smooth grey from 3 m, each pixel pair of one cell
JAGE_TEST(urpshadersgpu, stochastic_sampling_steps_no_content_inside_a_cell_near_its_voronoi_vertices) {
    const jage::test::QuietDevices quiet;
    Ground g;
    if (!g.open("stochastic-vertices")) return;
    std::vector<std::uint8_t> plain, lit, cells;
    g.view(3.0f, 25704);
    JAGE_CHECK(g.frame(0, plain, kSeamWidth, kSeamHeight));
    g.view(3.0f, 25705);
    JAGE_CHECK(g.frame(0, lit, kSeamWidth, kSeamHeight));
    JAGE_CHECK(g.frame(rn::kStochasticDebugView, cells, kSeamWidth, kSeamHeight));
    // the plain tiling's largest step is the texture's own slope at the pixel's footprint; the variance-preserving norm (up to the
    // square root of 2 where both reads slope alike) and the band's own slope may add as much again, a jump of content adds more
    const Steps tiled = near_steps(plain, nullptr, 0);
    const double bound = 2.0 * tiled.largest + 2.0;
    const Steps inside = near_steps(lit, &cells, bound);
    std::printf("    near half: plain tiling's largest step %.2f over %zu pairs; inside cells %.2f over %zu pairs, %zu above %.2f\n", tiled.largest, tiled.pairs, inside.largest, inside.pairs, inside.over, bound);
    JAGE_CHECK(tiled.pairs > 100000 && inside.pairs > 100000);
    JAGE_CHECK(inside.over == 0);
}

namespace {
// Terrain Lit plain and through quarter-turned cells, 40 m seen from 16 m: layer 0 grey at 4 m, layer 1 the checker at 2 m by 8 m.
bool add_terrain(Ground& g) {
    std::map<std::string, jage::assets::Image> images;
    images["grey"] = [] { jage::assets::Image i; i.width = i.height = 16; i.format = jage::assets::PixelFormat::RGBA8; i.srgb = true; i.pixels.assign(16 * 16 * 4, 128); return i; }();
    images["checker"] = checker_texture();
    images["control"] = [] { jage::assets::Image c; c.width = c.height = 4; c.pixels.assign(64, 0); for (std::size_t p = 0; p < 64; p += 4) c.pixels[p + 1] = 255; return c; }();
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    rn::MaterialAsset t;
    t.shader = "TerrainLit";
    t.terrain.terrain_size = {40, 40};
    for (int i = 0; i < 2; ++i) { rn::TerrainLayerProperties l; l.smoothness = 0; t.terrain.layers.push_back(l); }
    t.terrain.layers[0].tile_size = {4, 4};
    t.terrain.layers[1].tile_size = {2, 8};
    t.textures["_Splat0"] = "grey";
    t.textures["_Splat1"] = "checker";
    t.textures["_Control"] = "control";
    std::vector<std::string> issues;
    const std::uint32_t plain = rn::add_material_asset(g.renderer->materials(), g.renderer->textures(), "0000000000025711", t, load, issues);
    t.terrain.stochastic.enabled = true;
    t.terrain.stochastic.rotation = rn::StochasticRotation::Quarter;
    const std::uint32_t cells = rn::add_material_asset(g.renderer->materials(), g.renderer->textures(), "0000000000025712", t, load, issues);
    for (const std::string& issue : issues) std::printf("    %s\n", issue.c_str());
    JAGE_CHECK(issues.empty());
    JAGE_CHECK((g.renderer->materials().record(cells)->variant & rn::kLitStochastic) != 0 && (g.renderer->materials().record(plain)->variant & rn::kLitStochastic) == 0);
    g.renderer->bind_mesh(25710, g.renderer->meshes().add_primitive("test/stochastic-terrain", rn::make_terrain_mesh(40, 40, 8, 0)));
    g.renderer->bind_material(25711, plain);
    g.renderer->bind_material(25712, cells);
    return issues.empty();
}
// the terrain from 16 m straight above it, drawn with one of its two materials
void terrain_view(Ground& g, std::uint64_t material) {
    g.world.get<rn::MeshRenderer>(g.floor)->mesh.id = 25710;
    g.world.get<rn::MeshRenderer>(g.floor)->material.id = material;
    g.world.get<jage::scene::Transform>(g.camera)->position = {0, 16, 0};
    g.world.get<jage::scene::Transform>(g.camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    g.world.advance_tick();
}
// pixels whose colour differs between two frames, and each frame's mean luma
std::size_t moved_pixels(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    std::size_t moved = 0;
    for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) if (a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2]) ++moved;
    return moved;
}
double mean_luma(const std::vector<std::uint8_t>& px) {
    double sum = 0;
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) sum += luma(px, i);
    return px.empty() ? 0.0 : sum / static_cast<double>(px.size() / 4);
}
}  // namespace

// Terrain Lit's cells form: a layer stretched 2 m by 8 m stays stretched along the world's axes in every cell, quarter turns
// included; the cells move the checker, keep its mean and show in debug view 27
JAGE_TEST(urpshadersgpu, terrain_lit_stochastic_keeps_each_layers_stretch_along_the_world_axes) {
    const jage::test::QuietDevices quiet;
    Ground g;
    if (!g.open("stochastic-terrain")) return;
    if (!add_terrain(g)) return;
    std::vector<std::uint8_t> frames[2], cell_view;
    for (const std::uint64_t material : {std::uint64_t{25711}, std::uint64_t{25712}}) {
        terrain_view(g, material);
        JAGE_CHECK(g.frame(0, frames[material == 25712 ? 1 : 0]));
    }
    JAGE_CHECK(g.frame(rn::kStochasticDebugView, cell_view));
    // edges met walking along x and along z: the checker's squares are 0.5 m along x and 2 m along z
    double ratio[2] = {0, 0}, mean[2] = {0, 0};
    std::size_t moved = 0;
    for (int f = 0; f < 2; ++f) {
        const std::vector<std::uint8_t>& px = frames[f];
        std::size_t along_x = 0, along_z = 0;
        for (std::uint32_t y = 0; y + 1 < kHeight; ++y)
            for (std::uint32_t x = 0; x + 1 < kWidth; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * kWidth + x) * 4;
                mean[f] += luma(px, i);
                if (std::fabs(luma(px, i) - luma(px, i + 4)) > 25.0) ++along_x;
                if (std::fabs(luma(px, i) - luma(px, i + static_cast<std::size_t>(kWidth) * 4)) > 25.0) ++along_z;
                if (f == 1 && (px[i] != frames[0][i] || px[i + 1] != frames[0][i + 1] || px[i + 2] != frames[0][i + 2])) ++moved;
            }
        ratio[f] = static_cast<double>(along_x) / static_cast<double>(std::max<std::size_t>(along_z, 1));
        mean[f] /= static_cast<double>((kWidth - 1) * (kHeight - 1));
    }
    std::vector<std::uint32_t> colours;
    for (std::size_t i = 0; i < cell_view.size(); i += 4) colours.push_back(static_cast<std::uint32_t>(cell_view[i]) | (static_cast<std::uint32_t>(cell_view[i + 1]) << 8) | (static_cast<std::uint32_t>(cell_view[i + 2]) << 16));
    std::sort(colours.begin(), colours.end());
    const std::size_t distinct = static_cast<std::size_t>(std::unique(colours.begin(), colours.end()) - colours.begin());
    std::printf("    edges along x per edge along z: plain %.2f, cells %.2f; mean luma %.2f and %.2f; %zu pixels moved, %zu cell colours\n", ratio[0], ratio[1], mean[0], mean[1], moved, distinct);
    JAGE_CHECK(ratio[0] > 2.5);
    JAGE_CHECK(ratio[1] > 0.75 * ratio[0]);
    JAGE_CHECK(std::fabs(mean[0] - mean[1]) < 3.0);
    JAGE_CHECK(moved > kWidth * kHeight / 4);
    JAGE_CHECK(distinct >= 8);
}

// Terrain Lit's layer whose normal map leans 6 degrees as a whole: seen from straight above every cell has one brightness
JAGE_TEST(urpshadersgpu, terrain_lit_cells_take_a_normal_maps_lean_out) {
    const jage::test::QuietDevices quiet;
    Ground g;
    if (!g.open("stochastic-lean")) return;
    const rn::MaterialTextureLoader load = [](const std::string& ref, jage::assets::Image& img) {
        const bool lean = ref == "lean";
        if (!lean && ref != "grey" && ref != "control") return false;
        img.width = img.height = 16; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = ref == "grey";
        img.pixels.assign(16 * 16 * 4, lean ? 255 : 128);
        for (std::size_t p = 0; p < img.pixels.size(); p += 4) {
            if (lean) { img.pixels[p] = 141; img.pixels[p + 1] = 128; }
            else if (ref == "control") { img.pixels[p] = 255; img.pixels[p + 1] = img.pixels[p + 2] = img.pixels[p + 3] = 0; }
        }
        return true;
    };
    rn::MaterialAsset t;
    t.shader = "TerrainLit";
    t.terrain.terrain_size = {40, 40};
    rn::TerrainLayerProperties l;
    l.smoothness = 0;
    l.tile_size = {4, 4};
    t.terrain.layers.push_back(l);
    t.textures["_Splat0"] = "grey";
    t.textures["_Normal0"] = "lean";
    t.textures["_Control"] = "control";
    t.terrain.stochastic.enabled = true;
    std::vector<std::string> issues;
    g.renderer->bind_mesh(25710, g.renderer->meshes().add_primitive("test/stochastic-terrain", rn::make_terrain_mesh(40, 40, 8, 0)));
    g.renderer->bind_material(25713, rn::add_material_asset(g.renderer->materials(), g.renderer->textures(), "0000000000025713", t, load, issues));
    JAGE_CHECK(issues.empty());
    std::vector<std::uint8_t> px;
    terrain_view(g, 25713);
    JAGE_CHECK(g.frame(0, px));
    int low = 255, high = 0;
    for (std::uint32_t y = kHeight / 4; y < kHeight * 3 / 4; ++y)
        for (std::uint32_t x = kWidth / 4; x < kWidth * 3 / 4; ++x) {
            const int green = px[(static_cast<std::size_t>(y) * kWidth + x) * 4 + 1];
            low = std::min(low, green); high = std::max(high, green);
        }
    std::printf("    green %d to %d over the middle of the view\n", low, high);
    JAGE_CHECK(low > 20 && high - low <= 4);
}

// A bumpy map of two channels that leans 6.7 degrees as a whole: the layer's word takes the whole lean out, not the 5.7 its mean xy alone give
JAGE_TEST(urpshadersgpu, a_two_channel_normal_maps_mean_holds_its_z) {
    const jage::test::QuietDevices quiet;
    Ground g;
    if (!g.open("stochastic-two-channels")) return;
    jage::assets::Image img;
    img.width = img.height = 16; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = false;
    img.pixels.assign(16 * 16 * 4, 128);
    for (std::size_t y = 0; y < 16; ++y) for (std::size_t x = 0; x < 16; ++x) img.pixels[(y * 16 + x) * 4] = (x / 4 + y / 4) % 2 == 0 ? 204 : 77;  // x 0.6 and -0.4 in whole blocks
    jage::assets::TextureBlob blob;
    blob.format = jage::rhi::Format::BC5Unorm;
    blob.width = blob.height = 16;
    blob.faces = 1;
    blob.mips.resize(1);
    blob.mips[0].width = blob.mips[0].height = 16;
    std::string error;
    JAGE_CHECK(jage::assets::encode_texture(img, jage::assets::TextureRole::Normal, blob.format, 1, blob.mips[0].bytes, error));
    const std::uint32_t index = g.renderer->textures().add_encoded_array("test/two-channel-lean", std::span<const jage::assets::TextureBlob>(&blob, 1));
    const rn::TextureMean mean = g.renderer->textures().mean(index);
    const auto word = static_cast<std::uint32_t>(rn::stochastic_layer_word(mean.rgba, 1)) - 1u;
    const float lean = (static_cast<float>(word & 4095u) - 2047.0f) / 2047.0f;
    std::printf("    mean z %.3f, lean %.4f\n", static_cast<double>(mean.rgba[2] * 2 - 1), static_cast<double>(lean));
    JAGE_CHECK(index != 0 && mean.known && std::fabs(mean.rgba[2] * 2 - 1 - 0.858f) < 0.01f && std::fabs(lean - 0.116f) < 0.006f);
}

namespace {
constexpr float kDegree = 0.0174532925f;
// A 64 x 64 normal map whose mean direction leans by `degrees` towards +x, with bumps of whole periods of 8 texels around it
jage::assets::Image leaning_normals(float degrees, float bump) {
    jage::assets::Image img;
    img.width = img.height = 64; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = false;
    img.pixels.assign(64 * 64 * 4, 255);
    const float up = std::cos(degrees * kDegree), lean = std::sin(degrees * kDegree);
    for (std::uint32_t y = 0; y < 64; ++y) for (std::uint32_t x = 0; x < 64; ++x) {
        const float bx = bump * jage::core::detmath::sinf(6.2831853f * (static_cast<float>(x) + 0.5f) / 8.0f), by = bump * jage::core::detmath::sinf(6.2831853f * (static_cast<float>(y) + 0.5f) / 8.0f);
        const float bz = std::sqrt(1.0f - bx * bx - by * by), n[3] = {bx * up + bz * lean, by, bz * up - bx * lean};
        for (std::size_t c = 0; c < 3; ++c) img.pixels[(static_cast<std::size_t>(y) * 64 + x) * 4 + c] = static_cast<std::uint8_t>(std::clamp((n[c] * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
    }
    return img;
}
const rn::MaterialTextureLoader kLeaningMaps = [](const std::string& reference, jage::assets::Image& out) {
    if (reference == "lean/bumpy") out = leaning_normals(10, 0.2f);
    else if (reference == "lean/level") out = leaning_normals(0, 0.2f);
    else if (reference == "lean/smooth") out = leaning_normals(10, 0);
    else if (reference == "lean/flat") out = leaning_normals(0, 0);
    else return false;
    return true;
};
// imported as normal maps, so each holds its full chain, whose last level is the node's mean
const rn::MaterialTextureImportLoader kLeaningImports = [](const std::string& reference, rn::MaterialTextureImport& out) {
    out.normal_map = reference.starts_with("lean/");
    return out.normal_map;
};
// a lit graph whose normal is its map through the Stochastic Sample node, the texture's last level its mean
std::uint32_t leaning_graph(Ground& g, const std::string& map, std::vector<std::string>& issues) {
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    sg::Graph graph = sg::new_graph("stochastic-lean", sg::TargetMaterial::Lit);
    std::string property, texture, sample, error;
    const auto block = [&](std::string_view descriptor) {
        for (const std::string& b : graph.fragment_blocks) if (const auto* n = graph.find_node(b); n != nullptr && n->setting("descriptor") == descriptor) return b;
        std::string id;
        JAGE_CHECK(sg::add_block(graph, descriptor, id, error));
        return id;
    };
    const auto grey = [](std::initializer_list<float> list) { json::Array a; for (const float f : list) a.push_back(sg::float_value(f)); return json::Value(std::move(a)); };
    JAGE_CHECK(sg::add_property(graph, "texture2d", "NormalMap", "_NormalMap", property, error));
    json::Object of, how;
    of.emplace_back("property", json::Value(property));
    how.emplace_back("type", json::Value("normal"));
    JAGE_CHECK(sg::add_node(graph, "Property", 0, 0, json::Value(std::move(of)), texture, error) && sg::add_node(graph, "StochasticSample", 0, 0, json::Value(std::move(how)), sample, error));
    JAGE_CHECK(sg::connect(graph, texture, 0, sample, 1, error) && sg::connect(graph, sample, 0, block("SurfaceDescription.NormalTS"), 0, error));
    JAGE_CHECK(sg::set_input(graph, block("SurfaceDescription.BaseColor"), 0, grey({0.5f, 0.5f, 0.5f}), error) && sg::set_input(graph, block("SurfaceDescription.Smoothness"), 0, grey({0.0f}), error));
    if (!error.empty()) std::printf("    graph: %s\n", error.c_str());
    const std::string key = "stochastic-lean/" + map;
    json::Value material = sg::default_material(graph, key, key);
    json::Object maps;
    maps.emplace_back("_NormalMap", json::Value(map));
    material.set("textures", json::Value(std::move(maps)));
    return rn::add_graph_material(g.renderer->materials(), g.renderer->textures(), key, graph, key, material, kLeaningMaps, sg::GenerateOptions{}, issues, kLeaningImports);
}
// Debug view 2's world normals as directions, summed over the whole frame and over each cell of debug view 27
struct Tilt { double x = 0, y = 0, z = 0, bumps = 0; std::size_t pixels = 0; double degrees() const { return std::atan2(std::hypot(x, z), y) / static_cast<double>(kDegree); } };
struct Tilts { Tilt all; std::vector<Tilt> cells; double worst = 0; };
Tilts measure_tilts(const std::vector<std::uint8_t>& normals, const std::vector<std::uint8_t>& cells) {
    Tilts out;
    std::map<std::uint32_t, Tilt> by_cell;
    const auto direction = [](std::uint8_t v) { const double s = static_cast<double>(v) / 255.0; return 2.0 * (s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4)) - 1.0; };
    for (std::size_t i = 0; i + 3 < normals.size() && i + 3 < cells.size(); i += 4) {
        const double x = direction(normals[i]), y = direction(normals[i + 1]), z = direction(normals[i + 2]);
        for (Tilt* t : {&out.all, &by_cell[static_cast<std::uint32_t>(cells[i]) | (static_cast<std::uint32_t>(cells[i + 1]) << 8) | (static_cast<std::uint32_t>(cells[i + 2]) << 16)]}) {
            t->x += x; t->y += y; t->z += z; t->bumps += x * x + z * z; ++t->pixels;
        }
    }
    for (const auto& [colour, t] : by_cell) if (t.pixels >= 2000) { out.cells.push_back(t); out.worst = std::max(out.worst, t.degrees()); }
    return out;
}
}  // namespace

// Bug: Lit, Lit/GroundSplat and the graph's node turned a normal map's own lean with every cell. Each cell's mean normal stands upright
// now, the bumps stay, and under a sun 8 degrees up a map without bumps lights every cell alike; plain tiling keeps the lean.
JAGE_TEST(urpshadersgpu, lit_ground_splat_and_graph_cells_take_a_normal_maps_lean_out) {
    const jage::test::QuietDevices quiet;
    Ground g;
    if (!g.open("stochastic-lean-lit")) return;
    // 24 m of ground, the texture's repeat 2 m, grey in the vertices for the ground splat without weights
    jage::assets::MeshPrimitive plane = rn::make_plane(24, 1);
    for (auto& uv : plane.uv0) { uv.x *= 3; uv.y *= 3; }
    plane.colors.assign(plane.positions.size(), {0.5f, 0.5f, 0.5f, 1});
    g.renderer->bind_mesh(25720, g.renderer->meshes().add_primitive("test/stochastic-lean", plane));
    g.world.get<rn::MeshRenderer>(g.floor)->mesh.id = 25720;
    std::vector<std::string> issues;
    std::uint64_t next = 25721;
    enum class Kind { Lit, Splat, Graph };
    const auto add = [&](Kind kind, const std::string& map, bool cells) {
        const std::uint64_t id = next++;
        rn::MaterialAsset a;
        a.shader = "Lit";
        a.surface.base_color = {0.5f, 0.5f, 0.5f, 1};
        a.surface.smoothness = 0;
        a.surface.ground_splat = kind == Kind::Splat;
        a.surface.stochastic.enabled = cells;
        a.textures["_BumpMap"] = map;
        g.renderer->bind_material(id, kind == Kind::Graph ? leaning_graph(g, map, issues) : rn::add_material_asset(g.renderer->materials(), g.renderer->textures(), "00000000000" + std::to_string(id), a, kLeaningMaps, issues, {}, kLeaningImports));
        return id;
    };
    const auto draw = [&](std::uint64_t material, std::uint32_t view, std::uint32_t width, std::uint32_t height) {
        g.world.get<rn::MeshRenderer>(g.floor)->material.id = material;
        g.world.get<jage::scene::Transform>(g.camera)->position = {0, 10, 0};
        g.world.get<jage::scene::Transform>(g.camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        g.world.get<jage::scene::Transform>(g.sun)->rotation = rn::quat_from_euler_degrees(-8, 30, 0);
        g.world.advance_tick();
        std::vector<std::uint8_t> px;
        JAGE_CHECK(g.frame(view, px, width, height));
        return px;
    };
    // the map's own mean, from its texels
    const jage::assets::Image texels = leaning_normals(10, 0.2f);
    double own[3] = {0, 0, 0};
    for (std::size_t i = 0; i < texels.pixels.size(); ++i) if (i % 4 != 3) own[i % 4] += static_cast<double>(texels.pixels[i]) / 127.5 - 1.0;
    const double own_lean = std::atan2(std::hypot(own[0], own[1]), own[2]) / static_cast<double>(kDegree);
    const std::uint64_t lit = add(Kind::Lit, "lean/bumpy", true);
    const std::vector<std::uint8_t> cells = draw(lit, rn::kStochasticDebugView, kSeamWidth, kSeamHeight);
    const Tilts tiled = measure_tilts(draw(add(Kind::Lit, "lean/bumpy", false), 2, kSeamWidth, kSeamHeight), cells);
    std::printf("    the map leans %.2f degrees, plain tiling %.2f\n", own_lean, tiled.all.degrees());
    JAGE_CHECK(std::fabs(own_lean - 10) < 0.2 && std::fabs(tiled.all.degrees() - own_lean) < 0.7);
    for (const Kind kind : {Kind::Lit, Kind::Splat, Kind::Graph}) {
        const char* const name = kind == Kind::Lit ? "Lit" : kind == Kind::Splat ? "Lit/GroundSplat" : "the graph's node";
        const Tilts leaning = measure_tilts(draw(kind == Kind::Lit ? lit : add(kind, "lean/bumpy", true), 2, kSeamWidth, kSeamHeight), cells);
        const Tilts level = measure_tilts(draw(add(kind, "lean/level", true), 2, kSeamWidth, kSeamHeight), cells);
        const double kept = std::sqrt(leaning.all.bumps / std::max(level.all.bumps, 1e-9));
        // the smooth maps under the low sun, the middle of the view: the darkest and the brightest green
        int low[2] = {255, 255}, high[2] = {0, 0};
        for (const int leans : {0, 1}) {
            const std::vector<std::uint8_t> px = draw(add(kind, leans != 0 ? "lean/smooth" : "lean/flat", true), 0, kWidth, kHeight);
            for (std::uint32_t y = kHeight / 4; y < kHeight * 3 / 4; ++y) for (std::uint32_t x = kWidth / 4; x < kWidth * 3 / 4; ++x) {
                const int green = px[(static_cast<std::size_t>(y) * kWidth + x) * 4 + 1];
                low[leans] = std::min(low[leans], green); high[leans] = std::max(high[leans], green);
            }
        }
        std::printf("    %s: %zu cells, their mean normal %.2f degrees from upright, the furthest cell's %.2f; bumps %.3f of a level map's; green %d to %d, a level map's %d to %d\n", name, leaning.cells.size(),
                    leaning.all.degrees(), leaning.worst, kept, low[1], high[1], low[0], high[0]);
        JAGE_CHECK(leaning.cells.size() >= 20 && leaning.all.degrees() < 0.5 && leaning.worst < 1.5);
        JAGE_CHECK(std::fabs(kept - 1) < 0.05);
        JAGE_CHECK(low[0] > 20 && high[1] - low[1] <= high[0] - low[0] + 2 && std::abs(low[1] - low[0]) <= 2);
    }
    for (const std::string& issue : issues) std::printf("    %s\n", issue.c_str());
    JAGE_CHECK(issues.empty());
    // the record: a level map's word is the upright one, which leaves every normal's bits; a property block's map brings its own
    const std::uint64_t level_map = add(Kind::Lit, "lean/level", true);
    const auto record = [&](std::uint64_t id) {
        const rn::GpuMaterial* r = g.renderer->materials().record(g.renderer->materials().find("00000000000" + std::to_string(id)));
        JAGE_CHECK(r != nullptr);
        return r != nullptr ? *r : rn::GpuMaterial{};
    };
    rn::GpuMaterial swapped = record(lit);
    const rn::GpuMaterial stands = record(level_map);
    const float upright = rn::stochastic_layer_word(rn::kStochasticFlatNormal, 1);
    JAGE_CHECK(swapped.stochastic_lean > 0 && swapped.stochastic_lean != upright && stands.stochastic_lean == upright);
    rn::PropertyBlock swap;
    swap.set_texture("_BumpMap", g.renderer->textures().key_of(stands.bump_map));
    std::vector<std::string> unknown;
    swap.apply(swapped, g.renderer->textures(), unknown);
    JAGE_CHECK(unknown.empty() && swapped.bump_map == stands.bump_map && swapped.stochastic_lean == upright);
}

// The cells read only the plain tiling's textures, so they fit a GL class's units: Lit's ground and Terrain Lit's layers on the native
// device, gl31 and gl30 with no error, the terrain with its base map (manual 15, "Stochastic sampling")
JAGE_TEST(scene, stochastic_sampling_draws_within_the_texture_units_of_the_plain_tiling) {
    for (const jage::rhi::DeviceClass gl : {jage::rhi::DeviceClass::None, jage::rhi::DeviceClass::Gl31, jage::rhi::DeviceClass::Gl30}) {
        const jage::test::QuietDevices quiet;
        Ground g;
        if (!g.open("stochastic-units", gl)) continue;
        if (gl == jage::rhi::DeviceClass::None && g.dev->capabilities().backend == jage::rhi::Backend::Gles) continue;
        if (!add_terrain(g)) return;
        const std::uint64_t errors = jage::core::errors_emitted();
        std::vector<std::uint8_t> frames[4];
        g.view(15.0f, 25701);
        JAGE_CHECK(g.frame(0, frames[0]));
        g.view(15.0f, 25702);
        JAGE_CHECK(g.frame(0, frames[1]));
        terrain_view(g, 25711);
        JAGE_CHECK(g.frame(0, frames[2]));
        terrain_view(g, 25712);
        JAGE_CHECK(g.frame(0, frames[3]));
        const std::uint64_t emitted = jage::core::errors_emitted() - errors;
        const std::size_t ground_moved = moved_pixels(frames[0], frames[1]), terrain_moved = moved_pixels(frames[2], frames[3]);
        const double luma[4] = {mean_luma(frames[0]), mean_luma(frames[1]), mean_luma(frames[2]), mean_luma(frames[3])};
        const std::string_view name = gl == jage::rhi::DeviceClass::None ? std::string_view("native") : jage::rhi::device_class_name(gl);
        std::printf("    %.*s: %llu errors; ground %zu pixels moved, mean luma %.2f and %.2f; terrain %zu moved, %.2f and %.2f\n", static_cast<int>(name.size()), name.data(),
                    static_cast<unsigned long long>(emitted), ground_moved, luma[0], luma[1], terrain_moved, luma[2], luma[3]);
        JAGE_CHECK(emitted == 0);
        JAGE_CHECK(ground_moved > kWidth * kHeight / 4 && std::fabs(luma[0] - luma[1]) < 3.0);
        JAGE_CHECK(terrain_moved > kWidth * kHeight / 4 && std::fabs(luma[2] - luma[3]) < 3.0);
    }
}
