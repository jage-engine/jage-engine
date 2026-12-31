// Materials' own records in the extension buffer (manual chapter 15).
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/texture.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/shader_globals.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace rn = jage::renderer;
namespace as = jage::assets;

namespace {
std::unique_ptr<jage::rhi::Device> null_device() {
    jage::rhi::DeviceDesc dd;
    dd.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    return dev;
}
// a record of `size` bytes whose texture field 0 names its sampler field at byte 4
rn::MaterialRecord record_of(std::size_t size, std::uint8_t fill, std::uint32_t sampler) {
    rn::MaterialRecord r;
    r.bytes.assign(size, fill);
    r.textures = {0};
    r.samplers = {4};
    std::memset(r.bytes.data(), 0, 4);
    std::memcpy(r.bytes.data() + 4, &sampler, 4);
    return r;
}
std::uint32_t add(rn::MaterialStore& store, const char* key, const rn::MaterialRecord& r) {
    return store.add(key, rn::GpuMaterial{}, "Lit", false, false, rn::MaterialStore::kAnyWindow, {}, 0, &r);
}
}  // namespace

// a re-added material rewrites its extension slot in place; a record of another size frees the slot and compacts
JAGE_TEST(materials, a_re_added_material_keeps_its_extension_slot) {
    const std::unique_ptr<jage::rhi::Device> dev = null_device();
    if (!dev) return;
    rn::MaterialStore store(*dev);
    const rn::MaterialRecord large = record_of(200, 1, 0), small = record_of(48, 2, 0);
    const auto slot = [](const rn::MaterialRecord& r) { return (r.bytes.size() + 15u) & ~std::size_t{15u}; };
    const auto holds = [&](std::uint32_t index, const rn::MaterialRecord& r) {
        const std::uint32_t at = store.record(index)->extension;
        const std::span<const std::uint8_t> ext = store.extensions();
        return at + r.bytes.size() <= ext.size() && std::memcmp(r.bytes.data() + 8, ext.data() + at + 8, r.bytes.size() - 8) == 0;
    };
    const std::uint32_t first = add(store, "first", large), second = add(store, "second", small);
    const std::size_t size = store.extensions().size();
    const std::uint32_t at = store.record(first)->extension;
    JAGE_CHECK(size == slot(large) + slot(small) && holds(first, large) && holds(second, small));
    for (int i = 0; i < 5; ++i) JAGE_CHECK(add(store, "first", large) == first && store.extensions().size() == size && store.record(first)->extension == at);
    const rn::MaterialRecord changed = record_of(200, 3, 0);
    JAGE_CHECK(add(store, "first", changed) == first && store.extensions().size() == size && store.record(first)->extension == at && holds(first, changed) && holds(second, small));
    // a smaller record under the key: the old slot leaves, the second material's record moves up
    JAGE_CHECK(add(store, "first", small) == first && store.extensions().size() == 2 * slot(small) && holds(first, small) && holds(second, small) && store.record(second)->extension == 0);
}

// a record's sampler field follows its texture's state when the project's quality rule re-makes the samplers; the cache keeps one a state
JAGE_TEST(materials, a_records_sampler_field_follows_its_textures_state_through_the_anisotropy_rule) {
    const std::unique_ptr<jage::rhi::Device> dev = null_device();
    if (!dev) return;
    rn::TextureStore textures(*dev);
    rn::MaterialStore store(*dev);
    as::SamplerSettings clamp, trilinear;
    clamp.wrap_u = clamp.wrap_v = clamp.wrap_w = as::TextureWrap::Clamp;
    trilinear.filter = as::TextureFilter::Trilinear;
    trilinear.aniso = 8;
    const std::uint32_t a = add(store, "a", record_of(32, 0, textures.material_sampler(clamp))), b = add(store, "b", record_of(32, 0, textures.material_sampler(trilinear)));
    const auto field = [&](std::uint32_t material) { std::uint32_t v = 0; std::memcpy(&v, store.extensions().data() + store.record(material)->extension + 4, 4); return v; };
    const auto follows = [&] { return field(a) == textures.material_sampler(clamp) && field(b) == textures.material_sampler(trilinear) && field(a) != field(b); };
    JAGE_CHECK(follows() && textures.refused_samplers() == 0);
    const std::size_t made = textures.material_sampler_count();
    const std::uint32_t enabled = textures.material_sampler(trilinear);
    store.remap_samplers(textures.set_anisotropic_filtering(as::AnisotropicFiltering::ForceEnable, store.sampler_indices()));
    JAGE_CHECK(textures.material_sampler(trilinear) != enabled && follows());
    JAGE_CHECK(rn::material_sampler_desc(trilinear, as::AnisotropicFiltering::ForceEnable).max_anisotropy == 9.0f && rn::material_sampler_desc(clamp, as::AnisotropicFiltering::ForceEnable).max_anisotropy == 9.0f);
    // the mip 0 rule reads the top level alone, the bias rule leaves the texture's own bias out
    trilinear.mip_bias = 0.5f;
    rn::MaterialSamplerRule rule;
    JAGE_CHECK(rn::material_sampler_desc(trilinear, rule).mip_lod_bias == 0.5f && rn::material_sampler_desc(trilinear, rule).lod_max > 0.0f);
    rule.mip0 = true;
    rule.lod_bias = false;
    JAGE_CHECK(rn::material_sampler_desc(trilinear, rule).mip_lod_bias == 0.0f && rn::material_sampler_desc(trilinear, rule).lod_max == 0.0f && rn::material_sampler_desc(trilinear, rule).max_anisotropy == 1.0f);
    trilinear.mip_bias = 0.0f;
    for (int i = 0; i < 10; ++i) store.remap_samplers(textures.set_anisotropic_filtering(i % 2 == 0 ? as::AnisotropicFiltering::Disable : as::AnisotropicFiltering::Enable, store.sampler_indices()));
    JAGE_CHECK(textures.material_sampler_count() <= made && follows());
}

