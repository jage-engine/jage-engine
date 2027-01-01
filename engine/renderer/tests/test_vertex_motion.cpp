// The motion of vertices a clock or a shared pose moves (manual chapter 21, "Motion of a moving vertex"; chapter 32): against the CPU's displacement.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "velocity_reader.hpp"

namespace rn = jage::renderer;
namespace ecs = jage::ecs;
namespace sg = jage::shadergraph;
namespace json = jage::core::json;

namespace {
constexpr std::uint32_t kWidth = 320, kHeight = 240;
constexpr float kDistance = 5.0f;
constexpr float kStill = 0.001f;  // pixels: below a half float's step at these vectors

// A card in the xy plane facing +z, its foot at y 0.
jage::assets::MeshPrimitive card(float width, float height, std::uint32_t nx, std::uint32_t ny, bool skinned = false) {
    jage::assets::MeshPrimitive m;
    for (std::uint32_t y = 0; y <= ny; ++y)
        for (std::uint32_t x = 0; x <= nx; ++x) {
            const float u = static_cast<float>(x) / static_cast<float>(nx), v = static_cast<float>(y) / static_cast<float>(ny);
            m.positions.push_back({(u - 0.5f) * width, v * height, 0});
            m.normals.push_back({0, 0, 1});
            m.uv0.push_back({u, 1 - v});
            if (skinned) {
                m.joints.insert(m.joints.end(), {0, 0, 0, 0});
                m.weights.insert(m.weights.end(), {1, 0, 0, 0});
            }
            const std::uint32_t i = y * (nx + 1) + x;
            if (x < nx && y < ny) m.indices.insert(m.indices.end(), {i, i + 1, i + nx + 1, i + nx + 1, i + 1, i + nx + 2});
        }
    m.bounds_min = {-width / 2, 0, 0};
    m.bounds_max = {width / 2, height, 0};
    return m;
}

struct Scene {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    rn::test::VelocityReader* velocity = nullptr;
    ecs::World world;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> image;
    std::vector<float> motion;
    std::uint64_t next_id = 20140;

