// The first frames of the scene clipmap's light in a street (manual 15, "Scene clipmap").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/gi_scene.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/scene_clipmap_scene.hpp"
#include "jage/renderer/scene_clipmap_walk.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "refusal.hpp"

namespace rn = jage::renderer;

namespace {
struct Jobs { Jobs() { if (!jage::jobs::started()) jage::jobs::start(); } ~Jobs() { if (jage::jobs::started()) jage::jobs::stop(); } };

constexpr double kGround = 0, kShade = 5, kSunny = -5, kTop = 8;
enum Face : int { None = -1, ShadedWall, ShadedGround, SunlitGround, SunlitWall, Body, Ball, FaceCount };
constexpr std::array<const char*, FaceCount> kFaces{"shaded wall", "shaded ground", "sunlit ground", "sunlit wall", "body", "ball"};
constexpr std::array<double, 3> kBall{1.5, 1.3, 5.2};
constexpr double kBallRadius = 0.6;

rn::GiSceneDesc street(bool body) {
    rn::GiSceneDesc d;
    d.kind = rn::GiSceneKind::Bleed;
    d.boxes.push_back({{-14, -0.5, -130}, {14, kGround, 40}, {0.4, 0.4, 0.4}});
    for (int i = 0; i < 14; ++i) {
        const double z = 26 - 12.0 * i;
        const double a = i % 2 != 0 ? 0.6 : 0.45;
        d.boxes.push_back({{kShade, 0, z - 10}, {13, kTop, z}, {a, a, a}});
        d.boxes.push_back({{-13, 0, z - 10}, {kSunny, kTop, z}, {a, a, a}});
    }
    if (body) d.boxes.push_back({{2.6, 0, 3.6}, {3.3, 1.8, 4.3}, {0.5, 0.5, 0.5}});
    d.sun = true; d.sun_pitch = -50; d.sun_yaw = 75;
    d.sky = {0.5, 0.5, 0.5};
    d.eye = {-1.5f, 1.6f, 10}; d.pitch = 0; d.yaw = -32; d.ev100 = 15;
    return d;
}

// a house of two storeys with one window a storey, a bed on the upper floor and the stairs' opening between them
constexpr double kStorey = 2.9;
constexpr std::array<double, 6> kBed{-3.4, kStorey + 0.35, -3, -1.4, kStorey + 0.6, -1.6};
enum HouseFace : int { FloorBelow, WallBehind, SideAway, Floor, Wall, Ceiling };
constexpr std::array<const char*, FaceCount> kHouseFaces{"floor below the bed", "wall behind it", "its dark side", "floor", "wall", "ceiling"};
// hall: how many metres the stairs lie further from the upper room
rn::GiSceneDesc house(std::string_view life, double hall) {
    const double back = 6 + hall;
    rn::GiSceneDesc d;
    d.kind = rn::GiSceneKind::Bleed;
    const std::array<double, 3> light{0.7, 0.7, 0.7}, wood{0.45, 0.45, 0.45};
    d.boxes.push_back({{-40, -0.5, -40}, {40, 0, 40}, {0.4, 0.4, 0.4}});
    // the upper floor around the opening, and the roof
    d.boxes.push_back({{-4, 2.6, -4}, {4, kStorey, 2}, {0.45, 0.45, 0.45}});
    d.boxes.push_back({{1.5, 2.6, 2}, {4, kStorey, back}, {0.45, 0.45, 0.45}});
    d.boxes.push_back({{-4.3, 5.5, -4.3}, {4.3, 5.8, back + 0.3}, light});
    d.boxes.push_back({{-4.3, 0, -4.3}, {-4, 5.5, back + 0.3}, light});
    d.boxes.push_back({{-4, 0, -4.3}, {4, 5.5, -4}, light});
    d.boxes.push_back({{-4, 0, back}, {4, 5.5, back + 0.3}, light});
    // the wall to the sun, a window of 2 x 1.4 m a storey
    d.boxes.push_back({{4, 0, -4.3}, {4.3, 5.5, 0}, light});
    d.boxes.push_back({{4, 0, 2}, {4.3, 5.5, back + 0.3}, light});
    d.boxes.push_back({{4, 0, 0}, {4.3, 0.9, 2}, light});
    d.boxes.push_back({{4, 2.3, 0}, {4.3, kStorey + 0.9, 2}, light});
    d.boxes.push_back({{4, kStorey + 2.3, 0}, {4.3, 5.5, 2}, light});
    d.boxes.push_back({{kBed[0], kBed[1], kBed[2]}, {kBed[3], kBed[4], kBed[5]}, wood});
    if (life.find('l') != std::string_view::npos) d.lights.push_back({{-3, 1.2, -3}, 5, 400, {1, 0.8f, 0.6f}});
    if (life.find('f') != std::string_view::npos) d.lights.push_back({{-15, 1.5, 0}, 10, 400, {1, 0.8f, 0.6f}});
    d.sun = true; d.sun_pitch = -35; d.sun_yaw = 75;
    d.sky = {0.5, 0.5, 0.5};
    d.eye = {-2.4f, 1.6f, 5}; d.pitch = -14; d.yaw = 32; d.ev100 = 13;
    return d;
}

// a flight of closed boxes beside the wall of a closed room, seen from below; its one lamp stands above and behind every tread, so what looks down or back has no direct light
constexpr std::size_t kFlight = 6;  // the first of its boxes
constexpr int kSteps = 12;
enum StairFace : int { UnderTread, StepBack, WallBeside, RoomFloor };
constexpr std::array<const char*, FaceCount> kStairFaces{"under the treads", "the steps' backs", "wall beside", "floor", "-", "-"};
rn::GiSceneDesc stairs() {
    rn::GiSceneDesc d;
    d.kind = rn::GiSceneKind::Bleed;
    const std::array<double, 3> light{0.7, 0.7, 0.7}, wood{0.5, 0.5, 0.5};
    constexpr double kWest = -0.04, kEast = 4.03, kSouth = -0.52, kNorth = 6.05, kRoof = 4.02;
    d.boxes.push_back({{kWest - 0.3, -0.3, kSouth - 0.3}, {kEast + 0.3, 0, kNorth + 0.3}, light});
    d.boxes.push_back({{kWest - 0.3, kRoof, kSouth - 0.3}, {kEast + 0.3, kRoof + 0.3, kNorth + 0.3}, light});
    d.boxes.push_back({{kWest - 0.3, 0, kSouth - 0.3}, {kWest, kRoof, kNorth + 0.3}, light});
    d.boxes.push_back({{kEast, 0, kSouth - 0.3}, {kEast + 0.3, kRoof, kNorth + 0.3}, light});
    d.boxes.push_back({{kWest, 0, kSouth - 0.3}, {kEast, kRoof, kSouth}, light});
    d.boxes.push_back({{kWest, 0, kNorth}, {kEast, kRoof, kNorth + 0.3}, light});
    for (int i = 0; i < kSteps; ++i) d.boxes.push_back({{kWest, 1.23 + 0.18 * i, 0.27 * i}, {kWest + 1.1, 1.23 + 0.18 * (i + 1), 0.27 * (i + 1) + 0.04}, wood});
    d.lights.push_back({{2.3, 3.7, -0.2}, 9, 900, {1, 0.85f, 0.65f}});
    d.eye = {1.9f, 0.9f, 5.2f}; d.pitch = 19; d.yaw = 22; d.ev100 = 6;
    return d;
}

// `card` false: no card, a device that answers as a Mac's, for what the processor plans
std::unique_ptr<jage::rhi::Device> any_device(bool card = true) {
    if (card) return jage::test::try_create_native_device("gi-start", true);
    static std::vector<jage::rhi::DeviceTable> tables;
    std::string error;
    if (tables.empty() && (!jage::rhi::engine_device_tables(jage::rhi::ShaderCode::Metal, tables, error) || tables.empty())) { std::printf("    %s\n", error.c_str()); return nullptr; }
    jage::rhi::DeviceDesc dd;
    dd.prefer_native = false;
    dd.table = &tables.front();
    return jage::rhi::create_device(dd);
}
struct Street {
    static constexpr std::uint32_t kWidth = 640, kHeight = 360;
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::GiScene scene;
    rn::RenderSettings settings;
    std::string error;
    bool ok = false;
    std::vector<int> face;            // the face a pixel shows
    std::vector<int> side;            // the plane it shows: the box and its axis
    std::vector<std::array<double, 3>> spot;
    Street(rn::SceneClipmapTier tier, rn::GiBounce bounce, rn::FinalGather gather, bool body = true, bool two_storeys = false, std::string_view goes_on = {}, double way = 0, bool flight = false) {
        indoors = two_storeys;
        steps = flight;
        hall = static_cast<float>(way);
        life = goes_on;
        dev = any_device();
        if (!dev) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        if (!renderer->init(error) || !rn::build_gi_scene(*renderer, world, flight ? stairs() : two_storeys ? house(life, way) : street(body), scene, error)) { std::printf("    %s\n", error.c_str()); return; }
        world.get<rn::Camera>(scene.camera)->post_processing = false;
        settings = rn::test_scene_settings();
        settings.width = kWidth; settings.height = kHeight; settings.msaa = 1;
        settings.scene_clipmap = tier; settings.gi_bounce = bounce; settings.final_gather = gather;
        settings.depth_normals_prepass = gather != rn::FinalGather::Off;
        if (body) add("ball", rn::make_sphere(0.5f, 48, 24), {static_cast<float>(kBall[0]), static_cast<float>(kBall[1]), static_cast<float>(kBall[2])}, static_cast<float>(2 * kBallRadius), static_cast<float>(2 * kBallRadius));
        with_ball = body;
        ok = true;
        look();
    }
    // a scene of the caller's own
    Street(rn::SceneClipmapTier tier, const rn::GiSceneDesc& desc, bool card = true) {
        plain = true;
        dev = any_device(card);
        if (!dev) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        if (!renderer->init(error) || !rn::build_gi_scene(*renderer, world, desc, scene, error)) { std::printf("    %s\n", error.c_str()); return; }
        world.get<rn::Camera>(scene.camera)->post_processing = false;
        settings = rn::test_scene_settings();
        settings.width = kWidth; settings.height = kHeight; settings.msaa = 1;
        settings.scene_clipmap = tier; settings.gi_bounce = rn::GiBounce::Pixel; settings.final_gather = rn::FinalGather::Off;
        settings.depth_normals_prepass = false;
        ok = true;
        look();
    }
    bool with_ball = false, indoors = false, steps = false, plain = false;
    std::vector<std::array<float, 3>> colours;  // the last picture's
    void stand_at(const std::array<float, 3>& at, float pitch, float yaw) {
        jage::scene::Transform* t = world.get<jage::scene::Transform>(scene.camera);
        t->position = {at[0], at[1], at[2]};
        t->rotation = rn::quat_from_euler_degrees(pitch, yaw, 0);
    }
    float hall = 0;
    const char* name_of(std::size_t k) const { return steps ? kStairFaces[k] : indoors ? kHouseFaces[k] : kFaces[k]; }
    jage::ecs::Entity add(const char* name, const jage::assets::MeshPrimitive& shape, const jage::schema::Vec3& at, float wide, float high) {
        const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = at;
        t->scale = {wide, high, wide};
        rn::MeshRenderer* m = world.get<rn::MeshRenderer>(e);
        m->mesh.id = 990001 + 10 * added; m->material.id = 990002 + 10 * added;
        ++added;
        renderer->bind_mesh(m->mesh.id, renderer->meshes().add_primitive(std::string("gi-start/") + name, shape));
        rn::GpuMaterial g;
        g.sampler = renderer->textures().sampler();
        g.base_color[0] = g.base_color[1] = g.base_color[2] = 0.5f;
        g.smoothness = 0.1f;
        renderer->bind_material(m->material.id, renderer->materials().add(std::string("gi-start/") + name, g, "Lit", false, false));
        return e;
    }
    std::uint64_t added = 0;
    void drive(float x, float z) {
        jage::scene::Transform* t = world.get<jage::scene::Transform>(scene.camera);
        t->position.x = x; t->position.z = z;
    }
    void place(float x, float z) {
        drive(x, z);
        look();
    }
    // a body and a ball that were not there
    void appear() {
        add("body", rn::make_cube(1), {2.95f, 0.9f, 3.95f}, 0.7f, 1.8f);
        add("ball", rn::make_sphere(0.5f, 48, 24), {static_cast<float>(kBall[0]), static_cast<float>(kBall[1]), static_cast<float>(kBall[2])}, static_cast<float>(2 * kBallRadius), static_cast<float>(2 * kBallRadius));
        with_ball = true;
        scene.desc = street(true);
        look();
    }
    int house_face(std::size_t box, int axis, const std::array<double, 3>& p, const std::array<double, 3>& d, bool lit) const {
        if (lit) return None;
        const bool under = p[0] > kBed[0] && p[0] < kBed[3] && p[2] > kBed[2] && p[2] < kBed[5];
        if (box + 1 == scene.desc.boxes.size() && axis != 1 && d[0] <= 0.0) return SideAway;
        if (box + 1 == scene.desc.boxes.size()) return None;
        if ((box == 1 || box == 2) && axis == 1 && p[1] > kStorey - 0.01) return under ? FloorBelow : Floor;
        if (box == 3) return Ceiling;
        if (box < 4 || axis == 1 || p[1] < kStorey) return None;
        return p[1] < kBed[1] && p[0] < kBed[3] && p[2] < kBed[5] ? WallBehind : Wall;
    }
    static int stair_face(std::size_t box, int axis, const std::array<double, 3>& p, const std::array<double, 3>& d) {
        if (box >= kFlight && axis == 1 && d[1] > 0) return UnderTread;
        if (box >= kFlight && axis == 2 && d[2] < 0) return StepBack;
        if (box == 2 && p[1] < 3.6 && p[2] < 4) return WallBeside;
        return box == 0 ? static_cast<int>(RoomFloor) : static_cast<int>(None);
    }
    // which face every pixel shows
    void look() {
        const rn::Camera& camera = *world.get_read<rn::Camera>(scene.camera);
        const rn::Mat4 m = rn::Extractor::world_matrix(world, scene.camera);
        const std::array<double, 3> sun = rn::gi_sun_direction(scene.desc);
        const auto hit = [&](const std::array<double, 3>& o, const std::array<double, 3>& r, double& t, int& axis) {
            int best = -1;
            t = 1e9;
            for (std::size_t i = 0; i < scene.desc.boxes.size(); ++i) {
                const rn::GiBox& b = scene.desc.boxes[i];
                double in = -1e9, out = 1e9;
                int a = 0;
                for (std::size_t k = 0; k < 3; ++k) {
                    if (std::fabs(r[k]) < 1e-12) { if (o[k] < b.lo[k] || o[k] > b.hi[k]) out = -1e9; continue; }
                    const double p = (b.lo[k] - o[k]) / r[k], q = (b.hi[k] - o[k]) / r[k];
                    if (std::min(p, q) > in) { in = std::min(p, q); a = static_cast<int>(k); }
                    out = std::min(out, std::max(p, q));
                }
                if (in < out && in > 1e-6 && in < t) { t = in; best = static_cast<int>(i); axis = a; }
            }
            return best;
        };
        // whether the lamp's light falls on a point of a plane
        const auto lamp = [&](const std::array<double, 3>& p, int axis, const std::array<double, 3>& d) {
            const std::array<double, 3>& l = scene.desc.lights[0].position;
            const std::array<double, 3> to{l[0] - p[0], l[1] - p[1], l[2] - p[2]};
            double t = 0;
            int other = 0;
            return d[static_cast<std::size_t>(axis)] * to[static_cast<std::size_t>(axis)] < 0 && (hit(p, to, t, other) < 0 || t > 1);
        };
        face.assign(kWidth * kHeight, None);
        side.assign(kWidth * kHeight, -1);
        spot.assign(kWidth * kHeight, {});
        for (std::uint32_t y = 0; y < kHeight; ++y) for (std::uint32_t x = 0; x < kWidth; ++x) {
            const rn::Ray r = rn::screen_point_to_ray(camera, m, kWidth, kHeight, {static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f});
            const std::array<double, 3> o{static_cast<double>(r.origin.x), static_cast<double>(r.origin.y), static_cast<double>(r.origin.z)}, d{static_cast<double>(r.direction.x), static_cast<double>(r.direction.y), static_cast<double>(r.direction.z)};
            double t = 0, s = 0;
            int axis = 0, other = 0;
            const int box = hit(o, d, t, axis);
            const std::size_t i = y * kWidth + x;
            if (with_ball) {
                std::array<double, 3> c{o[0] - kBall[0], o[1] - kBall[1], o[2] - kBall[2]};
                const double b = c[0] * d[0] + c[1] * d[1] + c[2] * d[2], q = b * b - (c[0] * c[0] + c[1] * c[1] + c[2] * c[2] - kBallRadius * kBallRadius);
                if (q > 0 && -b - std::sqrt(q) > 0 && (box < 0 || -b - std::sqrt(q) < t)) { face[i] = Ball; continue; }
            }
            if (box < 0 || t > 40) continue;
            const std::array<double, 3> p{o[0] + d[0] * t - d[0] * 1e-3, o[1] + d[1] * t - d[1] * 1e-3, o[2] + d[2] * t - d[2] * 1e-3};
            const bool lit = d[static_cast<std::size_t>(axis)] * sun[static_cast<std::size_t>(axis)] < 0 && hit(p, sun, s, other) < 0;
            side[i] = box * 3 + axis;
            spot[i] = p;
            if (plain) face[i] = lit ? static_cast<int>(None) : 0;
            else if (steps) face[i] = lamp(p, axis, d) ? static_cast<int>(None) : stair_face(static_cast<std::size_t>(box), axis, p, d);
            else if (indoors) face[i] = house_face(static_cast<std::size_t>(box), axis, p, d, lit);
            else if (box == 0) face[i] = lit ? SunlitGround : ShadedGround;
            else if (box == 29) face[i] = lit ? None : Body;
            else if (axis == 0) face[i] = d[0] > 0 ? ShadedWall : lit ? SunlitWall : None;
        }
    }
    // what goes on in a house: s the sun creeps, m a figure walks about downstairs, l a flame flickers there, f one outside that lights nothing in it
    std::string life;
    jage::ecs::Entity figure;
    std::uint32_t lived = 0, crept = 0;
    bool stands = false;
    // the sun stands from here on, so that the settled picture has the same one
    void stand() {
        stands = true;
        if (life.find('s') != std::string::npos) scene.desc.sun_yaw += 0.0052f * static_cast<float>(crept);
        look();
    }
    void live() {
        ++lived;
        const auto has = [&](char c) { return life.find(c) != std::string::npos; };
        if (has('s') && !stands) world.get<jage::scene::Transform>(scene.sun)->rotation = rn::quat_from_euler_degrees(scene.desc.sun_pitch, scene.desc.sun_yaw + 0.0052f * static_cast<float>(++crept), 0);
        for (std::size_t i = 0; i < scene.lights.size(); ++i) world.get<rn::Light>(scene.lights[i])->intensity = scene.desc.lights[i].lumen * (lived % 2 != 0 ? 1.05f : 0.95f);
        if (!has('m')) return;
        if (lived == 1) figure = add("figure", rn::make_cube(1), {0, 0.85f, -2}, 0.5f, 1.7f);
        world.get<jage::scene::Transform>(figure)->position.x = 1.5f * static_cast<float>(std::sin(static_cast<double>(lived) / 90));
    }
    bool draw(std::vector<float>& green, bool still = false) {
        if (!still && !life.empty()) live();
        std::vector<float> px;
        world.advance_tick();
        if (!renderer->render_to_float(world, settings, px, error) || px.size() != kWidth * kHeight * 4) { std::printf("    %s\n", error.c_str()); return false; }
        green.resize(px.size() / 4);
        colours.resize(green.size());
        for (std::size_t i = 0; i < green.size(); ++i) {
            green[i] = px[i * 4 + 1];
            colours[i] = {px[i * 4], px[i * 4 + 1], px[i * 4 + 2]};
            if (!std::isfinite(green[i])) { std::printf("    nonfinite pixel %zu\n", i); return false; }
        }
        return true;
    }
    bool settle() {
        std::uint32_t frames = 0;
        if (rn::settle_clipmap(*renderer, world, settings, 6000, frames, error)) return true;
        std::printf("    %s\n", error.c_str());
        return false;
    }
    std::array<double, FaceCount> means(const std::vector<float>& v) const {
        std::array<double, FaceCount> sum{}, n{};
        for (std::size_t i = 0; i < v.size(); ++i) if (face[i] != None) { sum[static_cast<std::size_t>(face[i])] += static_cast<double>(v[i]); n[static_cast<std::size_t>(face[i])] += 1; }
        for (std::size_t k = 0; k < FaceCount; ++k) sum[k] = n[k] > 0 ? sum[k] / n[k] : 0;
        return sum;
    }
    // the largest step between two neighbouring pixels of a face that the settled picture has not, over the face's settled mean; and where
    double edge(const std::vector<float>& v, const std::vector<float>& rest, int which, std::array<std::uint32_t, 2>& at) const {
        const double mean = means(rest)[static_cast<std::size_t>(which)];
        double most = 0;
        for (std::uint32_t y = 1; y + 1 < kHeight; ++y) for (std::uint32_t x = 1; x + 1 < kWidth; ++x) {
            const std::size_t i = y * kWidth + x;
            for (const std::size_t j : {i + 1, i + kWidth}) {
                bool same = face[i] == which && side[i] == side[j];
                for (const std::size_t n : {i - 1, i + 1, i - kWidth, i + kWidth, j + 1, j + kWidth}) same = same && n < face.size() && face[n] == which;
                if (!same) continue;
                const double d = std::fabs(static_cast<double>(v[j] - v[i]) - static_cast<double>(rest[j] - rest[i])) / mean;
                if (d > most) { most = d; at = {x, y}; }
            }
        }
        return most;
    }
    // the share of a face's pixels that hold less than a tenth of the settled picture's light
    double black(const std::vector<float>& v, const std::vector<float>& rest, int which) const {
        double n = 0, dark = 0;
        for (std::size_t i = 0; i < v.size(); ++i) if (face[i] == which) { n += 1; dark += v[i] < 0.1f * rest[i] ? 1 : 0; }
        return n > 0 ? dark / n : 0;
    }
    // The dark strips of a settled picture: pixels under half the mean of the plane they lie on, per face; prints them and the cells round the darkest of each. Their share of a face's pixels at most.
    double strips(const std::vector<float>& v) {
        std::map<int, std::array<double, 2>> planes;
        for (std::size_t i = 0; i < v.size(); ++i) if (face[i] != None) { std::array<double, 2>& m = planes[side[i]]; m[0] += static_cast<double>(v[i]); m[1] += 1; }
        double most = 0;
        for (int k = 0; k < FaceCount; ++k) {
            std::size_t n = 0, dark = 0, darkest = 0;
            double least = 1e9;
            for (std::size_t i = 0; i < v.size(); ++i) {
                if (face[i] != k || planes[side[i]][1] < 40) continue;
                ++n;
                const double share = static_cast<double>(v[i]) * planes[side[i]][1] / std::max(planes[side[i]][0], 1e-12);
                dark += share < 0.5 ? 1 : 0;
                if (share < least) { least = share; darkest = i; }
            }
            if (n == 0) continue;
            most = std::max(most, static_cast<double>(dark) / static_cast<double>(n));
            std::printf("    %s: mean %.5f, %zu of %zu pixels under half their plane's mean, the darkest at %.3f of it (%zu,%zu; step %d)\n", name_of(static_cast<std::size_t>(k)), means(v)[static_cast<std::size_t>(k)], dark, n, least, darkest % kWidth,
                        darkest / kWidth, side[darkest] / 3 - static_cast<int>(kFlight));
            if (least < 0.5) around(spot[darkest], side[darkest] % 3 == 0 ? std::array<double, 3>{1, 0, 0} : k == UnderTread ? std::array<double, 3>{0, -1, 0} : side[darkest] % 3 == 1 ? std::array<double, 3>{0, 1, 0} : std::array<double, 3>{0, 0, 1});
        }
        return most;
    }
    // the eight cells of the finest level a surface point reads: weight, sky, bounce, whether they hold light, the trace origin before the surface, the solid voxels and the reach word
    void around(const std::array<double, 3>& p, const std::array<double, 3>& n) {
        rn::SceneClipmap::Readback rb;
        if (renderer->scene_clipmap() == nullptr || !renderer->scene_clipmap()->read_level(0, rb, error)) { std::printf("      %s\n", error.c_str()); return; }
        const double cs = rn::scene_clipmap_voxel_size(0) * rn::kClipmapCell;
        const std::int32_t cc = static_cast<std::int32_t>(rb.cells), nv = static_cast<std::int32_t>(rb.voxels);
        std::array<double, 3> c{}, f{};
        std::array<std::int32_t, 3> base{};
        for (std::size_t k = 0; k < 3; ++k) { c[k] = p[k] / cs + n[k] * 0.25; base[k] = static_cast<std::int32_t>(std::floor(c[k] - 0.5)); f[k] = c[k] - 0.5 - base[k]; }
        std::printf("      at %.3f %.3f %.3f, normal %.0f %.0f %.0f\n", p[0], p[1], p[2], n[0], n[1], n[2]);
        const auto wrap = [](std::int32_t v, std::int32_t m) { return static_cast<std::size_t>((v % m + m) % m); };
        for (int k = 0; k < 8; ++k) {
            const std::array<std::int32_t, 3> o{k & 1, (k >> 1) & 1, k >> 2}, cell{base[0] + o[0], base[1] + o[1], base[2] + o[2]};
            const std::size_t at = (wrap(cell[2], cc) * static_cast<std::size_t>(cc) + wrap(cell[1], cc)) * static_cast<std::size_t>(cc) + wrap(cell[0], cc);
            const std::uint32_t reach = rb.reach[at], q = (reach >> 26u) & 7u;
            double weight = 1, front = 0.25, before = 0;
            for (std::size_t a = 0; a < 3; ++a) {
                weight *= o[a] != 0 ? f[a] : 1 - f[a];
                front += (cell[a] + 0.5 - c[a]) * n[a];
                before += (cell[a] + (((q >> a) & 1u) + 0.5) * 0.5 - c[a]) * n[a];
            }
            std::uint32_t solid = 0;
            for (std::uint32_t b = 0; b < 8; ++b) {
                const std::size_t x = wrap(cell[0] * 2 + static_cast<std::int32_t>(b & 1u), nv), y = wrap(cell[1] * 2 + static_cast<std::int32_t>((b >> 1u) & 1u), nv), z = wrap(cell[2] * 2 + static_cast<std::int32_t>(b >> 2u), nv);
                const std::size_t word = (z * static_cast<std::size_t>(nv) + y) * static_cast<std::size_t>(nv / 8) + x / 8;
                if (((rb.distance[word] >> (4 * (x & 7u))) & 15u) == 0) solid |= 1u << b;
            }
            std::printf("        %d%d%d w %.3f sky %7.3f bounce %.5f %s origin %u at %+.2f before, solid %02x, reach %08x\n", o[0], o[1], o[2], weight * std::clamp(front, 0.0, 1.0), rn::clipmap_half_to_double(rb.sky[at * 4]),
                        rb.bounce.empty() ? -1.0 : rn::clipmap_half_to_double(rb.bounce[at * 4 + 1]), !rb.bounce_dir.empty() && rb.bounce_dir[at * 4 + 3] >= 128 ? "lit" : "-", q, before, solid, reach);
        }
    }
};

constexpr std::array<float, 3> kEye{-1.5f, 1.6f, 10};
struct Tier { rn::SceneClipmapTier tier; const char* name; };
constexpr std::array<Tier, 3> kTiers{{{rn::SceneClipmapTier::Low, "low"}, {rn::SceneClipmapTier::Medium, "medium"}, {rn::SceneClipmapTier::High, "high"}}};
bool ready(Street& s, const char* what) {
    if (!jage::test::require_graphics_device(s.dev, what) || rn::refusal_test::skips(*s.dev, s.settings.gi_bounce == rn::GiBounce::Off ? "gi.scene_clipmap" : "gi.bounce")) return false;
    JAGE_CHECK(s.ok);
    return s.ok;
}
}  // namespace