// The default a graph gives a global texture comes back with a sampler of the rule that holds then, whatever stood there meanwhile
JAGE_TEST(materials, a_global_textures_default_follows_a_sampler_rule_change) {
    const std::unique_ptr<jage::rhi::Device> dev = null_device();
    if (!dev) return;
    rn::TextureStore textures(*dev);
    rn::MaterialStore store(*dev);
    as::SamplerSettings state;
    state.filter = as::TextureFilter::Trilinear;
    state.aniso = 8;
    std::array<std::uint32_t, 12> own{}, other{};
    own[0] = other[0] = textures.white();
    own[1] = textures.material_sampler(state);
    other[1] = textures.sampler();
    (void)store.global_slot("_Shared", 3, own);
    store.mark_global_texture("_Shared");
    for (int i = 0; i < 4; ++i) {
        const std::uint32_t before = textures.material_sampler(state);
        store.set_global("_Shared", other);
        store.remap_samplers(textures.set_anisotropic_filtering(i % 2 == 0 ? as::AnisotropicFiltering::ForceEnable : as::AnisotropicFiltering::Enable, store.sampler_indices()));
        store.clear_global("_Shared");
        const std::uint32_t now = store.global_words("_Shared")[1];
        JAGE_CHECK(now == textures.material_sampler(state) && now != before);
    }
    JAGE_CHECK(textures.material_sampler_count() == 1);
}

// On texture slots a material reads a global texture through words of its own
JAGE_TEST(materials, a_materials_own_words_of_a_global_texture_follow_a_sampler_rule_change) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_gles_device(jage::rhi::DeviceClass::Gl31, "a material's own words of a global texture");
    if (!dev) return;
    rn::TextureStore textures(*dev);
    rn::MaterialStore store(*dev);
    store.set_sampler_source(&textures);
    as::SamplerSettings state;
    state.wrap_u = state.wrap_v = state.wrap_w = as::TextureWrap::Clamp;
    std::array<std::uint32_t, 12> shared{};
    const std::uint8_t px[4] = {200, 100, 50, 255};
    shared[0] = textures.add_rgba8("shared", 1, 1, px, false, jage::rhi::BindlessResidency::Global);
    shared[1] = textures.material_sampler(state);
    const std::uint32_t block[4] = {store.global_slot("_Shared", 3, shared), 0, 0, 0};
    store.mark_global_texture("_Shared");
    const std::uint32_t graph = store.add_graph("reader", rn::GpuMaterial{}, "ShaderGraph:1", false, false, block, {});
    store.set_global_texture_reads(graph, std::vector<rn::MaterialStore::GlobalTextureRead>{{"_Shared", 0, 3}});
    const auto own = [&store] { const std::span<const std::uint32_t> w = store.global_words("$material/reader/_Shared"); return w.size() > 1 ? w[1] : 0u; };
    JAGE_CHECK(own() == shared[1]);
    store.remap_samplers(textures.set_anisotropic_filtering(as::AnisotropicFiltering::ForceEnable, store.sampler_indices()));
    const std::uint32_t now = store.global_words("_Shared")[1];
    std::printf("    the global's sampler %u became %u, the material's own words name %u\n", shared[1], now, own());
    JAGE_CHECK(now != shared[1] && now == textures.material_sampler(state) && own() == now);
}