    bool open(const char* name) {
        dev = jage::test::try_create_native_device(name);
        if (!jage::test::require_graphics_device(dev != nullptr, "the motion of moving vertices")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) { std::printf("    renderer: %s\n", error.c_str()); JAGE_CHECK(false); return false; }
        auto reader = std::make_unique<rn::test::VelocityReader>(*dev);
        velocity = reader.get();
        renderer->add_feature(std::move(reader));
        settings.width = kWidth;
        settings.height = kHeight;
        settings.shadows = false;
        settings.environment_amortised = false;
        const ecs::Entity camera = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(camera)->position = {0, 0, kDistance};
        world.get<rn::Camera>(camera)->clear_flags = rn::CameraClearFlags::SolidColor;
        world.get<rn::Camera>(camera)->clear_color = {0, 0, 0, 1};
        return true;
    }
    // An entity with a mesh and an unlit graph material of one colour, its vertex position from `body` (empty: the mesh's own), with `globals` values of _Sway.
    ecs::Entity plant(const jage::assets::MeshPrimitive& mesh, std::string_view body, std::array<float, 3> colour, bool time, std::uint32_t globals = 0) {
        const std::string name = "motion/" + std::to_string(next_id);
        sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Unlit);
        std::string error, colour_node, base;
        json::Array rgb;
        for (const float c : colour) rgb.push_back(sg::float_value(c));
        rgb.push_back(json::Value(1));
        JAGE_CHECK(sg::add_node(g, "Color", 0, 0, json::Value(json::Object{{"color", json::Value(std::move(rgb))}}), colour_node, error));
        for (const std::string& id : g.fragment_blocks) if (g.find_node(id)->setting("descriptor") == "SurfaceDescription.BaseColor") base = id;
        JAGE_CHECK(!base.empty() && sg::connect(g, colour_node, 0, base, 0, error));
        if (globals != 0) {
            sg::Property p;
            p.id = "sway"; p.name = "Sway"; p.reference = "_Sway"; p.type = sg::PropertyType::Vector4; p.declaration = sg::Declaration::Global;
            p.array_length = globals > 1 ? globals : 0;
            g.properties.push_back(p);
        }
        if (!body.empty()) {
            const auto port = [](int id, const char* port_name, const char* type) {
                return json::Value(json::Object{{"id", json::Value(id)}, {"name", json::Value(port_name)}, {"type", json::Value(type)}});
            };
            json::Array inputs{port(0, "PosOS", "vector3")};
            if (time) inputs.push_back(port(1, "T", "float"));
            std::string position, clock, code;
            const json::Value settings_of(json::Object{{"function", json::Value("Sway")}, {"source_type", json::Value("string")}, {"body", json::Value(std::string(body))},
                                                       {"inputs", json::Value(std::move(inputs))}, {"outputs", json::Value(json::Array{port(2, "OutPosOS", "vector3")})}});
            JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(json::Object{{"space", json::Value("object")}}), position, error) &&
                       sg::add_node(g, "CustomFunction", 0, 0, settings_of, code, error) && sg::connect(g, position, 0, code, 0, error) &&
                       sg::connect(g, code, 2, g.vertex_blocks.front(), 0, error));
            if (time) JAGE_CHECK(sg::add_node(g, "Time", 0, 0, json::Value(json::Object{}), clock, error) && sg::connect(g, clock, 0, code, 1, error));
        }
        std::vector<std::string> issues;
        const std::uint32_t material = rn::add_graph_material(renderer->materials(), renderer->textures(), name, g, name, sg::default_material(g, name, name), {}, sg::GenerateOptions{}, issues);
        for (const std::string& i : issues) std::printf("    %s: %s\n", name.c_str(), i.c_str());
        JAGE_CHECK(error.empty() && issues.empty());
        const std::uint64_t mesh_id = next_id++, material_id = next_id++;
        renderer->bind_mesh(mesh_id, renderer->meshes().add_primitive(name, mesh));
        renderer->bind_material(material_id, material);
        return place(mesh_id, material_id);
    }
    ecs::Entity place(std::uint64_t mesh, std::uint64_t material) {
        const ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<rn::MeshRenderer>(e)->mesh.id = mesh;
        world.get<rn::MeshRenderer>(e)->material.id = material;
        return e;
    }
    jage::scene::Transform& at(ecs::Entity e) { return *world.get<jage::scene::Transform>(e); }
    bool draw(double seconds) {
        settings.time_seconds = seconds;
        world.advance_tick();
        std::string error;
        const bool ok = renderer->render_to_image(world, settings, image, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        motion = velocity->pixels();
        const bool read = ok && velocity->saw_velocity && motion.size() == std::size_t{kWidth} * kHeight * 2 && image.size() == std::size_t{kWidth} * kHeight * 4;
        JAGE_CHECK(read);
        return read;
    }
    [[nodiscard]] static float metre() { return 0.5f * static_cast<float>(kHeight) / std::tan(30.0f * 3.14159265f / 180.0f) / kDistance; }  // pixels
    [[nodiscard]] static float row_height(std::uint32_t row) { return (0.5f * static_cast<float>(kHeight) - (static_cast<float>(row) + 0.5f)) / metre(); }
    [[nodiscard]] static float column_x(std::uint32_t column) { return (static_cast<float>(column) + 0.5f - 0.5f * static_cast<float>(kWidth)) / metre(); }
    [[nodiscard]] static std::size_t pixel(float x, float y) {
        const auto column = static_cast<std::size_t>(std::clamp(0.5f * static_cast<float>(kWidth) + x * metre(), 0.0f, static_cast<float>(kWidth - 1)));
        const auto row = static_cast<std::size_t>(std::clamp(0.5f * static_cast<float>(kHeight) - y * metre(), 0.0f, static_cast<float>(kHeight - 1)));
        return row * kWidth + column;
    }
    [[nodiscard]] float largest() const {
        float most = 0;
        for (const float v : motion) most = std::max(most, std::fabs(v));
        return most;
    }
    // The mean column of a row's pixels whose colour channel leads; -1 for a row without one.
    [[nodiscard]] float mean_column(std::uint32_t row, int channel) const {
        double sum = 0, count = 0;
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::uint8_t* p = &image[(static_cast<std::size_t>(row) * kWidth + x) * 4];
            if (p[channel] > 60 && p[(channel + 1) % 3] < 40 && p[(channel + 2) % 3] < 40) { sum += x; count += 1; }
        }
        return count > 0 ? static_cast<float>(sum / count) : -1.0f;
    }
};

