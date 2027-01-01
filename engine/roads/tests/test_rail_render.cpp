#include <algorithm>
#include <chrono>
#include <thread>
#include "jage/jobs/jobs.hpp"
#include "jage/test/alloc.hpp"
#include "rail_display.hpp"
#include "rail_service.hpp"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/roads/rail_render.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace {
namespace rn = jage::renderer;
namespace rg = jage::rendergraph;
namespace rhi = jage::rhi;
using namespace jage::roads;
using jage::scene::Transform;

jage::assets::Image meadow() {
    auto tile = rail_sleeper_tile(false,9318).front();
    const auto patch = rail_sleeper_tile(false,5142).front();
    tile.srgb = true;
    for (unsigned y = 0; y < tile.height; ++y) for (unsigned x = 0; x < tile.width; ++x) {
        const auto i = (y*tile.width+x)*4;
        const auto j = ((y*7%tile.height)*tile.width+x*7%tile.width)*4;
        const auto grass = tile.pixels[i]*3+patch.pixels[j];
        tile.pixels[i] = static_cast<std::uint8_t>(grass/6+72);
        tile.pixels[i+1] = static_cast<std::uint8_t>(grass/6+79);
        tile.pixels[i+2] = static_cast<std::uint8_t>(grass/6+53);
    }
    return tile;
}

struct View {
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    jage::ecs::Entity camera{};
    rn::RenderSettings settings = rn::test_scene_settings();
    RailMaterials materials;
    std::vector<RailDraws> draws;
    std::string error;

    bool start() {
        device = jage::test::create_native_device("rail",false,"railway views");
        if (!device) return false;
        renderer = std::make_unique<rn::Renderer>(*device);
        if (!renderer->init(error) || !materials.bind(*renderer,100,RailSurfaces{})) { JAGE_CHECK(false); return false; }
        const auto sun = world.create<Transform,rn::Light>();
        world.get<Transform>(sun)->rotation = rn::quat_from_euler_degrees(-40,47,0);
        auto& light = *world.get<rn::Light>(sun);
        light.kind = rn::LightKind::Directional;
        rn::set_reference_intensity(light,2.2f);
        light.color = {1,0.94f,0.82f,1};
        camera = world.create<Transform,rn::Camera>();
        auto& cam = *world.get<rn::Camera>(camera);
        cam.exposure_mode = rn::ExposureMode::Fixed;
        cam.ev100 = 15;
        cam.far_plane = 5500;
        cam.msaa = 1;
        cam.clear_color = {0.49f,0.69f,0.87f,1};
        settings.width = 1920;
        settings.height = 1080;
        settings.environment_amortised = false;
        settings.auto_exposure = false;
        settings.shadows = true;
        settings.msaa = 1;
        return true;
    }

    bool place(const Document& d, RailPoint eye, bool train) {
        Railway railway;
        RailMeshes meshes;
        Problems p;
        RailView view;
        view.eye = eye;
        if (!build_railway(d,{}, {},railway,p) || !rail_meshes(railway,view,meshes,p)) return false;
        std::size_t triangles = 0, batches = 0;
        for (const auto& item : meshes) {
            const auto& chunk = item.second;
            if (!materials.upload(*renderer,world,chunk,draws.emplace_back())) return false;
            triangles += chunk.triangles();
            batches += chunk.draws();
        }
        std::printf("railway %zu cells, %zu draws, %zu triangles\n",meshes.size(),batches,triangles);
        if (train) for (const auto& service : railway.services) {
            RailRoute route;
            if (!railway.route(service,route,p)) return false;
            RailChunk cars;
            rail_train_mesh(railway,route,0,cars);
            if (!materials.upload(*renderer,world,cars,draws.emplace_back())) return false;
        }
        return triangles > 0;
    }