// A water material nobody draws keeps its next form waiting, however long: its sampler moves with the drawn form's
JAGE_TEST(materials, a_water_change_that_waits_follows_a_sampler_rule_change) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("waiting-water-change");
    if (!dev) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    jage::ecs::World world;
    const jage::ecs::TypeId camera[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    (void)world.create(camera);
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    std::vector<std::uint8_t> px;
    renderer.set_threaded_pipelines(true, 0);
    JAGE_CHECK(renderer.render_to_image(world, settings, px, error));
    rn::MaterialAsset lake;
    lake.shader = std::string(rn::kJageWater);
    std::vector<std::string> issues;
    const auto put = [&] { return rn::add_material_asset(renderer.materials(), renderer.textures(), "lake", lake, {}, issues); };
    const std::uint32_t water = put(), before = renderer.materials().record(water)->sampler, form = renderer.materials().record(water)->variant;
    lake.water.surface_detail = 1;  // another program
    JAGE_CHECK(put() == water && renderer.materials().changing_water(water));
    settings.anisotropic_filtering = as::AnisotropicFiltering::ForceEnable;
    JAGE_CHECK(renderer.render_to_image(world, settings, px, error) && renderer.materials().changing_water(water));
    renderer.set_threaded_pipelines(false);
    JAGE_CHECK(renderer.render_to_image(world, settings, px, error) && !renderer.materials().changing_water(water));
    const rn::GpuMaterial& now = *renderer.materials().record(water);
    std::printf("    the lake's sampler %u became %u, the store's is %u\n", before, now.sampler, renderer.textures().material_sampler(as::SamplerSettings{}));
    JAGE_CHECK(now.variant != form && now.sampler != before && now.sampler == renderer.textures().material_sampler(as::SamplerSettings{}));
}

// a material that names the engine's round particle gets it without a file and without a loader
JAGE_TEST(materials, a_particle_material_draws_the_built_in_round_particle) {
    as::Image img;
    JAGE_CHECK(rn::unity_builtin_texture("builtin:Default-Particle", img) && img.width == 64 && img.height == 64 && img.srgb);
    const auto texel = [&](std::size_t x, std::size_t y) { return img.pixels.data() + (y * 64 + x) * 4; };
    const bool whole = img.pixels.size() == std::size_t{64} * 64 * 4;
    JAGE_CHECK(whole);
    if (!whole) return;
    JAGE_CHECK(texel(32, 32)[0] == 255 && texel(32, 32)[3] == 255 && texel(0, 0)[3] == 0 && texel(32, 48)[3] == texel(48, 32)[3] && texel(32, 48)[3] > 0 && texel(32, 48)[3] < 255);
    const std::unique_ptr<jage::rhi::Device> dev = null_device();
    if (!dev) return;
    rn::TextureStore textures(*dev);
    rn::MaterialStore store(*dev);
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    rn::MaterialAsset dust;
    dust.shader = "ParticlesUnlit";
    dust.textures["_BaseMap"] = "builtin:Default-Particle";
    const std::uint32_t drawn = rn::add_material_asset(store, textures, "dust", dust, none, issues);
    const std::uint32_t map = textures.find("builtin:Default-Particle");
    JAGE_CHECK(issues.empty() && map != 0 && store.record(drawn) != nullptr && store.record(drawn)->base_map == map);
    // another built-in name is a texture that did not load
    dust.textures["_BaseMap"] = "builtin:10301";
    const std::uint32_t bare = rn::add_material_asset(store, textures, "bare", dust, none, issues);
    JAGE_CHECK(issues.size() == 1 && store.record(bare) != nullptr && store.record(bare)->base_map == 0);
}

// The file of a project's global values: every kind there and back, a wrong entry named while the others stand.
JAGE_TEST(shader_globals, a_file_reads_back_and_a_wrong_entry_leaves_the_others) {
    std::string row = "[0, 0, 0, 1]", many = row;
    for (int i = 1; i <= 1024; ++i) many += "," + row;
    const std::string head = R"({"format": "jage-shader-globals", "version": 1, "globals": {)";
    rn::ShaderGlobals out;
    std::vector<std::string> issues;
    JAGE_CHECK(rn::parse_shader_globals(head + R"("_F": {"float": 0.5}, "_V": {"vector": [1, 2, 3, 4]}, "_A": {"vectors": [[1, 2, 3, 4], [5, 6, 7, 8]]},
        "_M": {"matrix": [1, 0, 0, 5, 0, 1, 0, 6, 0, 0, 1, 7, 0, 0, 0, 1]}, "_T": {"texture": "00000000000000ab"}}})", out, issues));
    JAGE_CHECK(issues.empty() && out.size() == 5 && out.at("_A").values.size() == 8 && out.at("_M").values[7] == 6 && out.at("_T").texture == 0xab);
    rn::ShaderGlobals again;
    JAGE_CHECK(rn::parse_shader_globals(rn::shader_globals_text(out), again, issues) && again == out);
    JAGE_CHECK(rn::shader_globals_text({{"_W", {rn::ShaderGlobalKind::Vector, {0.3f, 1, -2.5f, 0}, 0}}}).find("30000001") == std::string::npos);
    JAGE_CHECK(rn::parse_shader_globals(head + R"("_F": {"float": 1}, "_V": {"vector": [1, 2, 3]}, "_A": {"vectors": []}, "_Many": {"vectors": [)" + many + R"(]}, "_M": {"matrix": [1]},
        "_T": {"texture": "wood"}, "_X": {"colour": 1}, "_Y": 3, "_Two": {"float": 1, "vector": [1, 2, 3, 4]}}})", out, issues));
    JAGE_CHECK(out.size() == 1 && out.contains("_F") && issues.size() == 8);
    issues.clear();
    JAGE_CHECK(!rn::parse_shader_globals("{}", out, issues) && !rn::parse_shader_globals("{", out, issues) && issues.size() == 2 && out.empty());
}