float sway(float y, double t) { return 0.3f * y * y * static_cast<float>(std::sin(2.0 * t + 1.3)); }
}  // namespace

JAGE_TEST(vertexmotion, a_swaying_plant_writes_the_difference_of_its_two_frames_and_a_still_one_none) {
    const jage::test::QuietDevices quiet;
    Scene s;
    if (!s.open("vertex-motion-plant")) return;
    const float foot = -1.0f, sway_x = -1.0f, still_x = 1.5f, height = 2.0f;
    const ecs::Entity swaying = s.plant(card(0.4f, height, 2, 64), "OutPosOS = PosOS;\nOutPosOS.x += 0.3 * PosOS.y * PosOS.y * sin(2.0 * T + 1.3);", {1, 0, 0}, true);
    const ecs::Entity still = s.plant(card(0.4f, height, 2, 64), "", {0, 1, 0}, false);
    s.at(swaying).position = {sway_x, foot, 0};
    s.at(still).position = {still_x, foot, 0};
    const double before = 0.5, now = 0.7;
    if (!s.draw(before)) return;
    JAGE_CHECK(s.largest() <= kStill);  // the first frame has no last one
    std::vector<float> columns(kHeight);
    for (std::uint32_t row = 0; row < kHeight; ++row) columns[row] = s.mean_column(row, 0);
    if (!s.draw(now)) return;
    float worst = 0, worst_y = 0, fastest = 0, foot_motion = 0, still_motion = 0, shift = 0, written = 0;
    std::uint32_t rows = 0, high = 0;
    for (std::uint32_t row = 0; row < kHeight; ++row) {
        const float y = Scene::row_height(row) - foot;
        if (y < 0.03f || y > height - 0.03f) continue;
        const float expected = (sway(y, now) - sway(y, before)) * Scene::metre();
        const std::size_t i = Scene::pixel(sway_x + sway(y, now), y + foot) * 2;
        worst = std::max(worst, std::fabs(s.motion[i] - expected));
        worst_y = std::max(worst_y, std::fabs(s.motion[i + 1]));
        fastest = std::max(fastest, std::fabs(expected));
        if (y < 0.08f) foot_motion = std::max(foot_motion, std::fabs(s.motion[i]));
        const std::size_t j = Scene::pixel(still_x, y + foot) * 2;
        still_motion = std::max({still_motion, std::fabs(s.motion[j]), std::fabs(s.motion[j + 1])});
        ++rows;
        const float column = s.mean_column(row, 0);
        if (y > 1.0f && column >= 0 && columns[row] >= 0) { shift += column - columns[row]; written += s.motion[i]; ++high; }
    }
    if (high != 0) { shift /= static_cast<float>(high); written /= static_cast<float>(high); }
    std::printf("    %u rows: up to %.2f pixels, off by at most %.4f across and %.4f along; foot %.4f, still plant %.4f; the upper half moved %.2f pixels in the pictures, %.2f in its vectors\n", rows,
                static_cast<double>(fastest), static_cast<double>(worst), static_cast<double>(worst_y), static_cast<double>(foot_motion), static_cast<double>(still_motion), static_cast<double>(shift), static_cast<double>(written));
    JAGE_CHECK(rows > 70 && high > 30 && fastest > 10);
    JAGE_CHECK(worst < 0.05f && worst_y < 0.01f);
    JAGE_CHECK(foot_motion < 0.05f && still_motion <= kStill);
    JAGE_CHECK(std::fabs(shift - written) < 0.3f);
    // a frame under a reference offset draws the same frame again, its vectors with it
    const std::vector<float> frame = s.motion;
    s.settings.reference_offset = true;
    if (!s.draw(now)) return;
    s.settings.reference_offset = false;
    float again = 0;
    for (std::size_t i = 0; i < frame.size(); ++i) again = std::max(again, std::fabs(frame[i] - s.motion[i]));
    JAGE_CHECK(again <= kStill);
    // a paused clock moves nothing
    if (!s.draw(now)) return;
    std::printf("    drawn again under an offset: %.4f pixels from the frame; a paused clock: at most %.4f\n", static_cast<double>(again), static_cast<double>(s.largest()));
    JAGE_CHECK(s.largest() <= kStill);
}