// the largest deviation of a face's mean, edge the settled picture has not and step between two frames that pass, as shares of the settled mean
constexpr double kFar = 0.08, kPatch = 0.15, kStep = 0.03;

// How far a run of frames is from the picture it settles on: the worst mean of a face, the worst edge the settled picture has not, and the largest step of a
// face's mean from one frame to the next, as shares of the settled mean, each with the frame and the face it was found in.
struct Worst { double value = 0; std::size_t frame = 0; int face = 0; void take(double v, std::size_t f, int k) { if (v > value) *this = {v, f, k}; } };
struct Run {
    bool first_history = false;
    std::map<std::size_t, std::vector<float>> seen;
    std::vector<std::array<double, FaceCount>> all;
    bool draw(Street& s, std::size_t frames, const std::vector<std::size_t>& at) {
        std::vector<float> v;
        for (std::size_t f = 0; f < frames; ++f) {
            if (!s.draw(v)) return false;
            if (all.empty()) first_history = s.renderer->stats().gi_history_used;
            all.push_back(s.means(v));
            if (std::find(at.begin(), at.end(), all.size()) != at.end()) {
                seen[all.size()] = v;
                if (const auto* c = s.renderer->scene_clipmap(); c && (s.indoors || all.size() <= 5)) {
                    const auto& st = c->stats();
                    std::printf("    frame %zu: uploaded %u, traced %u, pending %u, moving %u, first light %u, walk %u/%u/%u, events %u, rounds %u, walks %u\n",
                                all.size(), st.bricks_uploaded, st.cells_traced, st.pending_tasks, st.windows_moving, st.light_first, st.light_shares[0], st.light_shares[1], st.light_shares[2], st.light_events, st.light_rounds, st.light_walks_owed);
                    for (std::uint32_t l = 0; l < 2; ++l) {
                        const auto& a = st.valid[l];
                        const auto& b = st.lit[l];
                        std::printf("      level %u built %d, valid %d %d %d to %d %d %d, lit %d %d %d to %d %d %d\n",
                                    l, int(st.built[l]), a[0], a[1], a[2], a[3], a[4], a[5], b[0], b[1], b[2], b[3], b[4], b[5]);
                    }
                }
            }
        }
        return true;
    }
};
constexpr std::size_t kCalm = 12;  // frames after a start, a cut or an arrival in which a face may still go to its light in steps: a fifth of a second
struct Found { Worst mean, edge, black, step, late; };  // late: the largest step past kCalm
Found compare(const Street& s, const Run& run, const std::vector<float>& rest, std::size_t from) {
    Found out;
    const bool complete = !run.seen.empty() && rest.size() == s.face.size() &&
                          std::all_of(run.seen.begin(), run.seen.end(), [&](const auto& shot) { return shot.second.size() == rest.size(); });
    JAGE_CHECK(complete);
    if (!complete) return out;
    const std::array<double, FaceCount> r = s.means(rest);
    for (std::size_t k = 0; k < FaceCount; ++k) {
        if (r[k] <= 0) continue;
        const int face = static_cast<int>(k);
        for (const auto& [f, v] : run.seen) {
            if (f < from) continue;
            std::array<std::uint32_t, 2> at{};
            out.mean.take(std::fabs(s.means(v)[k] / r[k] - 1), f, face);
            const double edge = s.edge(v, rest, face, at);
            if (edge >= kPatch && edge > out.edge.value) {
                const std::size_t i = at[1] * s.kWidth + at[0];
                const auto& p = s.spot[i];
                std::printf("    point %.4f %.4f %.4f, plane %d\n", p[0], p[1], p[2], s.side[i]);
                std::printf("    frame %zu, %s at (%u,%u) and right, below %.5f %.5f %.5f, settled %.5f %.5f %.5f\n", f, s.name_of(k), at[0], at[1],
                            static_cast<double>(v[i]), static_cast<double>(v[i + 1]), static_cast<double>(v[i + s.kWidth]),
                            static_cast<double>(rest[i]), static_cast<double>(rest[i + 1]), static_cast<double>(rest[i + s.kWidth]));
            }
            out.edge.take(edge, f, face);
            out.black.take(s.black(v, rest, face), f, face);
        }
        for (std::size_t f = std::max<std::size_t>(from, 1); f < run.all.size(); ++f) (f < kCalm ? out.step : out.late).take(std::fabs(run.all[f][k] - run.all[f - 1][k]) / r[k], f + 1, face);
    }
    std::printf("    from frame %zu on: %s %.1f%% off in frame %zu; an edge of %.1f%% on %s in frame %zu; a step of %.1f%% on %s in frame %zu; then one of %.1f%% on %s in frame %zu; %.1f%% of %s black\n", from, s.name_of(static_cast<std::size_t>(out.mean.face)),
                100 * out.mean.value, out.mean.frame, 100 * out.edge.value, s.name_of(static_cast<std::size_t>(out.edge.face)), out.edge.frame, 100 * out.step.value, s.name_of(static_cast<std::size_t>(out.step.face)), out.step.frame,
                100 * out.late.value, s.name_of(static_cast<std::size_t>(out.late.face)), out.late.frame, 100 * out.black.value, s.name_of(static_cast<std::size_t>(out.black.face)));
    for (const auto& [f, v] : run.seen) {
        const std::array<double, FaceCount> m = s.means(v);
        std::printf("      %5zu", f);
        for (std::size_t k = 0; k < FaceCount; ++k) { std::array<std::uint32_t, 2> at{}; const double e = r[k] > 0 ? s.edge(v, rest, static_cast<int>(k), at) : 0; std::printf(" | %5.1f e%5.1f", r[k] > 0 ? 100 * (m[k] / r[k] - 1) : 0.0, 100 * e); }
        std::printf("\n");
    }
    return out;
}

