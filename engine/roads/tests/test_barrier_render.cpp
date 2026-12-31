#include <algorithm>
#include <array>
#include <memory>

#include "jage/assets/texture.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/roads/barrier.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace {
namespace rn = jage::renderer;
namespace assets = jage::assets;
using namespace jage::roads;
using jage::scene::Transform;
using Material = BarrierMaterial;

std::vector<assets::Image> tile(Material kind) {
    assets::Image base;
    assets::MipSettings settings;
    if (kind == Material::leaves) {
        if (!assets::load_image_rgba8(JAGE_ROAD_LEAVES,base,"roads")) return {};
        settings.preserve_coverage = true;
        settings.alpha_cutoff = 0.5f;
    } else {
        base.width = base.height = 256;
        std::uint32_t seed = 89111;
        for (unsigned y = 0; y < 256; ++y) {
            for (unsigned x = 0; x < 256; ++x) {
                seed = 1664525u*seed+1013904223u;
                unsigned tone = 252-(seed >> 28);
                if (kind == Material::stone) {
                    const unsigned col = (x+y/64*64)%128;
                    if (col < 3 || y%64 < 3) tone = 134;
                    else tone -= ((x+64*(y/64))/128*31+y/64*13)%32;
                } else if (kind == Material::timber) tone -= (x*29+y/25)%27;
                const auto t = static_cast<std::uint8_t>(tone);
                base.pixels.insert(base.pixels.end(),{t,t,t,255});
            }
        }
    }
    return assets::build_mips(base,assets::TextureRole::Color,base.width,settings);
}

bool upload(rn::Renderer& renderer, jage::ecs::World& world, const Barriers& b) {
    constexpr std::array<std::array<float,3>,6> colour{{
        {0.58f,0.44f,0.30f},{0.73f,0.65f,0.5f},{0.48f,0.23f,0.09f},
        {0.34f,0.4f,0.46f},{0.035f,0.084f,0.014f},{1,1,1}}};
    for (std::size_t i = 0; i < colour.size(); ++i) {
        const auto kind = static_cast<Material>(i);
        const auto name = barrier_material(kind);
        const auto images = tile(kind);
        if (images.empty()) return false;
        rn::GpuMaterial mat;
        std::copy(colour[i].begin(),colour[i].end(),mat.base_color);
        mat.metallic = kind == Material::steel ? 0.86f : 0;
        mat.smoothness = kind == Material::steel ? 0.48f : 0.18f;
        mat.base_map = renderer.textures().add_mips(name,images);
        if (kind == Material::stone) { mat.tiling_offset[0] = 1.25f; mat.tiling_offset[1] = 0.25f; }
        if (kind == Material::leaves) mat.flags = rn::kDoubleSided | rn::kAlphaClip;
        renderer.bind_material(100+i,renderer.materials().add(name,mat,"lit.slang",false,kind == Material::leaves));
    }
    std::size_t index = 0;
    for (const auto& [key,source] : b.draws) {
        const auto id = renderer.create_mesh("barriers/"+std::to_string(index++));
        auto* mesh = renderer.dynamic_mesh(id);
        if (!mesh) return false;
        std::vector<jage::schema::Vec3> positions, normals;
        std::vector<jage::schema::Vec2> uv;
        for (const auto& v : source.vertices) {
            const auto& p = v.position;
            positions.push_back({static_cast<float>(p.at.x),static_cast<float>(p.y),static_cast<float>(p.at.z)});
            normals.push_back({v.normal[0],v.normal[1],v.normal[2]});
            uv.push_back({v.u,v.v});
        }
        if (!mesh->set_index_format(rn::IndexFormat::UInt32) || !mesh->set_positions(positions) ||
            !mesh->set_normals(normals) || !mesh->set_uvs(0,uv) || !mesh->set_indices(source.indices)) return false;
        const auto entity = world.create<Transform,rn::MeshRenderer>();
        auto& mr = *world.get<rn::MeshRenderer>(entity);
        mr.mesh.id = id;
        mr.material.id = 100+static_cast<std::uint32_t>(key.material);
    }
    return true;
}