JAGE_TEST(vertexmotion, a_wave_of_the_world_position_on_a_moving_carrier_takes_its_last_place) {
    const jage::test::QuietDevices quiet;
    Scene s;
    if (!s.open("vertex-motion-carrier")) return;
    const auto wave = [](float x, double t) { return 0.2f * std::sin(3.0f * x + 2.0f * static_cast<float>(t)); };
    const ecs::Entity flag = s.plant(card(2.0f, 0.5f, 96, 2),
        "float3 w = sg_transform_object_to_world(PosOS);\nw.y += 0.2 * sin(3.0 * w.x + 2.0 * T);\nOutPosOS = sg_transform_world_to_object(w);", {1, 0, 0}, true);
    s.at(flag).scale = {1, 1.5f, 1};
    const double before = 0.5, now = 0.6;
    const float from = -0.3f, to = 0.0f, foot = -0.375f;
    s.at(flag).position = {from, foot, 0};
    if (!s.draw(before)) return;
    s.at(flag).position = {to, foot, 0};
    if (!s.draw(now)) return;
    float worst = 0, across = 0, time_alone = 0;
    std::uint32_t columns = 0;
    for (std::uint32_t column = 0; column < kWidth; ++column) {
        const float x = Scene::column_x(column);
        if (std::fabs(x - to) > 0.95f) continue;
        const std::size_t i = Scene::pixel(x, wave(x, now)) * 2;
        const float expected = -(wave(x, now) - wave(x - (to - from), before)) * Scene::metre();
        worst = std::max(worst, std::fabs(s.motion[i + 1] - expected));
        across = std::max(across, std::fabs(s.motion[i] - (to - from) * Scene::metre()));
        time_alone = std::max(time_alone, std::fabs(-(wave(x, now) - wave(x, before)) * Scene::metre() - expected));
        ++columns;
    }
    std::printf("    %u columns: off by at most %.4f pixels along and %.4f across; with the time alone it would be %.2f\n", columns, static_cast<double>(worst), static_cast<double>(across), static_cast<double>(time_alone));
    JAGE_CHECK(columns > 60 && time_alone > 3);
    JAGE_CHECK(worst < 0.05f && across < 0.05f);
    // scaled to nothing in the last frame: no vector without a value
    s.at(flag).scale = {0, 0, 0};
    if (!s.draw(0.7)) return;
    s.at(flag).scale = {1, 1.5f, 1};
    if (!s.draw(0.8)) return;
    JAGE_CHECK(std::all_of(s.motion.begin(), s.motion.end(), [](float v) { return std::isfinite(v); }));
}