JAGE_TEST(gistart, the_street_with_sky_visibility_alone_has_its_shade_from_the_first_frame) {
    Jobs jobs;
    Street s(rn::SceneClipmapTier::High, rn::GiBounce::Off, rn::FinalGather::Off);
    if (!ready(s, "the first frames with sky visibility alone")) return;
    Run run;
    JAGE_CHECK(run.draw(s, 2400, {1, 30, 75, 90, 150, 300, 600, 1200, 2400}));
    std::vector<float> rest;
    JAGE_CHECK(s.settle() && s.draw(rest, true));
    const auto means = s.means(rest);
    JAGE_CHECK(means[Body] > 0 && means[Ball] > 0);
    const Found found = compare(s, run, rest, 1);
    JAGE_CHECK(found.mean.value < kFar);
    JAGE_CHECK(found.edge.value < kPatch);
    JAGE_CHECK(found.step.value < kFar);
    JAGE_CHECK(found.late.value < kStep);
}

// A start and a cut in a street with a shaded side: from the first frame on no face is far from its settled light, none shows a patch, and none steps again.
JAGE_TEST(gistart, a_street_has_its_settled_light_from_the_first_frame_after_a_start_and_a_cut) {
    Jobs jobs;
    Street s(rn::SceneClipmapTier::High, rn::GiBounce::Pixel, rn::FinalGather::Off);
    if (!ready(s, "the first frames of a street")) return;
    std::vector<float> rest;
    for (const bool cut : {false, true}) {
        if (cut) {
            s.place(kEye[0], 300);
            JAGE_CHECK(s.settle());
            s.place(kEye[0], kEye[2]);
        }
        std::printf("    after a %s\n", cut ? "cut" : "start");
        Run run;
        JAGE_CHECK(run.draw(s, 540, {1, 4, 6, 10, 20, 40, 75, 100, 150, 200, 280, 400, 510, 540}));
        JAGE_CHECK(s.settle() && s.draw(rest, true));
        const Found found = compare(s, run, rest, 1);
        JAGE_CHECK(found.mean.value < kFar);
        JAGE_CHECK(found.edge.value < kPatch);
        JAGE_CHECK(found.step.value < kFar);
        JAGE_CHECK(found.late.value < kStep);
    }
}

