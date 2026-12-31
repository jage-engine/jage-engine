#include <algorithm>
#include <cstdio>
#include <map>
#include "street_scene.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/roads/street_render.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace {
namespace rn = jage::renderer;
namespace rg = jage::rendergraph;
namespace rhi = jage::rhi;
using namespace street_scene;
using jage::scene::Transform;

struct View {
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    jage::ecs::Entity camera{}, sun{};
    std::vector<std::pair<jage::ecs::Entity,StreetMaterial>> parts;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::string error;

    bool start(const Document& d) {
        device = jage::test::create_native_device("street",false,"street views");
        if (!device) return false;
        renderer = std::make_unique<rn::Renderer>(*device);
        if (!renderer->init(error)) { JAGE_CHECK(false); return false; }
        Problems problems;
        const auto street = build_street(d,{}, {},problems);
        if (has_errors(problems) || !street.triangles()) {
            for (const auto& issue : problems) std::printf("%s\n",issue.sentence.c_str());
            JAGE_CHECK(false);
            return false;
        }
        for (std::size_t i = 0; i < street.batches.size(); ++i) {
            const auto& b = street.batches[i];
            if (b.indices.empty()) continue;
            const auto kind = static_cast<StreetMaterial>(i);
            const auto name = "street/"+std::to_string(i);
            const auto id = renderer->create_mesh(name);
            auto* mesh = renderer->dynamic_mesh(id);
            if (!mesh || !street_mesh(b,*mesh)) { JAGE_CHECK(false); return false; }
            const auto mips = street_tile(kind);
            const auto tex = renderer->textures().add_mips(name,mips);
            for (const bool wet : {false,true}) {
                const auto mat = renderer->materials().add(name+(wet ? "/wet" : "/dry"),street_material(kind,tex,wet),"lit.slang",false,false);
                renderer->bind_material(100+i+(wet ? 10u : 0u),mat);
            }
            const auto e = world.create<Transform,rn::MeshRenderer>();
            world.get<Transform>(e)->position = {static_cast<float>(street.origin_x),static_cast<float>(street.origin_y),static_cast<float>(street.origin_z)};
            world.get<rn::MeshRenderer>(e)->mesh.id = id;
            parts.emplace_back(e,kind);
        }
        if (!d.things.empty()) {
            renderer->bind_mesh(300,renderer->meshes().add_primitive("post",rn::make_cube(1)));
            for (const auto& t : d.things) {
                const auto* at = t.find("at");
                if (!at) continue;
                const auto e = world.create<Transform,rn::MeshRenderer>();
                auto* trans = world.get<Transform>(e);
                trans->position = {static_cast<float>(at->as_array()[0].as_double()),2,static_cast<float>(at->as_array()[1].as_double())};
                trans->scale = {0.6f,4.4f,0.6f};
                world.get<rn::MeshRenderer>(e)->mesh.id = 300;
                world.get<rn::MeshRenderer>(e)->material.id = 101;
            }
        }
        sun = world.create<Transform,rn::Light>();
        world.get<Transform>(sun)->rotation = rn::quat_from_euler_degrees(-40,47,0);
        world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
        camera = world.create<Transform,rn::Camera>();
        auto& cam = *world.get<rn::Camera>(camera);
        cam.exposure_mode = rn::ExposureMode::Fixed;
        cam.ev100 = 15;
        cam.far_plane = 2300;
        cam.msaa = 1;
        settings.width = 1920;
        settings.height = 1080;
        settings.environment_amortised = false;
        settings.auto_exposure = false;
        settings.msaa = 1;
        sky(false,false);
        return true;
    }
    void sky(bool wet, bool night) {
        for (const auto& [e,kind] : parts) world.get<rn::MeshRenderer>(e)->material.id = 100u+static_cast<unsigned>(kind)+(wet ? 10u : 0u);
        auto& light = *world.get<rn::Light>(sun);
        rn::set_reference_intensity(light,night ? 0.18f : 2.2f);
        light.color = night ? jage::schema::Color{0.5f,0.67f,1,1} : jage::schema::Color{1,0.94f,0.82f,1};
        world.get<rn::Camera>(camera)->clear_color = night ? jage::schema::Color{0.003f,0.009f,0.02f,1} : jage::schema::Color{0.49f,0.69f,0.87f,1};
    }
    void eye(float x,float z,float yaw) {
        auto& t = *world.get<Transform>(camera);
        t.position = {x,1.6f,z};
        t.rotation = rn::quat_from_euler_degrees(-16,yaw,0);
        world.advance_tick();
    }
    std::vector<std::uint8_t> picture(const char* name) {
        jage::assets::Image image;
        image.width = settings.width;
        image.height = settings.height;
        if (!renderer->render_to_image(world,settings,image.pixels,error)) { JAGE_CHECK(false); return {}; }
        std::string path;
        if (jage::platform::get_env("JAGE_ROADS_PICTURES",path) && !path.empty())
            JAGE_CHECK(jage::platform::write_file(path+"/"+name+".png",jage::assets::encode_png(image)));
        JAGE_CHECK(image.pixels.size() == 1920*1080*4);
        return std::move(image.pixels);
    }
};