JAGE_TEST(vertexmotion, a_plant_a_global_value_drives_writes_the_step_of_that_value) {
    const jage::test::QuietDevices quiet;
    Scene s;
    if (!s.open("vertex-motion-global")) return;
    const ecs::Entity tree = s.plant(card(0.4f, 2.0f, 2, 32), "OutPosOS = PosOS;\nOutPosOS.x += _Sway.x * PosOS.y;", {1, 0, 0}, false, 1);
    s.at(tree).position = {0, -1, 0};
    // a camera into a texture draws before the frame's camera, from the same values
    const std::uint64_t texture = s.renderer->create_render_texture("motion/side", 96, 54);
    const ecs::Entity side = s.world.create<jage::scene::Transform, rn::Camera>();
    s.at(side).position = {0, 0, kDistance};
    s.world.get<rn::Camera>(side)->main = false;
    s.world.get<rn::Camera>(side)->target_texture.id = texture;
    JAGE_CHECK(texture != 0);
    const auto set = [&](float value) { const float v[4] = {value, 0, 0, 0}; s.renderer->set_global_vector("_Sway", v); };
    const float steps[] = {0.1f, 0.3f, 0.3f, 0.3f, -0.1f};
    // the plant at x, its top moved by `now` against `before` in the last frame
    const auto off_by = [&](float x, float before, float now) {
        float worst = 0;
        for (std::uint32_t row = 0; row < kHeight; ++row) {
            const float y = Scene::row_height(row) + 1.0f;
            if (y < 0.03f || y > 1.97f) continue;
            const std::size_t i = Scene::pixel(x + now * y, y - 1.0f) * 2;
            worst = std::max(worst, std::fabs(s.motion[i] - (now - before) * y * Scene::metre()));
        }
        return worst;
    };
    for (std::size_t k = 0; k < std::size(steps); ++k) {
        set(steps[k]);
        if (!s.draw(0.1 * static_cast<double>(k))) return;
        const float before = k == 0 ? steps[k] : steps[k - 1], worst = off_by(0, before, steps[k]);
        std::printf("    step %+.1f: off by at most %.4f pixels, largest vector %.2f\n", static_cast<double>(steps[k] - before), static_cast<double>(worst), static_cast<double>(s.largest()));
        JAGE_CHECK(worst < 0.05f);
        if (steps[k] == before) JAGE_CHECK(s.largest() <= kStill);
    }
    s.settings.reference_offset = true;
    if (!s.draw(0.4)) return;
    s.settings.reference_offset = false;
    const float again = off_by(0, steps[3], steps[4]);
    // a graph with a longer array moves the global to the end of the table, and its last value with it
    const ecs::Entity grown = s.plant(card(0.4f, 2.0f, 2, 32), "OutPosOS = PosOS;\nOutPosOS.x += _Sway[0].x * PosOS.y;", {0, 1, 0}, false, 3);
    s.at(grown).position = {1.5f, -1, 0};
    set(0.2f);
    if (!s.draw(0.5)) return;
    const float moved = off_by(1.5f, steps[4], 0.2f), followed = off_by(0, steps[4], 0.2f);  // the first plant still reads the shorter run
    s.renderer->materials().clear_global("_Sway");
    if (!s.draw(0.6)) return;
    const float cleared = std::max(off_by(0, 0.2f, 0), off_by(1.5f, 0.2f, 0));
    std::printf("    drawn again under an offset: off by %.4f; from a longer run: off by %.4f, from the shorter one before it %.4f, cleared %.4f\n", static_cast<double>(again), static_cast<double>(moved), static_cast<double>(followed), static_cast<double>(cleared));
    JAGE_CHECK(again < 0.05f && moved < 0.05f);
    JAGE_CHECK(followed < 0.05f && cleared < 0.05f);
}