    void picture(const char* name, float x, float y, float z, float pitch, float yaw) {
        settings.msaa = 4;
        auto& cam = *world.get<rn::Camera>(camera);
        cam.msaa = 4;
        cam.ev100 = 15.45f;
        auto& pose = *world.get<Transform>(camera);
        pose.position = {x,y,z};
        pose.rotation = rn::quat_from_euler_degrees(pitch,yaw,0);
        world.advance_tick();
        jage::assets::Image image;
        image.width = settings.width;
        image.height = settings.height;
        if (!renderer->render_to_image(world,settings,image.pixels,error)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(image.pixels.size() == 1920*1080*4);
        std::size_t clipped = 0;
        for (std::size_t i = 0; i+3 < image.pixels.size(); i += 4)
            if (image.pixels[i] == 255 && image.pixels[i+1] == 255 && image.pixels[i+2] == 255) ++clipped;
        std::printf("%s white pixels at saturation: %zu\n",name,clipped);
        JAGE_CHECK(clipped == 0);
        std::string path;
        if (jage::platform::get_env("JAGE_ROADS_PICTURES",path) && !path.empty())
            JAGE_CHECK(jage::platform::write_file(path+"/"+name+".png",jage::assets::encode_png(image)));
    }
};

std::uint64_t timetable(int speed) {
    Document d;
    Problems p;
    const auto text = R"({"format":"jage-network","version":1,"ways":[
        {"id":"a","kind":"railway","from":null,"to":null,
         "points":[{"id":"a","at":[0,0],"y":0},{"id":"b","at":[0,-5000],"y":0}],
         "rail":{"train":{"cars":6,"speed":)" + std::to_string(speed) + R"(}}},
        {"id":"b","kind":"railway","from":null,"to":null,
         "points":[{"id":"a","at":[4.5,0],"y":0},{"id":"b","at":[4.5,-5000],"y":0}],
         "rail":{"train":{"cars":6,"speed":)" + std::to_string(speed) + "}}}]}";
    if (!read(text,d,p)) return 0;
    auto answer = detail::rail_report(d,{},p,0,0,true);
    return detail::get(answer,"handle").as_uint();
}

JAGE_TEST(rail_views, replacing_a_world_at_the_same_address) {
    jage::jobs::ScopedStart jobs;
    View v;
    if (!v.start()) return;
    auto& renderer = *v.renderer;
    auto& source = detail::rail_source(renderer);
    std::optional<jage::ecs::World> world;
    auto& first = world.emplace();
    const auto old = first.id();
    const auto id = timetable(80);
    detail::rail_view(first,id,{0,2,0},0);
    source.begin_frame(renderer,first,v.settings);
    const auto initial = detail::rail_stats(renderer,old);
    auto& second = world.emplace();
    std::uint64_t live = 0;
    const auto* slot = jage::ecs::world_live_slot(&second,&live);
    JAGE_CHECK(slot && live == second.id() && live != old);
    source.begin_frame(renderer,second,v.settings);
    const auto stale = detail::rail_stats(renderer,old);
    std::printf("rail reused world %llu as %llu: pending %d before, %d after, %zu old cells\n",
                static_cast<unsigned long long>(old),static_cast<unsigned long long>(live),initial.pending,stale.pending,stale.cells);
    JAGE_CHECK(initial.pending && !stale.pending && !stale.cells);
    JAGE_CHECK(detail::rail_release(id));
}