JAGE_TEST(barrier_views, daylight_lane) {
    Document d;
    Problems problems;
    JAGE_CHECK(read(R"({"format":"jage-network","version":1,"ways":[
        {"id":"road","kind":"lane","from":null,"to":null,"points":[{"id":"a","at":[-65,0]},{"id":"b","at":[65,0]}]},
        {"id":"leaves","kind":"hedge","from":null,"to":null,"points":[{"id":"a","at":[-65,-2.16]},{"id":"b","at":[-2.6,-2.16]}]},
        {"id":"stone","kind":"wall","from":null,"to":null,"barrier":{"railing":true,"height":0.55,"piers":true},
         "points":[{"id":"a","at":[-2.4,-2.16]},{"id":"b","at":[2.4,-2.16]}]},
        {"id":"wood","kind":"fence","from":null,"to":null,"points":[{"id":"a","at":[2.6,-2.16]},{"id":"b","at":[65,-2.16]}]}
    ]})",d,problems));
    Barriers built;
    JAGE_CHECK(build_barriers(d,{},[](XZ) { return 0.; },built,problems));
    auto device = jage::test::create_native_device("barrier-views",false,"barriers by day");
    if (!device) return;
    rn::Renderer renderer(*device);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    jage::ecs::World world;
    if (!upload(renderer,world,built)) { JAGE_CHECK(false); return; }
    renderer.bind_mesh(800,renderer.meshes().add_primitive("ground",rn::make_cube(1)));
    const auto floor = [&](int id, float width, float level, float red, float green, float blue) {
        rn::GpuMaterial material;
        material.base_color[0] = red;
        material.base_color[1] = green;
        material.base_color[2] = blue;
        const auto handle = static_cast<std::uint32_t>(id);
        renderer.bind_material(handle,renderer.materials().add("ground/"+std::to_string(id),material,"lit.slang",false,false));
        const auto e = world.create<Transform,rn::MeshRenderer>();
        auto* t = world.get<Transform>(e);
        t->position = {0,level-0.1f,0};
        t->scale = {200,0.2f,width};
        world.get<rn::MeshRenderer>(e)->mesh.id = 800;
        world.get<rn::MeshRenderer>(e)->material.id = handle;
    };
    floor(801,200,-0.025f,0.16f,0.24f,0.075f);
    floor(802,3.5f,0,0.19f,0.18f,0.17f);
    const auto sun = world.create<Transform,rn::Light>();
    world.get<Transform>(sun)->rotation = rn::quat_from_euler_degrees(-42,37,0);
    auto& light = *world.get<rn::Light>(sun);
    light.kind = rn::LightKind::Directional;
    rn::set_reference_intensity(light,2.2f);
    light.color = {1,0.94f,0.82f,1};
    const auto camera = world.create<Transform,rn::Camera>();
    auto& cam = *world.get<rn::Camera>(camera);
    cam.exposure_mode = rn::ExposureMode::Fixed;
    cam.ev100 = 15;
    cam.msaa = 1;
    cam.clear_color = {0.49f,0.69f,0.87f,1};
    auto settings = rn::test_scene_settings();
    settings.width = 1920;
    settings.height = 1080;
    settings.environment_amortised = false;
    settings.auto_exposure = false;
    settings.msaa = 1;
    std::string folder;
    const bool save = jage::platform::get_env("JAGE_ROADS_PICTURES",folder) && !folder.empty();
    const auto picture = [&](const char* name, float x, float z, float pitch, float yaw) {
        auto& pose = *world.get<Transform>(camera);
        pose.position = {x,1.58f,z};
        pose.rotation = rn::quat_from_euler_degrees(pitch,yaw,0);
        world.advance_tick();
        assets::Image image;
        image.width = settings.width;
        image.height = settings.height;
        if (!renderer.render_to_image(world,settings,image.pixels,error)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(image.pixels.size() == 1920*1080*4);
        if (save) JAGE_CHECK(jage::platform::write_file(folder+"/"+name+".png",assets::encode_png(image)));
    };
    picture("barriers-day",-2.5f,4.6f,-9,-18);
    if (save) {
        picture("hedge-2m",-7,-0.16f,-18,0);
        picture("hedge-50m",-28,47.84f,-2,0);
    }
}
}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc,argv); }