JAGE_TEST(street_views, town_and_village_at_eye_height) {
    Problems p;
    View v;
    if (!v.start(town(p))) return;
    v.eye(-2,111,-25);
    const auto day = v.picture("junction-day");
    v.sky(true,false);
    v.eye(-2,111,-25);
    JAGE_CHECK(v.picture("junction-wet") != day);
    v.sky(false,true);
    v.eye(-2,111,-25);
    JAGE_CHECK(v.picture("junction-night") != day);
    v.sky(false,false);
    v.eye(-1,57,0);
    (void)v.picture("crossing");
}
JAGE_TEST(street_views, island_parking_forecourt_and_door) {
    Problems p;
    View v;
    if (!v.start(places(p))) return;
    v.eye(0,29,0);
    (void)v.picture("refuge");
    v.eye(1,52,-15);
    (void)v.picture("parking");
    v.eye(3,78,-22);
    (void)v.picture("yard");
    v.eye(3,95,-19);
    (void)v.picture("drive");
}

bool walk(View& v, bool moving, bool floor, bool temporal, double& mean) {
    auto& s = v.settings;
    s.width = 320;
    s.height = 180;
    s.aa_method = temporal ? rn::AaMethod::Temporal : rn::AaMethod::None;
    s.aa_temporal_floor = floor;
    s.aa_sharpness = 0;
    s.shadows = false;
    std::vector<float> pixels, reference;
    mean = 0;
    for (int i = 0; i < 200; ++i) {
        v.eye(-2.1f,57-(moving ? static_cast<float>(i)*0.02f : 0),0);
        if (!v.renderer->render_to_float(v.world,s,pixels,v.error)) return false;
        if (i < 184) continue;
        auto sample = s;
        sample.reference_offset = true;
        std::vector<double> truth(s.width*s.height*3u);
        for (int j = 0; j < 16; ++j) {
            sample.reference_offset_pixels[0] = (static_cast<float>(j%4)+0.5f)/4-0.5f;
            sample.reference_offset_pixels[1] = (static_cast<float>(j/4)+0.5f)/4-0.5f;
            if (!v.renderer->render_to_float(v.world,sample,reference,v.error)) return false;
            for (std::size_t k = 0; k < truth.size(); ++k)
                truth[k] += std::clamp(static_cast<double>(reference[4*(k/3)+k%3]),0.0,1.0)/16;
        }
        for (auto& level : truth) level = rn::aa_level(level);
        mean += rn::aa_error(pixels,truth,s.width,{0,0,s.width,s.height})/16;
    }
    return true;
}
JAGE_TEST(street_motion, two_hundred_frames_meet_the_pan_bounds) {
    Problems p;
    View v;
    if (!v.start(town(p))) return;
    for (bool moving : {false,true}) {
        double temporal = 0, floor = 0, single = 0;
        JAGE_CHECK(walk(v,moving,false,true,temporal) && walk(v,moving,true,true,floor) && walk(v,moving,false,false,single));
        std::printf("street %s E %.4f, floor %.4f, one sample %.4f\n",moving ? "walk" : "still",temporal,floor,single);
        JAGE_CHECK(single > 0 && temporal <= 1.05*floor && temporal <= 0.95*single);
    }
}

JAGE_TEST(street_cost, two_kilometres_at_1080p) {
    Problems p;
    View v;
    if (!v.start(straight(2000,p))) return;
    v.eye(0,2002,0);
    v.world.get<Transform>(v.camera)->rotation = rn::quat_from_euler_degrees(-3,0,0);
    if (!v.device->capabilities().timestamps) {
        std::printf("street: GPU timestamps unavailable\n");
        return;
    }
    rhi::TextureDesc desc;
    desc.width = 1920;
    desc.height = 1080;
    desc.format = rhi::Format::RGBA16Float;
    desc.usage = rhi::TextureUsage::CopyDest | rhi::TextureUsage::CopySource;
    const auto target = v.device->create_texture(desc);
    JAGE_CHECK(target.valid());
    if (!target.valid()) return;
    rg::Graph graph(*v.device);
    graph.set_gpu_timing(rg::GpuTiming::On);
    graph.set_frame_timer(true);
    for (bool all : {true,false}) {
        std::map<std::string,std::vector<std::uint64_t>> samples;
        for (const auto& [e,kind] : v.parts)
            v.world.get<rn::MeshRenderer>(e)->layers = all || kind == StreetMaterial::stone || kind == StreetMaterial::paint ? 1u : 0u;
        for (int i = 0; i < 48; ++i) {
            v.world.advance_tick();
            v.device->begin_frame();
            graph.begin();
            const auto id = graph.import_texture(target,rhi::ResourceState::Common,"street-timing");
            v.renderer->render(v.world,graph,id,v.settings);
            graph.export_resource(id,rhi::ResourceState::Common);
            if (!graph.compile()) { v.device->end_frame(); JAGE_CHECK(false); break; }
            graph.execute();
            v.device->end_frame();
            if (i < 16) continue;
            for (const auto& pass : graph.frame_data().timed) samples[std::string(pass.name)].push_back(pass.gpu_ns);
        }
        JAGE_CHECK(!samples.empty());
        for (auto& [name,times] : samples) {
            std::sort(times.begin(),times.end());
            std::printf("street %s %s %.6f ms\n",all ? "all" : "stone+paint",name.c_str(),static_cast<double>(times[times.size()/2])/1e6);
        }
    }
    v.device->wait_idle();
    graph.release();
    v.device->destroy(target);
}
}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc,argv); }