JAGE_TEST(rail_views, two_trains_over_five_kilometres) {
    jage::jobs::ScopedStart jobs;
    View v;
    if (!v.start()) return;
    auto& renderer = *v.renderer;
    auto& source = detail::rail_source(renderer);
    auto& w = v.world;
    const auto empty = w.entity_count();
    const auto stats = [&] { return detail::rail_stats(renderer,w.id()); };
    const auto frame = [&] { source.begin_frame(renderer,w,v.settings); };
    const auto settle = [&] {
        while (source.unsettled()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            frame();
        }
    };
    detail::RailDisplayStats standing;
    for (int speed : {0,80}) {
        const auto id = timetable(speed);
        if (!id) { JAGE_CHECK(false); return; }
        detail::rail_view(w,id,{0,2,3},0);
        frame();
        if (speed) JAGE_CHECK(w.entity_count() > empty);
        JAGE_CHECK(source.unsettled());
        std::printf("rail pending %d unsettled %d entities %zu\n",stats().pending,source.unsettled(),w.entity_count()-empty);
        settle();
        JAGE_CHECK(!stats().pending);
        const auto before = stats();
        if (!speed) standing = before;
        else JAGE_CHECK(before.builds == standing.builds && before.mesh == standing.mesh && before.distant == standing.distant);
        JAGE_CHECK(before.cells >= 40 && w.entity_count() > empty);
        using Clock = std::chrono::steady_clock;
        constexpr int frames = 60;
        for (bool follow : {false,true}) {
            std::uint64_t count = 0, bytes = 0;
            double total = 0;
            const auto measure = [&](double seconds, double z) {
                jage::test_alloc::start();
                const auto t = Clock::now();
                detail::rail_view(w,id,{0,2,z},seconds);
                frame();
                total += std::chrono::duration<double,std::micro>(Clock::now()-t).count();
                const auto allocations = jage::test_alloc::stop();
                count += allocations.thread_count;
                bytes += allocations.thread_bytes;
            };
            for (int n = 1; n <= frames; ++n) {
                const double time = n/60.;
                const double z = follow ? 3-time*speed/3.6 : 3;
                measure(follow ? 1+time : time,z);
                while (source.unsettled()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    measure(follow ? 1+time : time,z);
                }
            }
            const auto after = stats();
            JAGE_CHECK(before.distant == after.distant);
            JAGE_CHECK(after.car_builds == 1 && after.mesh && before.mesh == after.mesh && before.version == after.version);
            if (!follow || !speed) JAGE_CHECK(count == 0);
            JAGE_CHECK(after.builds-before.builds < before.cells);
            std::printf("rail frame %d km/h follow %d, %.3f us, %.3f new, %.1f bytes per tick, %zu cells built, %zu car builds, distant retained %d\n",
                        speed,follow,total/frames,static_cast<double>(count)/frames,static_cast<double>(bytes)/frames,
                        after.builds-before.builds,after.car_builds-before.car_builds,before.distant == after.distant);
        }
        JAGE_CHECK(detail::rail_release(id));
    }
    Document d;
    Problems p;
    std::string text;
    if (!jage::platform::read_text(JAGE_RAIL_EXAMPLE,text) || !read(text,d,p)) { JAGE_CHECK(false); return; }
    const auto report = detail::rail_report(d,{},p,0,0,true);
    const auto id = detail::get(report,"handle").as_uint();
    detail::rail_view(w,id,{200,2,0},40);
    frame();
    JAGE_CHECK(w.entity_count() > empty);
    settle();
    for (bool gates : {true,false}) {
        const auto old = stats();
        detail::rail_control(id,gates ? "main" : "branch",gates ? "gates" : "from",false,40,p);
        JAGE_CHECK(!has_errors(p));
        detail::rail_view(w,id,{200,2,0},41);
        frame();
        JAGE_CHECK(w.entity_count() > empty);
        settle();
        const auto now = stats();
        JAGE_CHECK(now.builds > old.builds && now.builds-old.builds < old.cells);
        JAGE_CHECK(old.mesh == now.mesh && old.distant == now.distant && old.car_builds == now.car_builds);
    }
    JAGE_CHECK(detail::rail_release(id));
    frame();
    JAGE_CHECK(w.entity_count() == empty);
}

JAGE_TEST(rail_views, crushed_stone_seed_and_surface_channels) {
    JAGE_CHECK(rail_sleeper_tile(true).front().pixels != rail_sleeper_tile(false).front().pixels);
    const auto a = rail_ballast(), b = rail_ballast(), c = rail_ballast(92);
    JAGE_CHECK(a.base.size() == 9 && a.mask.size() == 9 && a.normal.size() == 9);
    JAGE_CHECK(a.base.front().pixels == b.base.front().pixels && a.base.front().pixels != c.base.front().pixels);
    const auto varies = [](const auto& map, unsigned index) {
        const auto& pixels = map.front().pixels;
        for (std::size_t i = index+4; i < pixels.size(); i += 4)
            if (pixels[i] != pixels[index]) return true;
        return false;
    };
    JAGE_CHECK(varies(a.mask,1) && varies(a.mask,3) && varies(a.normal,0) && varies(a.normal,1));
}