// A body and a ball that appear in the settled street.
JAGE_TEST(gistart, a_body_that_appears_stands_in_its_settled_light_from_the_first_frame) {
    Jobs jobs;
    Street s(rn::SceneClipmapTier::High, rn::GiBounce::Pixel, rn::FinalGather::Off, false);
    if (!ready(s, "a body that appears in a street")) return;
    JAGE_CHECK(s.settle());
    s.appear();
    Run run;
    JAGE_CHECK(run.draw(s, 120, {1, 5, 8, 12, 20, 30, 45, 60, 90, 120}));
    std::vector<float> rest;
    JAGE_CHECK(s.settle() && s.draw(rest, true));
    const Found found = compare(s, run, rest, 1);
    JAGE_CHECK(found.mean.value < kFar);
    JAGE_CHECK(found.edge.value < kPatch);
}

// 80 m along the shaded houses at 15 m/s: the finer levels fall behind and live on the cells around the camera.
JAGE_TEST(gistart, a_ride_along_walls_at_15_metres_a_second_keeps_their_settled_light) {
    Jobs jobs;
    Street s(rn::SceneClipmapTier::High, rn::GiBounce::Pixel, rn::FinalGather::Off);
    if (!ready(s, "a ride along walls")) return;
    JAGE_CHECK(s.settle());
    constexpr std::array<std::size_t, 4> kAt{120, 200, 280, 320};
    std::map<std::size_t, std::vector<float>> seen;
    std::vector<float> v;
    for (std::size_t f = 1; f <= kAt.back(); ++f) {
        s.drive(kEye[0], kEye[2] - 0.25f * static_cast<float>(f));
        JAGE_CHECK(s.draw(v));
        if (std::find(kAt.begin(), kAt.end(), f) != kAt.end()) seen[f] = v;
    }
    for (const auto& [f, picture] : seen) {
        s.place(kEye[0], kEye[2] - 0.25f * static_cast<float>(f));
        std::vector<float> rest;
        JAGE_CHECK(s.settle() && s.draw(rest, true));
        Run run;
        run.seen[f] = picture;
        const Found found = compare(s, run, rest, 1);
        JAGE_CHECK(found.mean.value < kFar);
        JAGE_CHECK(found.edge.value < kPatch);
    }
}

// The final gather starts in the light the cells hold and stays there while the levels are built.
JAGE_TEST(gistart, the_final_gather_starts_in_the_settled_light_and_keeps_it_while_the_levels_are_built) {
    Jobs jobs;
    Street s(rn::SceneClipmapTier::High, rn::GiBounce::Pixel, rn::FinalGather::High);
    if (!ready(s, "the final gather's first frames")) return;
    Run run;
    JAGE_CHECK(run.draw(s, 400, {5, 8, 12, 20, 60, 120, 200, 300, 400}));
    JAGE_CHECK(s.renderer->stats().final_gather == rn::FinalGather::High && s.renderer->stats().gi_history_used);
    std::vector<float> rest;
    JAGE_CHECK(s.settle());
    for (int i = 0; i < 60; ++i) JAGE_CHECK(s.draw(rest, true));
    JAGE_CHECK(compare(s, run, rest, 5).mean.value < kFar);
    // and after a cut nobody told the renderer of
    s.place(-1.5f, 300);
    JAGE_CHECK(s.settle());
    for (int i = 0; i < 60; ++i) JAGE_CHECK(s.draw(rest, true));
    s.place(-1.5f, 10);
    Run cut;
    JAGE_CHECK(cut.draw(s, 200, {5, 8, 12, 20, 60, 120, 200}));
    JAGE_CHECK(!cut.first_history);
    JAGE_CHECK(s.renderer->stats().final_gather == rn::FinalGather::High && s.renderer->stats().gi_history_used);
    JAGE_CHECK(s.settle());
    for (int i = 0; i < 60; ++i) JAGE_CHECK(s.draw(rest, true));
    JAGE_CHECK(compare(s, cut, rest, 5).mean.value < kFar);
}

JAGE_TEST(gistart, a_cut_uses_the_lamps_of_the_new_window_on_its_first_frame) {
    Jobs jobs;
    Street s(rn::SceneClipmapTier::High, rn::GiBounce::Pixel, rn::FinalGather::Off, false, false, {}, 0, true);
    if (!ready(s, "the lamp above the stairs after a cut")) return;
    const auto eye = s.scene.desc.eye;
    std::vector<float> pixels;
    for (const bool away : {false, true, false}) {
        s.drive(eye[0], away ? 300.0f : eye[2]);
        JAGE_CHECK(s.draw(pixels));
        const auto* clipmap = s.renderer->scene_clipmap();
        JAGE_CHECK(clipmap != nullptr);
        if (!clipmap) return;
        const auto& st = clipmap->stats();
        std::printf("    %s: %u lamps, %u bricks lit\n", away ? "outside" : "stairs", st.light_lights, st.light_bricks);
        JAGE_CHECK(st.light_lights == (away ? 0u : 1u));
        if (!away) JAGE_CHECK(st.light_bricks > 0);
    }
}