JAGE_TEST(vertexmotion, a_walking_crowd_member_writes_its_pose_and_its_walk_and_a_standing_one_none) {
    const jage::test::QuietDevices quiet;
    Scene s;
    if (!s.open("vertex-motion-crowd")) return;
    jage::assets::MeshBlob blob;
    blob.lods.emplace_back().mesh = card(0.3f, 1.0f, 2, 8, true);
    const jage::assets::Mat4 bind[1] = {};
    s.renderer->bind_mesh(43, s.renderer->meshes().add_primitive("motion/crowd", blob.lods.front().mesh));
    JAGE_CHECK(s.renderer->bind_skin(43, blob, bind));
    s.renderer->bind_material(44, s.renderer->materials().default_material());
    std::unordered_map<std::uint64_t, std::uint64_t> shares;
    std::unordered_map<std::uint64_t, int> poses;
    // a pose is a step of 6 cm and a bob
    const auto pose = [](int key) { return std::array<float, 2>{0.06f * static_cast<float>(key), 0.05f * std::sin(static_cast<float>(key))}; };
    s.renderer->set_pose_source([&](const ecs::World&, ecs::Entity e, std::uint64_t, std::span<rn::Mat4> bones) {
        const auto p = pose(poses[e.id()]);
        for (rn::Mat4& b : bones) b = rn::Mat4::translation(p[0], p[1], 0);
        return true;
    });
    s.renderer->set_presentation_source([&](const ecs::World&) { return rn::Renderer::PresentedFrame{nullptr, &shares}; });
    // the pose of each member in five frames: 0 while it is not there, below 0 skinned on its own; its walk between the first two
    struct Member { const char* name; float x; std::array<int, 5> pose; float walk; bool extra; ecs::Entity entity; };
    std::array<Member, 6> members{{{"another bucket", -2.0f, {1, 3, 3, 3, 3}, 0, false, {}},
                                   {"walks", -1.2f, {2, 3, 3, 3, 3}, 0.05f, false, {}},
                                   {"two materials", -0.4f, {1, 3, 3, 3, 3}, 0.02f, true, {}},
                                   {"stands", 0.4f, {9, 9, 9, 9, 9}, 0, false, {}},
                                   {"new", 1.2f, {0, 3, 3, 3, 3}, 0, false, {}},
                                   {"its own skin and back", 2.0f, {1, -2, 3, 3, -5}, 0, false, {}}}};
    for (int frame = 0; frame < 5; ++frame) {
        const auto f = static_cast<std::size_t>(frame);
        shares.clear();
        for (Member& m : members) {
            if (m.pose[f] == 0) continue;
            if (!m.entity.valid()) {
                m.entity = s.place(43, 44);
                JAGE_CHECK(s.world.add(m.entity, ecs::type_id<rn::SkinnedMesh>()));
                if (m.extra) for (int k = 0; k < 2; ++k) s.world.get<rn::MeshRenderer>(m.entity)->materials.push_back({44});
            }
            s.at(m.entity).position = {m.x + (frame > 0 ? m.walk : 0.0f), -0.5f, 0};
            poses[m.entity.id()] = std::abs(m.pose[f]);
            if (m.pose[f] > 0) shares[m.entity.id()] = static_cast<std::uint64_t>(m.pose[f]);
        }
        if (!s.draw(0.1 * frame)) return;
        const auto stats = s.renderer->skin_stats();
        for (const Member& m : members) {
            if (m.pose[f] == 0) continue;
            const auto now = pose(std::abs(m.pose[f]));
            const bool known = frame > 0 && m.pose[f - 1] != 0;
            const auto before = known ? pose(std::abs(m.pose[f - 1])) : now;
            const float walked = frame == 1 && known ? m.walk : 0.0f;
            const std::size_t i = Scene::pixel(s.at(m.entity).position.x + now[0], now[1]) * 2;
            const float across = (now[0] - before[0] + walked) * Scene::metre(), along = -(now[1] - before[1]) * Scene::metre();
            const bool holds = std::fabs(s.motion[i] - across) < 0.05f && std::fabs(s.motion[i + 1] - along) < 0.05f;
            if (frame == 1 || !holds) std::printf("    frame %d, %s: %.3f, %.3f pixels; expected %.3f, %.3f\n", frame, m.name, static_cast<double>(s.motion[i]), static_cast<double>(s.motion[i + 1]), static_cast<double>(across), static_cast<double>(along));
            JAGE_CHECK(holds);
        }
        if (frame == 1) JAGE_CHECK(stats.instances == 3 && stats.shared == 4);  // two groups and a skin of its own; the extra material's pass shares too
        if (frame == 3) JAGE_CHECK(s.largest() <= kStill);
    }
}