JAGE_TEST(rail_views, switch_crossing_platform_and_suspended_line) {
    View v;
    if (!v.start()) return;
    std::ifstream file(JAGE_RAIL_EXAMPLE);
    const std::string text(std::istreambuf_iterator<char>{file},{});
    Problems p;
    Document d;
    if (!read(text,d,p) || !v.place(d,{197,3.2,1.3},true)) { JAGE_CHECK(false); return; }
    v.renderer->bind_mesh(800,v.renderer->meshes().add_primitive("ground",rn::make_cube(1)));
    const auto floor = [&](unsigned id, float x, float y, float width, float red, float green, float blue) {
        rn::GpuMaterial m;
        const auto tile = jage::assets::build_mips(meadow(),jage::assets::TextureRole::Color,256);
        m.base_map = v.renderer->textures().add_mips("grass",tile);
        m.tiling_offset[0] = width/4;
        m.tiling_offset[1] = 100;
        m.smoothness = 0.07f;
        m.base_color[0] = red;
        m.base_color[1] = green;
        m.base_color[2] = blue;
        v.renderer->bind_material(id,v.renderer->materials().add("ground/"+std::to_string(id),m,"lit.slang",false,false));
        const auto entity = v.world.create<Transform,rn::MeshRenderer>();
        auto* t = v.world.get<Transform>(entity);
        t->position = {x,y-0.32f,0};
        t->scale = {width,0.64f,400};
        v.world.get<rn::MeshRenderer>(entity)->mesh.id = 800;
        v.world.get<rn::MeshRenderer>(entity)->material.id = id;
    };
    floor(801,190,-0.51f,640,0.195f,0.238f,0.098f);
    auto street = build_street(d,{}, {},p);
    JAGE_CHECK(!has_errors(p) && street.triangles() > 0);
    RailDraws streets;
    const auto approach = rail_street(street);
    JAGE_CHECK(!approach.batches[static_cast<std::size_t>(RailMaterial::iron)].indices.empty());
    const auto& apron = approach.batches[static_cast<std::size_t>(RailMaterial::concrete)];
    JAGE_CHECK(std::ranges::any_of(apron.vertices,[](const auto& p) { return p.y < -0.5f; }));
    JAGE_CHECK(v.materials.upload(*v.renderer,v.world,approach,streets));
    const auto refresh = [&](RailPoint eye) {
        for (auto& draw : v.draws) draw.release(*v.renderer,v.world);
        v.draws.clear();
        JAGE_CHECK(v.place(d,eye,true));
    };
    v.picture("rail-turnout",197,3.2f,1.3f,-17,-83);
    refresh({151,2.1,7});
    v.picture("rail-crossing",151,2.1f,7,-13,-27);
    refresh({128,1.97,-3});
    v.picture("rail-platform",128,1.97f,-3,-9,98);
    refresh({47,2,24});
    v.picture("rail-suspended",47,2,24,24,53);
    using jage::core::json::Object;
    if (!edit(d,Object{{"op","set"},{"on","main"},{"set",Object{{"rail",Object{{"wooden",true}}}}}},p)) {
        JAGE_CHECK(false);
        return;
    }
    refresh({175,1.3,1.2});
    v.picture("rail-timber",175,1.3f,1.2f,-27,-67);
    streets.release(*v.renderer,v.world);
    std::string crossing;
    if (!jage::platform::read_text(JAGE_RAIL_CROSSOVER,crossing) || !read(crossing,d,p)) { JAGE_CHECK(false); return; }
    refresh({73,29,45});
    v.picture("rail-crossover",73,29,45,-30,-32);
}

JAGE_TEST(rail_views, five_kilometres_at_1080p) {
    View v;
    if (!v.start()) return;
    Document d;
    Problems p;
    if (!read(R"({"format":"jage-network","version":1,"ways":[
        {"id":"line","kind":"railway","from":null,"to":null,
         "points":[{"id":"a","at":[0,0],"y":0},{"id":"b","at":[0,-5000],"y":0}]}]})",d,p)
         || !v.place(d,{0,2,3},false)) { JAGE_CHECK(false); return; }
    v.world.get<Transform>(v.camera)->position = {0,2,3};
    v.world.get<Transform>(v.camera)->rotation = rn::quat_from_euler_degrees(-3,0,0);
    if (!v.device->capabilities().timestamps) {
        std::printf("rail: GPU timestamps unavailable\n");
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
        for (const auto& chunk : v.draws) for (auto e : chunk.entities)
            v.world.get<rn::MeshRenderer>(e)->layers = all ? 1u : 0u;
        for (int i = 0; i < 48; ++i) {
            v.world.advance_tick();
            v.device->begin_frame();
            graph.begin();
            const auto id = graph.import_texture(target,rhi::ResourceState::Common,"rail-timing");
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
            std::printf("rail %s %s %.6f ms\n",all ? "all" : "empty",name.c_str(),static_cast<double>(times[times.size()/2])/1e6);
        }
    }
    v.device->wait_idle();
    graph.release();
    v.device->destroy(target);
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "meadow")
        return jage::platform::write_file(argv[2],jage::assets::encode_png(meadow())) ? 0 : 1;
    return jage::test::run(argc,argv);
}