namespace {
// A dwelling of three storeys in a thin sheet of ground: a cellar with one lamp, a narrow stairwell, closed rooms with one window of 1 x 1.1 m each and
// a low sun. Sun and lamp are red, the sky is green, so the picture says which of them a point holds.
constexpr double kInner = 0.12;
rn::GiSceneDesc dwelling(std::array<double, 2> window = {0, 1}) {
    rn::GiSceneDesc d;
    d.kind = rn::GiSceneKind::Bleed;
    const std::array<double, 3> light{0.7, 0.7, 0.7}, wood{0.45, 0.45, 0.45}, earth{0.4, 0.4, 0.4};
    const auto box = [&](std::array<double, 3> lo, std::array<double, 3> hi, const std::array<double, 3>& a) { d.boxes.push_back({lo, hi, a}); };
    // the ground round the cellar
    box({-40, -0.06, -40}, {40, 0, -4.2}, earth);
    box({-40, -0.06, 10.2}, {40, 0, 40}, earth);
    box({-40, -0.06, -4.2}, {-4.2, 0, 10.2}, earth);
    box({4.2, -0.06, -4.2}, {40, 0, 10.2}, earth);
    // floors with the stairwell's opening, the cellar's without one, and the roof
    box({-4.24, -2.9, -4.24}, {4.24, -2.6, 10.24}, wood);
    box({-4.24, 5.5, -4.24}, {4.24, 5.8, 10.24}, light);
    for (const double y : {-0.3, 2.6}) {
        box({-4, y, -4}, {4, y + 0.3, 3.5}, wood);
        box({-2.9, y, 3.5}, {4, y + 0.3, 7.5}, wood);
        box({-4, y, 7.5}, {4, y + 0.3, 10}, wood);
    }
    // the outer walls; the one to the sun has two rows of windows
    box({-4.24, -2.6, -4.24}, {-4, 5.5, 10.24}, light);
    box({-4, -2.6, -4.24}, {4, 5.5, -4}, light);
    box({-4, -2.6, 10}, {-2.9, 5.5, 10.24}, light);
    box({-1.9, -2.6, 10}, {4, 5.5, 10.24}, light);
    box({-2.9, -2.6, 10}, {-1.9, 0, 10.24}, light);  // the house door's opening
    box({-2.9, 2.1, 10}, {-1.9, 5.5, 10.24}, light);
    const std::array<std::array<double, 2>, 5> piers{{{-4.24, window[0]}, window, {window[1], 5 + window[0]}, {5 + window[0], 5 + window[1]}, {5 + window[1], 10.24}}};
    for (std::size_t i = 0; i < piers.size(); ++i) {
        const double a = piers[i][0], b = piers[i][1];
        if (i % 2 == 0) { box({4, -2.6, a}, {4.24, 5.5, b}, light); continue; }
        box({4, -2.6, a}, {4.24, 0.9, b}, light);
        box({4, 2, a}, {4.24, 3.8, b}, light);
        box({4, 4.9, a}, {4.24, 5.5, b}, light);
    }
    // the partitions of every storey: the stairwell's, the rooms' with a doorway each
    for (const double y : {-2.6, 0.0, 2.9}) {
        const double top = y < -1 ? -0.3 : y + 2.6;
        box({-2.9, y, 3.5}, {-2.9 + kInner, top, 7.5}, light);
        box({-2.9, y, 7.4}, {0, top, 7.5}, light);
        box({0.9, y, 7.4}, {4, top, 7.5}, light);
        box({0, y + 2, 7.4}, {0.9, top, 7.5}, light);
        box({-4, y, 3}, {-3.9, top, 3.1}, light);
        box({-2.9, y, 3}, {4, top, 3.1}, light);
        box({-0.6, y, -4}, {-0.5, top, 1.9}, light);
        box({-0.6, y, 2.8}, {-0.5, top, 3}, light);
        box({-0.6, y + 2, 1.9}, {-0.5, top, 2.8}, light);
        box({-0.5, y, -1.6}, {4, top, -1.5}, light);
    }
    // two flights of stairs
    for (const double y : {-2.6, 0.0}) for (int i = 0; i < 14; ++i) {
        const double rise = (y < -1 ? 2.6 : 2.9) / 14, z = 3.6 + 0.27 * i;
        box({-4, y + rise * i, z}, {-2.9, y + rise * (i + 1), z + 0.29}, wood);
    }
    // what stands in the rooms: a bed, a wardrobe 8 cm before a wall, in the cellar a shelf 30 cm before the outer wall and a chest 5 cm before it
    box({0.4, 3.2, -1.2}, {2, 3.45, 0.6}, wood);
    box({-0.42, 2.9, -1.3}, {0.1, 4.9, -0.2}, wood);
    box({3.2, -2.6, -3}, {3.7, -0.8, -1}, wood);
    box({3.2, -2.6, 0}, {3.95, -1.6, 1.2}, wood);
    d.lights.push_back({{1, -0.6, -2}, 9, 500, {1, 0, 0}});
    d.sun = true; d.sun_pitch = -12; d.sun_yaw = 100; d.sun_color = {1, 0, 0};
    d.sky = {0, 0.5, 0};
    d.eye = {1, -1, -2.5f}; d.ev100 = 12;
    return d;
}
// from the cellar through the garden and the ground floor to the closed room upstairs, 8 cm a frame
constexpr std::array<std::array<float, 3>, 14> kPath{{{1, -1, -2.5f}, {-1.5f, -1, 2.4f}, {-3.4f, -1, 3.4f}, {-3.4f, 1.6f, 7.6f}, {-2.4f, 1.6f, 9}, {-2.4f, 1.6f, 14}, {-2.4f, 1.6f, 9}, {0.4f, 1.6f, 8}, {0.4f, 1.6f, 4},
                                                      {-3.4f, 1.6f, 3.3f}, {-3.4f, 4.5f, 7.6f}, {0.4f, 4.5f, 8.2f}, {0.4f, 4.5f, 5}, {3.3f, 4.5f, -1}}};
constexpr float kPace = 0.08f;
// at 4.2 m a second from the garden through the ground floor to the same room
constexpr std::array<std::array<float, 3>, 9> kRun{{{-2.4f, 1.6f, 22}, {-2.4f, 1.6f, 9}, {0.4f, 1.6f, 8}, {0.4f, 1.6f, 4}, {-3.4f, 1.6f, 3.3f}, {-3.4f, 4.5f, 7.6f}, {0.4f, 4.5f, 8.2f}, {0.4f, 4.5f, 5}, {3.3f, 4.5f, -1}}};
constexpr float kRunPace = 0.14f;
constexpr std::array<double, 2> kNarrow{0.55, 1.45};
std::vector<std::array<float, 3>> walk(std::span<const std::array<float, 3>> points, float pace) {
    std::vector<std::array<float, 3>> out;
    float over = 0;
    for (std::size_t i = 0; i + 1 < points.size(); ++i) {
        const std::array<float, 3>&a = points[i], &b = points[i + 1];
        const float l = std::sqrt((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]) + (b[2] - a[2]) * (b[2] - a[2]));
        for (float t = over; t < l; t += pace) { out.push_back({a[0] + (b[0] - a[0]) * t / l, a[1] + (b[1] - a[1]) * t / l, a[2] + (b[2] - a[2]) * t / l}); over = t + pace - l; }
    }
    out.push_back(points.back());
    return out;
}
// Whose place every cell's sky and light belong to, followed frame by frame from the work the planner orders. It starts from a settled clipmap.
struct Places {
    enum What : std::size_t { Sky, Gathered, Shown };
    static constexpr std::uint64_t kNone = 0;  // the cell says that it holds nothing
    std::int32_t cells = 0;
    std::array<std::array<std::vector<std::uint64_t>, 3>, rn::kClipmapMaxLevels> of;
    std::size_t frame = 0;
    // cells of another place: a neighbour the bounce filter took, light and sky inside the boxes that readers take; and light that is none there
    std::size_t filtered = 0, light = 0, sky = 0, dark = 0;
    std::size_t most = 0;  // bricks whose means a frame filtered
    std::array<std::size_t, 4> first{};
    static std::uint64_t key(std::int32_t x, std::int32_t y, std::int32_t z) {
        const auto part = [](std::int32_t v) { return static_cast<std::uint64_t>(static_cast<std::uint32_t>(v + (1 << 20)) & 0x1fffffu); };
        return (1ull << 63) | part(x) | (part(y) << 21) | (part(z) << 42);
    }
    std::size_t texel(std::int32_t x, std::int32_t y, std::int32_t z) const {
        const auto wrap = [c = cells](std::int32_t v) { return static_cast<std::size_t>((v % c + c) % c); };
        return (wrap(z) * static_cast<std::size_t>(cells) + wrap(y)) * static_cast<std::size_t>(cells) + wrap(x);
    }
    template <class Visit> static void each(const rn::ClipmapInt3& lo, const rn::ClipmapInt3& hi, const Visit& visit) {
        for (std::int32_t z = lo.z; z < hi.z; ++z) for (std::int32_t y = lo.y; y < hi.y; ++y) for (std::int32_t x = lo.x; x < hi.x; ++x) visit(x, y, z);
    }
    static rn::ClipmapInt3 window(const rn::SceneClipmap& m, std::uint32_t l) { const rn::ClipmapInt3 o = m.window_origin(l); return {o.x / 2, o.y / 2, o.z / 2}; }
    explicit Places(const rn::SceneClipmap& m) : cells(static_cast<std::int32_t>(rn::scene_clipmap_tier_params(m.stats().tier).voxels) / 2) {
        for (std::uint32_t l = 0; l < m.stats().levels; ++l) {
            const rn::ClipmapInt3 o = window(m, l);
            for (std::vector<std::uint64_t>& w : of[l]) w.assign(static_cast<std::size_t>(cells) * static_cast<std::size_t>(cells) * static_cast<std::size_t>(cells), kNone);
            each(o, {o.x + cells, o.y + cells, o.z + cells}, [&](std::int32_t x, std::int32_t y, std::int32_t z) { for (std::vector<std::uint64_t>& w : of[l]) w[texel(x, y, z)] = key(x, y, z); });
        }
    }
    void follow(const rn::SceneClipmap& m) {
        ++frame;
        const rn::SceneClipmapStats& st = m.stats();
        const auto count = [&](std::size_t& n, std::size_t which) { if (n++ == 0) first[which] = frame; };
        for (const rn::ClipmapTraceBox& b : m.last_forgets()) each(b.lo, b.hi, [&](std::int32_t x, std::int32_t y, std::int32_t z) { of[b.level][Sky][texel(x, y, z)] = kNone; });
        for (const rn::ClipmapTraceBox& b : m.last_traces()) each(b.lo, b.hi, [&](std::int32_t x, std::int32_t y, std::int32_t z) { of[b.level][Sky][texel(x, y, z)] = key(x, y, z); });
        std::array<std::array<rn::ClipmapInt3, 4>, rn::kClipmapMaxLevels> box{};  // the traced cells and the lit ones, absolute
        for (std::uint32_t l = 0; l < st.levels; ++l) {
            const rn::ClipmapInt3 o = window(m, l);
            const std::array<std::int32_t, 6>&v = st.valid[l], &t = st.lit[l];
            box[l] = {{{v[0] + o.x, v[1] + o.y, v[2] + o.z}, {v[3] + o.x, v[4] + o.y, v[5] + o.z}, {t[0] + o.x, t[1] + o.y, t[2] + o.z}, {t[3] + o.x, t[4] + o.y, t[5] + o.z}}};
        }
        const auto in = [&](std::uint32_t l, std::size_t which, std::int32_t x, std::int32_t y, std::int32_t z) {
            const rn::ClipmapInt3 &lo = box[l][which], &hi = box[l][which + 1];
            return x >= lo.x && y >= lo.y && z >= lo.z && x < hi.x && y < hi.y && z < hi.z;
        };
        constexpr std::int32_t kSide = static_cast<std::int32_t>(rn::kClipmapCellsPerBrick);
        const auto brick = [](const rn::ClipmapLightWork::Brick& b, std::int32_t more, const auto& visit) {
            each({b.at.x * kSide - more, b.at.y * kSide - more, b.at.z * kSide - more}, {(b.at.x + 1) * kSide + more, (b.at.y + 1) * kSide + more, (b.at.z + 1) * kSide + more}, visit);
        };
        const rn::ClipmapLightWork work = m.last_light();
        most = std::max(most, work.filtered.size());
        for (const auto& b : work.gathered) brick(b, 0, [&](std::int32_t x, std::int32_t y, std::int32_t z) { of[b.level][Gathered][texel(x, y, z)] = b.part && !in(b.level, 0, x, y, z) ? kNone : key(x, y, z); });
        for (const auto& b : work.filtered) {
            brick(b, 1, [&](std::int32_t x, std::int32_t y, std::int32_t z) {
                const std::uint64_t held = of[b.level][Gathered][texel(x, y, z)];
                if (in(b.level, b.part ? 0 : 2, x, y, z) && held != kNone && held != key(x, y, z)) count(filtered, 0);
            });
            brick(b, 0, [&](std::int32_t x, std::int32_t y, std::int32_t z) { of[b.level][Shown][texel(x, y, z)] = of[b.level][Gathered][texel(x, y, z)]; });
        }
        for (std::uint32_t l = 0; l < st.levels; ++l) {
            each(box[l][0], box[l][1], [&](std::int32_t x, std::int32_t y, std::int32_t z) { if (const std::uint64_t held = of[l][Sky][texel(x, y, z)]; held != kNone && held != key(x, y, z)) count(sky, 2); });
            each(box[l][2], box[l][3], [&](std::int32_t x, std::int32_t y, std::int32_t z) {
                const std::uint64_t held = of[l][Shown][texel(x, y, z)];
                if (held == kNone) count(dark, 3);
                else if (held != key(x, y, z)) count(light, 1);
            });
        }
    }
};
double luma(const std::array<float, 3>& c) { return static_cast<double>(c[0]) + static_cast<double>(c[1]); }
}  // namespace