// Two groups take the meshes two others left in far apart poses: the vectors are the wearers' own, those of the scene in which both meshes are new.
JAGE_TEST(vertexmotion, a_mesh_handed_to_another_crowd_group_moves_from_its_new_wearers_last_pose) {
    const jage::test::QuietDevices quiet;
    struct Picture { std::vector<float> motion; std::vector<std::uint8_t> image; std::uint32_t made = 0; bool drawn = false; };
    const std::array<std::array<float, 2>, 6> poses{{{0, 0}, {0.9f, 0.7f}, {-0.5f, 0}, {0.5f, 0.1f}, {0.2f, -0.2f}, {-0.9f, -0.6f}}};
    constexpr float kTakes = -1.0f, kComes = 1.5f, kFoot = -0.5f;
    const auto play = [&](bool hands_on) {
        Picture out;
        Scene s;
        if (!s.open("vertex-motion-hand-on")) return out;
        jage::assets::MeshBlob blob;
        blob.lods.emplace_back().mesh = card(0.3f, 1.0f, 2, 8, true);
        const jage::assets::Mat4 bind[1] = {};
        s.renderer->bind_mesh(43, s.renderer->meshes().add_primitive("motion/crowd", blob.lods.front().mesh));
        JAGE_CHECK(s.renderer->bind_skin(43, blob, bind));
        s.renderer->bind_material(44, s.renderer->materials().default_material());
        std::unordered_map<std::uint64_t, std::uint64_t> shares;
        s.renderer->set_pose_source([&](const ecs::World&, ecs::Entity e, std::uint64_t, std::span<rn::Mat4> bones) {
            const auto at = poses[static_cast<std::size_t>(shares[e.id()])];
            for (rn::Mat4& bone : bones) bone = rn::Mat4::translation(at[0], at[1], 0);
            return true;
        });
        s.renderer->set_presentation_source([&](const ecs::World&) { return rn::Renderer::PresentedFrame{nullptr, &shares}; });
        const auto member = [&](float x, std::uint64_t group) {
            const ecs::Entity e = s.place(43, 44);
            JAGE_CHECK(s.world.add(e, ecs::type_id<rn::SkinnedMesh>()));
            s.world.get<rn::SkinnedMesh>(e)->update_when_offscreen = true;
            s.at(e).position = {x, kFoot, 0};
            shares[e.id()] = group;
            return e;
        };
        // beside the view: the last wearer of the second group, and the two that leave the first and the fifth
        (void)member(60, 2);
        const ecs::Entity takes = member(kTakes, 2);
        const std::array<ecs::Entity, 2> leave{hands_on ? member(70, 1) : ecs::Entity{}, hands_on ? member(80, 5) : ecs::Entity{}};
        if (!s.draw(0) || !s.draw(0.1)) return out;
        for (const ecs::Entity e : leave) if (e.valid()) shares[e.id()] = 2;
        shares[takes.id()] = 3;
        (void)member(kComes, 4);
        out.drawn = s.draw(0.2);
        out.motion = s.motion;
        out.image = s.image;
        out.made = s.renderer->skin_stats().made;
        return out;
    };
    const Picture handed = play(true), fresh = play(false);
    if (!handed.drawn || !fresh.drawn) return;
    float most = 0;
    for (std::size_t i = 0; i < handed.motion.size(); ++i) most = std::max(most, std::fabs(handed.motion[i] - fresh.motion[i]));
    const std::size_t taker = Scene::pixel(kTakes + poses[3][0], kFoot + poses[3][1] + 0.5f) * 2, comer = Scene::pixel(kComes + poses[4][0], kFoot + poses[4][1] + 0.5f) * 2;
    const float across = (poses[3][0] - poses[2][0]) * Scene::metre(), along = -(poses[3][1] - poses[2][1]) * Scene::metre();
    std::printf("    %u meshes made with a hand-on, %u without; the vectors at most %.4f pixels apart; the taker %.2f, %.2f of %.2f, %.2f; the newcomer %.4f, %.4f\n", handed.made, fresh.made, static_cast<double>(most),
                static_cast<double>(handed.motion[taker]), static_cast<double>(handed.motion[taker + 1]), static_cast<double>(across), static_cast<double>(along), static_cast<double>(handed.motion[comer]), static_cast<double>(handed.motion[comer + 1]));
    JAGE_CHECK(handed.made == 0 && fresh.made == 2);
    JAGE_CHECK(most == 0 && handed.image == fresh.image);
    JAGE_CHECK(std::fabs(handed.motion[taker] - across) < 0.05f && std::fabs(handed.motion[taker + 1] - along) < 0.05f);
    JAGE_CHECK(std::fabs(handed.motion[comer]) <= kStill && std::fabs(handed.motion[comer + 1]) <= kStill);
}