// The coarse levels' voxels close a window 90 cm wide between them: the room is black where the finest levels are missing.
JAGE_TEST(gistart, a_walk_and_a_run_into_a_closed_room_end_in_its_light) {
    Jobs jobs;
    for (const Tier& t : kTiers) for (const bool runs : {false, true}) {
        const std::vector<std::array<float, 3>> way = runs ? walk(kRun, kRunPace) : walk(kPath, kPace);
        Street s(t.tier, runs ? dwelling(kNarrow) : dwelling());
        if (!ready(s, "a walk through a dwelling")) return;
        if (s.dev->capabilities().software && t.tier != rn::SceneClipmapTier::Low) continue;
        s.stand_at(way.front(), -12, 127);
        JAGE_CHECK(s.settle());
        std::vector<float> v;
        for (const auto& at : way) { s.stand_at(at, -12, 127); JAGE_CHECK(s.draw(v)); }
        s.look();
        std::array<std::map<std::size_t, std::vector<std::array<float, 3>>>, 2> seen;  // after the way there and after a jump to the same place
        for (const std::size_t jump : {std::size_t{0}, std::size_t{1}}) {
            if (jump == 1) {
                s.stand_at({way.back()[0], way.back()[1], way.back()[2] + 100}, -12, 127);
                JAGE_CHECK(s.draw(v));
                s.stand_at(way.back(), -12, 127);
                s.renderer->reset_history();
            }
            for (std::size_t f = 1; f <= 45; ++f) { JAGE_CHECK(s.draw(v)); if (f == 1 || f == 3 || f == 45) seen[jump][f] = s.colours; }
        }
        JAGE_CHECK(s.settle() && s.draw(v, true));
        double whole = 0, n = 0;
        const auto lumas = [](const std::vector<std::array<float, 3>>& c) { std::vector<float> l; for (const std::array<float, 3>& p : c) l.push_back(static_cast<float>(luma(p))); return l; };
        const std::vector<float> rest = lumas(s.colours);
        for (std::size_t i = 0; i < s.colours.size(); ++i) if (s.face[i] == 0) { whole += luma(s.colours[i]); n += 1; }
        for (const std::size_t f : {std::size_t{1}, std::size_t{3}, std::size_t{45}}) {
            std::array<double, 2> mean{}, black{}, edge{};
            for (std::size_t k = 0; k < 2; ++k) { std::array<std::uint32_t, 2> at{}; edge[k] = s.edge(lumas(seen[k][f]), rest, 0, at); }
            for (std::size_t k = 0; k < 2; ++k) for (std::size_t i = 0; i < s.colours.size(); ++i) {
                if (s.face[i] != 0) continue;
                const double a = luma(seen[k][f][i]);
                mean[k] += a / whole;
                black[k] += a < 0.1 * luma(s.colours[i]) ? 1 / n : 0;
            }
            std::printf("    %s, frame %zu after a %s: %.1f%% of the settled light, %.2f%% of the picture under a tenth of its own, an edge of %.1f%%; after a jump %.1f%%, %.2f%% and %.1f%%\n", t.name, f, runs ? "run" : "walk", 100 * mean[0], 100 * black[0], 100 * edge[0], 100 * mean[1], 100 * black[1],
                        100 * edge[1]);
            JAGE_CHECK(black[0] < 0.01);
            if (runs) JAGE_CHECK(mean[0] > (t.tier == rn::SceneClipmapTier::High ? 0.78 : 0.5) && mean[0] < 1);
            else JAGE_CHECK(std::fabs(mean[0] - 1) < kFar);
            JAGE_CHECK(mean[1] > 0.73 && mean[1] < 1.18 && black[1] < 0.01);
            JAGE_CHECK(edge[0] < 0.6 && edge[1] < 0.6);
        }
    }
}

// two closed halls with a solid wall of two metres between them, one lit a hundred times as strongly as the other
constexpr double kDimFrom = 2;
rn::GiSceneDesc halls() {
    rn::GiSceneDesc d;
    d.kind = rn::GiSceneKind::Bleed;
    const std::array<double, 3> light{0.75, 0.75, 0.75};
    const auto box = [&](const std::array<double, 3>& lo, const std::array<double, 3>& hi) { d.boxes.push_back({lo, hi, light}); };
    box({-19, -1, -8}, {17, 0, 10});
    box({-19, 3.1, -8}, {17, 4.1, 10});
    box({-19, 0, -8}, {-18, 3.1, 10});
    box({16, 0, -8}, {17, 3.1, 10});
    box({-18, 0, -8}, {16, 3.1, -7});
    box({-18, 0, 9}, {16, 3.1, 10});
    box({0, 0, -7}, {kDimFrom, 3.1, 9});
    d.lights.push_back({{-8, 2.5, 1}, 16, 20000, {1, 1, 1}});
    d.lights.push_back({{8, 2.5, 1}, 16, 200, {1, 1, 1}});
    d.eye = {-5, 1.6f, -3}; d.ev100 = 8;
    return d;
}
// The bounce of level 0's cells as the readers take it: the cells of the dim hall inside the lit box, less than 0 for what is outside or holds none.
struct DimCells {
    rn::ClipmapInt3 lo;
    std::int32_t side = 0;
    std::vector<float> light;
    float at(std::int32_t x, std::int32_t y, std::int32_t z) const {
        if (x < lo.x || y < lo.y || z < lo.z || x >= lo.x + side || y >= lo.y + side || z >= lo.z + side) return -1;
        return light[static_cast<std::size_t>(((z - lo.z) * side + y - lo.y) * side + x - lo.x)];
    }
};
bool dim_cells(Street& s, DimCells& out) {
    rn::SceneClipmap& m = *s.renderer->scene_clipmap();
    rn::SceneClipmap::Readback rb;
    if (!m.read_level(0, rb, s.error) || rb.bounce.empty()) { std::printf("    %s\n", s.error.c_str()); return false; }
    const std::array<std::int32_t, 6>& lit = m.stats().lit[0];
    const std::int32_t c = static_cast<std::int32_t>(rb.cells);
    const double size = rn::scene_clipmap_voxel_size(0) * rn::kClipmapCell;
    out.lo = {rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
    out.side = c;
    out.light.assign(static_cast<std::size_t>(c) * static_cast<std::size_t>(c) * static_cast<std::size_t>(c), -1.0f);
    const auto wrap = [c](std::int32_t v) { return static_cast<std::size_t>((v % c + c) % c); };
    for (std::int32_t z = lit[2]; z < lit[5]; ++z) for (std::int32_t y = lit[1]; y < lit[4]; ++y) for (std::int32_t x = lit[0]; x < lit[3]; ++x) {
        if ((out.lo.x + x) * size < kDimFrom) continue;
        const std::size_t from = (wrap(out.lo.z + z) * static_cast<std::size_t>(c) + wrap(out.lo.y + y)) * static_cast<std::size_t>(c) + wrap(out.lo.x + x);
        if (rb.bounce_dir[from * 4 + 3] >= 128) out.light[static_cast<std::size_t>((z * c + y) * c + x)] = static_cast<float>(rn::clipmap_half_to_double(rb.bounce[from * 4 + 1]));
    }
    return true;
}

// A slab of cells that comes in lies where the bright hall's light stood: none of it stays in the cells along the bricks' edges.
JAGE_TEST(gistart, a_walk_from_a_bright_hall_into_a_dim_one_leaves_no_seam_along_the_bricks) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        Street s(t.tier, halls());
        if (!ready(s, "a walk from a bright hall into a dim one")) return;
        if (s.dev->capabilities().software && t.tier != rn::SceneClipmapTier::Low) continue;
        s.settings.width = s.settings.height = 64;
        s.stand_at({-5, 1.6f, -3}, 0, 90);
        JAGE_CHECK(s.settle());
        std::vector<float> px;
        std::vector<DimCells> seen;
        for (int f = 0; f <= 90; ++f) {
            const float a = std::min(static_cast<float>(f), 80.0f) * 0.1f;
            s.stand_at({-5 + a, 1.6f, -3 + 0.7f * a}, 0, 90);
            s.world.advance_tick();
            JAGE_CHECK(s.renderer->render_to_float(s.world, s.settings, px, s.error));
            if (f < 10) continue;
            seen.emplace_back();
            JAGE_CHECK(dim_cells(s, seen.back()));
        }
        DimCells rest;
        JAGE_CHECK(s.settle() && dim_cells(s, rest));
        double mean = 0, n = 0;
        for (const float v : rest.light) if (v >= 0) { mean += static_cast<double>(v); n += 1; }
        mean /= std::max(n, 1.0);
        // the largest step between two neighbouring cells that the settled light has not, over the hall's settled mean: across the bricks' edges and inside them
        std::array<Worst, 2> step{};
        std::array<double, 2> pairs{};
        for (std::size_t f = 0; f < seen.size(); ++f) Places::each(seen[f].lo, {seen[f].lo.x + seen[f].side, seen[f].lo.y + seen[f].side, seen[f].lo.z + seen[f].side}, [&](std::int32_t x, std::int32_t y, std::int32_t z) {
            const float a = seen[f].at(x, y, z), b = rest.at(x, y, z);
            if (a < 0 || b < 0) return;
            for (int k = 0; k < 3; ++k) {
                const std::int32_t nx = x + (k == 0 ? 1 : 0), ny = y + (k == 1 ? 1 : 0), nz = z + (k == 2 ? 1 : 0);
                const float c = seen[f].at(nx, ny, nz), d = rest.at(nx, ny, nz);
                if (c < 0 || d < 0) continue;
                const std::size_t in = (((k == 0 ? nx : k == 1 ? ny : nz) % 8) + 8) % 8 == 0 ? 0 : 1;
                pairs[in] += 1;
                step[in].take(std::fabs(static_cast<double>(a - c) - static_cast<double>(b - d)) / mean, f + 10, k);
            }
        });
        std::printf("    %s: %.0f and %.0f pairs of cells, settled mean %.3g; the largest step of its own %.2f of the mean across the bricks' edges (frame %zu, axis %d), %.2f inside them (frame %zu, axis %d)\n", t.name, pairs[0], pairs[1], mean,
                    step[0].value, step[0].frame, step[0].face, step[1].value, step[1].frame, step[1].face);
        JAGE_CHECK(mean > 0 && pairs[0] > 1000 && pairs[1] > 1000);
        JAGE_CHECK(step[0].value < 10 && step[1].value < 10);
    }
}

// The sky's light arrives a frame after a start: the parts that stand take it, and none leaves the picture.
JAGE_TEST(gistart, a_start_in_a_closed_room_keeps_its_light_while_the_levels_are_built) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        Street s(t.tier, dwelling(kNarrow));
        if (!ready(s, "a start in a dwelling")) return;
        if (s.dev->capabilities().software && t.tier != rn::SceneClipmapTier::Low) continue;
        s.stand_at(kPath.back(), -12, 127);
        s.look();
        const auto light = [&s] { double sum = 0; for (std::size_t i = 0; i < s.colours.size(); ++i) sum += s.face[i] == 0 ? luma(s.colours[i]) : 0; return sum; };
        std::vector<float> v;
        std::array<double, 45> frames{};
        for (double& f : frames) { JAGE_CHECK(s.draw(v)); f = light(); }
        JAGE_CHECK(s.settle() && s.draw(v, true));
        const double whole = light(), least = *std::min_element(frames.begin(), frames.end());
        std::printf("    %s: %.1f%% of the settled light in frame 1, %.1f%% in frame 2, %.1f%% in frame 3, %.1f%% in frame 45, at least %.1f%%\n", t.name, 100 * frames[0] / whole, 100 * frames[1] / whole, 100 * frames[2] / whole,
                    100 * frames[44] / whole, 100 * least / whole);
        JAGE_CHECK(least > 0.5 * whole);
    }
}

// A room with one lamp whose light reaches most of it by several bounces alone: the passes hand it on after a start instead of averaging it with the dark before.
JAGE_TEST(gistart, a_room_with_one_lamp_has_most_of_its_light_45_frames_after_a_start) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        Street s(t.tier, rn::GiBounce::Pixel, rn::FinalGather::Off, false, false, {}, 0, true);
        if (!ready(s, "a start in a room with one lamp")) return;
        if (s.dev->capabilities().software && t.tier != rn::SceneClipmapTier::Low) continue;
        std::vector<float> early, rest;
        for (int f = 0; f < 45; ++f) JAGE_CHECK(s.draw(early));
        const std::array<double, FaceCount> a = s.means(early);
        JAGE_CHECK(s.settle() && s.draw(rest, true));
        const std::array<double, FaceCount> b = s.means(rest);
        const double least = t.tier == rn::SceneClipmapTier::Low ? 0.4 : 0.85;
        for (int k = UnderTread; k <= RoomFloor; ++k) {
            const std::size_t f = static_cast<std::size_t>(k);
            std::printf("    %s, %s: %.1f%% of the settled light in frame 45\n", t.name, s.name_of(f), 100 * a[f] / b[f]);
            JAGE_CHECK(b[f] > 0 && a[f] > least * b[f] && a[f] < 1.25 * b[f]);
        }
    }
}

// no card: the planner alone, on a device that answers as one
JAGE_TEST(clipmapwalk, a_walk_and_a_run_keep_every_level_round_the_camera) {
    Jobs jobs;
    for (const Tier& t : kTiers) for (const bool runs : {false, true}) {
        Street s(t.tier, dwelling(), false);
        JAGE_CHECK(s.ok);
        if (!s.ok) return;
        s.settings.width = s.settings.height = 64;
        const std::vector<std::array<float, 3>> way = runs ? walk(kRun, kRunPace) : walk(kPath, kPace);
        s.stand_at(way.front(), -12, 127);
        JAGE_CHECK(s.settle());
        std::vector<float> px;
        std::array<std::size_t, rn::kClipmapMaxLevels> out{};
        std::size_t back = 0;
        const std::size_t still = 1400;
        for (std::size_t f = 0; f < way.size() + still && back == 0; ++f) {
            s.stand_at(way[std::min(f, way.size() - 1)], -12, 127);
            s.world.advance_tick();
            JAGE_CHECK(s.renderer->render_to_float(s.world, s.settings, px, s.error));
            while (jage::jobs::help_once()) {}
            const rn::SceneClipmapStats& st = s.renderer->scene_clipmap()->stats();
            bool all = true;
            for (std::uint32_t l = 0; l < st.levels; ++l) {
                const bool holds = st.valid[l][3] > st.valid[l][0] && st.valid[l][4] > st.valid[l][1] && st.valid[l][5] > st.valid[l][2];
                out[l] += holds ? 0 : 1;
                all = all && holds;
            }
            if (f >= way.size() && all) back = f - way.size() + 1;
        }
        std::printf("    %s, %zu frames of a %s: without level 0 in %zu, level 1 in %zu, level 2 in %zu, level 3 in %zu; every level back %zu frames after it\n", t.name, way.size(), runs ? "run" : "walk", out[0], out[1], out[2], out[3], back);
        JAGE_CHECK(back == 1);
        for (const std::size_t n : out) JAGE_CHECK(n == 0);
    }
}

// What comes into a level's first part on a walk arrives over some frames: no frame traces more than a quarter of a part's cells, at Low the half.
JAGE_TEST(clipmapwalk, a_walk_and_a_run_spread_what_comes_into_a_first_part) {
    Jobs jobs;
    for (const Tier& t : kTiers) for (const bool runs : {false, true}) {
        Street s(t.tier, runs ? dwelling(kNarrow) : dwelling(), false);
        JAGE_CHECK(s.ok);
        if (!s.ok) return;
        s.settings.width = s.settings.height = 64;
        const std::vector<std::array<float, 3>> way = runs ? walk(kRun, kRunPace) : walk(kPath, kPace);
        s.stand_at(way.front(), -12, 127);
        JAGE_CHECK(s.settle());
        std::vector<float> px;
        std::uint32_t most = 0;
        std::size_t at = 0, f = 0;
        for (const auto& spot : way) {
            s.stand_at(spot, -12, 127);
            s.world.advance_tick();
            JAGE_CHECK(s.renderer->render_to_float(s.world, s.settings, px, s.error));
            while (jage::jobs::help_once()) {}
            if (const std::uint32_t cells = s.renderer->scene_clipmap()->stats().cells_traced; cells > most) { most = cells; at = f; }
            ++f;
        }
        std::printf("    %s, %zu frames of a %s: at most %u cells traced, in frame %zu\n", t.name, way.size(), runs ? "run" : "walk", most, at);
        JAGE_CHECK(most > 0 && most <= 28 * 28 * 28 / (t.tier == rn::SceneClipmapTier::Low ? 2 : 4));  // Low casts half the rays a cell
    }
}

// draws the way and then stands until every level is built, at most `still` frames
bool follow(Street& s, const std::vector<std::array<float, 3>>& way, std::size_t still, Places& p) {
    std::vector<float> px;
    for (std::size_t f = 0; f < way.size() + still; ++f) {
        s.stand_at(way[std::min(f, way.size() - 1)], -12, 127);
        s.world.advance_tick();
        if (!s.renderer->render_to_float(s.world, s.settings, px, s.error)) return false;
        while (jage::jobs::help_once()) {}
        p.follow(*s.renderer->scene_clipmap());
        const rn::SceneClipmapStats& st = s.renderer->scene_clipmap()->stats();
        if (f >= way.size() && std::all_of(st.built.begin(), st.built.begin() + st.levels, [](bool b) { return b; })) return true;
    }
    return false;
}

JAGE_TEST(clipmapwalk, a_walk_and_a_run_give_no_cell_the_sky_or_the_light_of_another_place) {
    Jobs jobs;
    // the ride goes 30 m a second, so a level still makes the distances of the last slab when it is left behind
    constexpr std::array<std::array<float, 3>, 2> kRide{{{-1.5f, 1.6f, 10}, {-1.5f, 1.6f, -100}}};
    for (const Tier& t : kTiers) for (const char* how : {"walk", "run", "ride"}) {
        const bool rides = how[1] == 'i';
        Street s(t.tier, rides ? street(false) : dwelling(), false);
        JAGE_CHECK(s.ok);
        if (!s.ok) return;
        s.settings.width = s.settings.height = 64;
        const std::vector<std::array<float, 3>> way = rides ? walk(kRide, 0.5f) : how[0] == 'r' ? walk(kRun, kRunPace) : walk(kPath, kPace);
        s.stand_at(way.front(), -12, 127);
        JAGE_CHECK(s.settle());
        Places p(*s.renderer->scene_clipmap());
        JAGE_CHECK(follow(s, way, 1400, p));
        std::printf("    %s, %zu frames of a %s and %zu after it: cells of another place %zu in the filter (frame %zu), %zu in the light (%zu), %zu in the sky (%zu); %zu cells of the light hold none (%zu); %zu bricks filtered in a frame at most\n", t.name, way.size(), how,
                    p.frame - way.size(), p.filtered, p.first[0], p.light, p.first[1], p.sky, p.first[2], p.dark, p.first[3], p.most);
        JAGE_CHECK(p.filtered == 0 && p.light == 0 && p.sky == 0 && p.dark == 0);
    }
}

// The trace and its filter take one box after another, so many small boxes cost a frame more than many cells do.
JAGE_TEST(clipmapwalk, no_frame_of_a_walk_or_after_it_traces_more_boxes_than_the_budget_counts) {
    Jobs jobs;
    constexpr std::array<std::array<float, 3>, 2> kRide{{{-1.5f, 1.6f, 10}, {-1.5f, 1.6f, -100}}};
    for (const Tier& t : kTiers) for (const char* how : {"walk", "run", "ride"}) {
        const bool rides = how[1] == 'i';
        Street s(t.tier, rides ? street(false) : dwelling(), false);
        JAGE_CHECK(s.ok);
        if (!s.ok) return;
        s.settings.width = s.settings.height = 64;
        const std::vector<std::array<float, 3>> way = rides ? walk(kRide, 0.5f) : how[0] == 'r' ? walk(kRun, kRunPace) : walk(kPath, kPace);
        s.stand_at(way.front(), -12, 127);
        JAGE_CHECK(s.settle());
        const std::uint32_t budget = rn::scene_clipmap_tier_params(t.tier).cells_per_frame;
        std::vector<float> px;
        std::array<std::uint32_t, 3> most{};  // cells, boxes, and the cells that the budget counts for them
        std::array<std::size_t, 3> at{};
        std::size_t over = 0;
        for (std::size_t f = 0; f < way.size() + 120; ++f) {
            s.stand_at(way[std::min(f, way.size() - 1)], -12, 127);
            s.world.advance_tick();
            JAGE_CHECK(s.renderer->render_to_float(s.world, s.settings, px, s.error));
            while (jage::jobs::help_once()) {}
            std::array<std::uint32_t, 3> now{};
            for (const rn::ClipmapTraceBox& b : s.renderer->scene_clipmap()->last_traces()) {
                if (b.part) continue;
                const std::uint32_t cells = static_cast<std::uint32_t>((b.hi.x - b.lo.x) * (b.hi.y - b.lo.y) * (b.hi.z - b.lo.z));
                now[0] += cells; ++now[1]; now[2] += b.refresh ? cells : std::max(cells, rn::kClipmapTraceBoxCells);
            }
            for (std::size_t k = 0; k < now.size(); ++k) if (now[k] > most[k]) { most[k] = now[k]; at[k] = f; }
            over += now[2] >= budget * s.renderer->scene_clipmap()->stats().boost + rn::kClipmapTraceBoxCells ? 1 : 0;  // the last box may go over it
        }
        std::printf("    %s, %zu frames of a %s and 120 after it: at most %u cells (frame %zu) and %u boxes (%zu), counted as %u of %u (%zu); %zu frames over it\n", t.name, way.size(), how, most[0], at[0], most[1], at[1], most[2], budget, at[2], over);
        JAGE_CHECK(most[0] > 0 && over == 0);
    }
}

// no card: a player switches the bounce on a frame after a jump, before the levels of the new place are built
JAGE_TEST(clipmapwalk, light_switched_on_after_a_jump_is_in_every_level_within_half_a_second) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        std::array<std::size_t, 2> whole{};
        for (const std::size_t late : {std::size_t{0}, std::size_t{1}}) {
            Street s(t.tier, dwelling(), false);
            JAGE_CHECK(s.ok);
            if (!s.ok) return;
            s.settings.width = s.settings.height = 64;
            s.settings.gi_bounce = late != 0 ? rn::GiBounce::Off : rn::GiBounce::Pixel;
            s.stand_at(kRun.front(), -12, 127);
            JAGE_CHECK(s.settle());
            s.stand_at(kPath.back(), -12, 127);  // 24 m: the coarsest level stays, the others start over
            std::vector<float> px;
            for (std::size_t f = 0; f < 1000 && whole[late] == 0; ++f) {
                if (f == late) s.settings.gi_bounce = rn::GiBounce::Pixel;
                s.world.advance_tick();
                JAGE_CHECK(s.renderer->render_to_float(s.world, s.settings, px, s.error));
                while (jage::jobs::help_once()) {}
                const rn::SceneClipmapStats& st = s.renderer->scene_clipmap()->stats();
                bool all = true;
                for (std::uint32_t l = 0; l < st.levels; ++l) all = all && st.valid[l][3] > st.valid[l][0] && st.lit[l][3] > st.lit[l][0];
                if (all) whole[late] = f + 1;
            }
        }
        std::printf("    %s: every level holds light %zu frames after a jump, %zu where it came on a frame later\n", t.name, whole[0], whole[1]);
        JAGE_CHECK(whole[0] > 0 && whole[1] > 0 && whole[1] <= 30);
    }
}

// no card: light that comes three frames after the start and turns two frames later
JAGE_TEST(clipmapwalk, light_that_comes_or_turns_after_a_start_leaves_every_level_in_the_picture) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        const rn::GiSceneDesc desc = dwelling();
        Street s(t.tier, desc, false);
        JAGE_CHECK(s.ok);
        if (!s.ok) return;
        s.settings.width = s.settings.height = 64;
        s.stand_at(kPath.back(), -12, 127);
        std::vector<float> px;
        std::size_t out = 0, dark = 0;
        for (int f = 0; f < 8; ++f) {
            s.settings.gi_bounce = f < 3 ? rn::GiBounce::Off : rn::GiBounce::Pixel;
            if (f == 5) s.world.get<jage::scene::Transform>(s.scene.sun)->rotation = rn::quat_from_euler_degrees(desc.sun_pitch, desc.sun_yaw + 5, 0);
            s.world.advance_tick();
            JAGE_CHECK(s.renderer->render_to_float(s.world, s.settings, px, s.error));
            const rn::SceneClipmapStats& st = s.renderer->scene_clipmap()->stats();
            for (std::uint32_t l = 0; l < st.levels; ++l) {
                const auto holds = [](const std::array<std::int32_t, 6>& box) { return box[3] > box[0] && box[4] > box[1] && box[5] > box[2]; };
                out += holds(st.valid[l]) ? 0 : 1;
                dark += f < 3 || st.built[l] || holds(st.lit[l]) ? 0 : 1;
            }
            JAGE_CHECK(!st.built[0]);
        }
        std::printf("    %s: levels without a part in 8 frames %zu, parts without light after it came %zu\n", t.name, out, dark);
        JAGE_CHECK(out == 0 && dark == 0);
    }
}

// no card: without a sun and lamps the sky's light alone stands at a start
JAGE_TEST(clipmapwalk, a_start_under_the_sky_alone_has_every_level_in_the_picture_in_its_first_frame) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        rn::GiSceneDesc desc = dwelling();
        desc.sun = false;
        desc.lights.clear();
        Street s(t.tier, desc, false);
        JAGE_CHECK(s.ok);
        if (!s.ok) return;
        s.settings.width = s.settings.height = 64;
        s.stand_at(kPath.back(), -12, 127);
        std::vector<float> px;
        s.world.advance_tick();
        JAGE_CHECK(s.renderer->render_to_float(s.world, s.settings, px, s.error));
        const rn::SceneClipmapStats& st = s.renderer->scene_clipmap()->stats();
        std::size_t out = 0, dark = 0;
        for (std::uint32_t l = 0; l < st.levels; ++l) { out += st.valid[l][3] > st.valid[l][0] ? 0 : 1; dark += st.lit[l][3] > st.lit[l][0] ? 0 : 1; }
        std::printf("    %s: %zu of %u levels out of the first frame, %zu without light\n", t.name, out, st.levels, dark);
        JAGE_CHECK(out == 0 && dark == 0);
    }
}

// no card: cells beside surfaces trace first, so a built level's air waits; its fill keeps its place when the window steps, and until it ends a ray that ends there asks the next level
JAGE_TEST(clipmapwalk, the_air_of_a_built_level_fills_on_when_its_window_steps_and_says_that_it_waits) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        std::array<std::size_t, 2> filled{};
        for (const bool steps : {false, true}) {
            Street s(t.tier, dwelling(), false);
            JAGE_CHECK(s.ok);
            if (!s.ok) return;
            s.settings.width = s.settings.height = 64;
            s.stand_at(kPath.back(), -12, 127);
            std::vector<float> px;
            std::size_t silent = 0, came = 0;
            bool stepped = false;
            for (std::size_t f = 1; f <= 3000 && filled[steps ? 1 : 0] == 0; ++f) {
                s.world.advance_tick();
                JAGE_CHECK(s.renderer->render_to_float(s.world, s.settings, px, s.error));
                while (jage::jobs::help_once()) {}
                const rn::SceneClipmapStats& st = s.renderer->scene_clipmap()->stats();
                if (st.built[0] && came == 0) came = f;
                if (steps && came > 0 && !stepped) {
                    s.stand_at({kPath.back()[0] + 2, kPath.back()[1], kPath.back()[2]}, -12, 127);
                    stepped = true;
                }
                silent += st.built[0] && st.refresh_turns[0] == 0 && !st.open_waits[0] ? 1 : 0;
                if (st.refresh_turns[0] > 0) filled[steps ? 1 : 0] = f - came;
            }
            JAGE_CHECK(silent == 0);
        }
        std::printf("    %s: level 0's air traced %zu frames after its surfaces, %zu when its window steps meanwhile\n", t.name, filled[0], filled[1]);
        JAGE_CHECK(filled[0] > 0 && filled[1] > 0 && filled[1] < 2 * filled[0] + 60);  // the slab that enters traces first; a fill that starts over takes 1,000
    }
}

// no card: a window that moved leaves three walks of the bricks round the camera between two full ones, which no owed walk counts
JAGE_TEST(clipmapwalk, near_walks_run_between_the_full_ones_and_end) {
    std::vector<rn::ClipmapWalkBrick> all, out;
    for (std::uint32_t l = 0; l < 4; ++l) for (std::int32_t x = 0; x < 5; ++x) all.push_back({l, {x, 0, 0}, x});
    rn::ClipmapLightWalk walk;
    walk.owe_walks(3);
    walk.owe_near_walks(5);
    std::vector<std::size_t> sizes;
    while (!walk.idle() && sizes.size() < 20) {
        out.clear();
        (void)walk.take(32, [](const rn::ClipmapWalkBrick&) { return rn::ClipmapWalkState::Take; }, [&](std::vector<rn::ClipmapWalkBrick>& o) { o = all; }, out);
        sizes.push_back(out.size());
        if (out.size() == 4) for (const rn::ClipmapWalkBrick& b : out) JAGE_CHECK(b.level < 2 && b.distance < 2);
    }
    JAGE_CHECK((sizes == std::vector<std::size_t>{4, 4, 4, 20, 4, 4, 20, 20}));
    // what scrolled in leaves them four bricks of the six a frame at low
    std::vector<rn::ClipmapWalkBrick> slab;
    for (std::int32_t x = 0; x < 40; ++x) slab.push_back({1, {100 + x, 0, 0}, 3});
    walk.mark(rn::ClipmapWalkQueue::Scrolled, 1, slab, 0.5, {}, 3);
    walk.owe_near_walks(5);
    out.clear();
    const rn::ClipmapWalkShares s = walk.take(6, [](const rn::ClipmapWalkBrick&) { return rn::ClipmapWalkState::Take; }, [&](std::vector<rn::ClipmapWalkBrick>& o) { o = all; }, out);
    JAGE_CHECK(s.events == 2 && s.background == 4);
}
