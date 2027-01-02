// One impostor for a whole tree (manual chapter 15): its parts and key in documents and in the world, the switch, and the frames with it.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/group_impostor.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace rn = jage::renderer;
namespace a = jage::assets;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace json = jage::core::json;

namespace {

json::Value parsed(const std::string& text) {
    json::Value v;
    json::ParseError at;
    JAGE_CHECK(json::parse(text, v, at));
    return v;
}
const sc::Document* no_prefab(std::string_view) { return nullptr; }

// A project with a cube and two Lit materials, and the trees the cases ask for in the document "main".
struct TreeProject {
    jage::test::TempDir tmp;
    sc::Project project;
    sc::Document doc;
    std::string mesh, bark, leaf;
    bool ok = false;

    explicit TreeProject(const char* name) : tmp(name, false) {
        rn::link_renderer_components();
        sc::link_builtin_components();
        const std::string& dir = tmp.path();
        std::string error;
        if (!sc::Project::create(dir, name, error)) return;
        for (const char* d : {"assets/models", "assets/materials"}) if (!p::create_directories(p::join(dir, d))) return;
        for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
            std::vector<std::uint8_t> bytes;
            if (!p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) || !p::write_file(p::join(dir, std::string("assets/models/") + f), bytes)) return;
        }
        for (const auto& [material, colour] : {std::pair{"bark", "0.35, 0.2, 0.1"}, std::pair{"leaf", "0.1, 0.6, 0.15"}})
            if (!p::write_text(p::join(dir, std::string("assets/materials/") + material + ".material.json"),
                               std::string(R"({"format": "jage-material", "version": 2, "name": ")") + material + R"(", "shader": "Lit", "properties": {"_BaseColor": [)" + colour + ", 1.0]}}\n")) return;
        a::Database db(dir);
        if (!db.open()) return;
        db.scan();
        for (const a::AssetRecord& r : db.records()) {
            for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:Cube") mesh = sub.id.str();
            if (r.path == "materials/bark.material.json") bark = r.id.str();
            if (r.path == "materials/leaf.material.json") leaf = r.id.str();
        }
        std::vector<sc::Issue> issues;
        std::string full;
        ok = db.save() && db.save_manifest() && !mesh.empty() && !bark.empty() && !leaf.empty() && project.open(dir, error) && project.scene_path("main", "", full, error) && doc.load(full, issues);
    }
    sc::LocalId part(sc::LocalId parent, const char* name, const std::string& material, const char* transform) {
        sc::Entity& e = doc.create(name, parent);
        e.components["Transform"] = parsed(transform);
        e.components["MeshRenderer"] = parsed("{ \"mesh\": \"" + mesh + "\", \"material\": \"" + material + "\" }");
        return e.id;
    }
    // A stem and three crowns, one of them mirrored, below `parent`.
    std::vector<sc::LocalId> four_parts(sc::LocalId parent) {
        return {part(parent, "Stem", bark, R"({ "position": [0, 0.5, 0], "scale": [0.3, 1, 0.3] })"), part(parent, "Crown A", leaf, R"({ "position": [0, 1.5, 0], "scale": [1, 1, 1] })"),
                part(parent, "Crown B", leaf, R"({ "position": [0.6, 1.2, 0.1], "rotation": [0, 0.3826834, 0, 0.9238795], "scale": [0.6, 0.6, 0.6] })"),
                part(parent, "Crown C", leaf, R"({ "position": [-0.6, 1.1, -0.1], "scale": [-0.5, 0.5, 0.5] })")};
    }
    // The tree with a LOD group of three levels of four parts each, one node between the group and its parts.
    sc::LocalId tree_with_levels() {
        const sc::LocalId root = doc.create("Tree", {}).id;
        doc.find(root)->components["Transform"] = parsed(R"({ "position": [0, 0, 0] })");
        doc.find(root)->components["LodGroup"] = parsed(R"({ "size": 2, "reference_point": [0, 1, 0], "cross_fade": true, "levels": [{ "screen_height": 0.6, "fade_width": 0.05 }, { "screen_height": 0.3, "fade_width": 0.05 }, { "screen_height": 0.01, "fade_width": 0.05 }] })");
        for (int level = 0; level < 3; ++level) {
            const sc::LocalId node = doc.create("Level " + std::to_string(level), root).id;
            doc.find(node)->components["Transform"] = parsed(R"({ "position": [0, 0.01, 0], "rotation": [0, 0.1, 0, 0.9949874] })");
            for (const sc::LocalId id : four_parts(node)) doc.find(id)->components["LodMember"] = parsed("{ \"group\": \"" + root.str() + "\", \"level\": " + std::to_string(level) + " }");
        }
        return root;
    }
    // The same four parts below a root of their own, without a LOD group.
    sc::LocalId tree_without_levels() {
        const sc::LocalId root = doc.create("Tree", {}).id;
        doc.find(root)->components["Transform"] = parsed(R"({ "position": [0, 0, 0] })");
        (void)four_parts(root);
        return root;
    }
    [[nodiscard]] bool switch_to(sc::LocalId root, bool on, float fraction, rn::ImpostorSwitch& out, std::string& why) {
        a::Database db(tmp.path());
        if (!db.open()) { why = "no database"; return false; }
        db.scan();
        if (!rn::switch_impostor(doc, root, on, on ? std::optional<float>(fraction) : std::nullopt, no_prefab, rn::database_mesh_boxes(db), out, why)) return false;
        for (const sc::Command& c : out.commands) if (const sc::Result r = sc::apply(doc, c); !r.ok) { why = r.reason; return false; }
        return true;
    }
};

std::vector<rn::ImpostorRequest> requests_of(const sc::Document& doc) {
    std::vector<rn::ImpostorRequest> out;
    std::string error;
    JAGE_CHECK(rn::impostor_requests(doc, rn::RenderSettings{}, out, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    return out;
}
// What a world's frame holds when the impostor of `key` is there.
std::vector<rn::ExtractedInstance> instances_of(const sc::Document& doc, std::uint64_t key) {
    jage::ecs::World world;
    (void)sc::instantiate(doc, world);
    world.advance_tick();
    const rn::ImpostorSpheres spheres{{key, {0, 1, 0, 1.5f}}};
    rn::Extractor extractor;
    extractor.set_impostors(&spheres, 1, 77);
    std::vector<rn::ExtractedInstance> instances;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera camera;
    (void)extractor.extract(world, instances, lights, camera);
    return instances;
}
std::vector<rn::ExtractedInstance> shown_groups(const sc::Document& doc, std::uint64_t key) {
    std::vector<rn::ExtractedInstance> instances = instances_of(doc, key);
    std::erase_if(instances, [](const rn::ExtractedInstance& x) { return !x.group_impostor; });
    return instances;
}

struct Shared {
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    Shared() {
        device = jage::test::try_create_native_device("group-impostor-tests", true);
        if (!device) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        JAGE_CHECK(renderer->init(error));
    }
};
Shared& shared() {
    static Shared s;
    return s;
}
// The document's tree under one sun, seen from in front of its middle.
struct TreeStage {
    rn::Renderer renderer;
    jage::ecs::World world;
    jage::ecs::Entity eye{};
    rn::RenderSettings settings = rn::test_scene_settings();
    std::string error;
    bool ok = false;

    explicit TreeStage(TreeProject& t) : renderer(*shared().device) {
        if (!renderer.init(error)) return;
        a::Database db(t.tmp.path());
        if (!db.open()) { error = "no database"; return; }
        db.scan();
        if (!rn::bind_project_assets(renderer, t.project, db, t.doc, error)) return;
        (void)sc::instantiate(t.doc, world);
        std::vector<jage::ecs::Entity> others;
        jage::ecs::Query lights_and_cameras(world, jage::ecs::QueryDesc{{jage::ecs::type_id<rn::Camera>()}, {}, {}, {}, false});
        for (jage::ecs::ChunkView& v : lights_and_cameras.chunks()) others.insert(others.end(), v.entities().begin(), v.entities().end());
        jage::ecs::Query lights(world, jage::ecs::QueryDesc{{jage::ecs::type_id<rn::Light>()}, {}, {}, {}, false});
        for (jage::ecs::ChunkView& v : lights.chunks()) others.insert(others.end(), v.entities().begin(), v.entities().end());
        for (const jage::ecs::Entity e : others) (void)world.destroy(e);
        const auto sun = world.create<sc::Transform, rn::Light>();
        world.get<sc::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-35, 30, 0);
        world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*world.get<rn::Light>(sun), 2.5f);
        eye = world.create<sc::Transform, rn::Camera>();
        world.get<rn::Camera>(eye)->fov = 60;
        world.get<rn::Camera>(eye)->clear_flags = rn::CameraClearFlags::SolidColor;
        world.get<rn::Camera>(eye)->clear_color = {0, 0, 0, 1};
        settings.width = settings.height = 256;
        ok = true;
    }
    [[nodiscard]] bool frame(float distance, std::vector<std::uint8_t>& pixels) {
        if (!ok) return false;
        world.get<sc::Transform>(eye)->position = {0, 1, distance};
        world.advance_tick();
        return renderer.render_to_image(world, settings, pixels, error);
    }
};
// One frame of the document from `distance` metres.
bool frame_of(TreeProject& t, float distance, std::vector<std::uint8_t>& pixels, rn::RenderStats& stats, std::string& error) {
    TreeStage stage(t);
    const bool drawn = stage.frame(distance, pixels);
    error = stage.error;
    stats = stage.renderer.stats();
    return drawn;
}
std::size_t covered(const std::vector<std::uint8_t>& im) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < im.size(); i += 4) n += im[i] + im[i + 1] + im[i + 2] > 12 ? 1 : 0; return n; }
}  // namespace

// The document's bake and the world's draw find one impostor under one key: mirrored, nested, moved with the tree, and not with a part moved.
JAGE_TEST(impostor, a_group_has_the_same_key_in_its_document_and_in_the_world) {
    TreeProject t("group-impostor-key");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const sc::LocalId root = t.tree_with_levels();
    t.doc.find(root)->components["Impostor"] = parsed(R"({ "screen_fraction": 0.1, "frames": 4, "frame_size": 32 })");
    const std::vector<rn::ImpostorRequest> asked = requests_of(t.doc);
    JAGE_CHECK(asked.size() == 1);
    if (asked.size() != 1) return;
    JAGE_CHECK(asked[0].parts.size() == 4 && asked[0].level == 1 && asked[0].key != 0);
    std::vector<rn::ExtractedInstance> shown = shown_groups(t.doc, asked[0].key);
    JAGE_CHECK(shown.size() == 1);
    if (shown.size() == 1) JAGE_CHECK(shown[0].lod_level == 3 && shown[0].mesh_key == 77 && shown[0].has_bounds && shown[0].impostor_level == 1);
    // the tree elsewhere, turned and larger, has the same impostor
    t.doc.find(root)->components["Transform"] = parsed(R"({ "position": [5, 1, -3], "rotation": [0, 0.7071068, 0, 0.7071068], "scale": [2, 2, 2] })");
    const std::vector<rn::ImpostorRequest> moved = requests_of(t.doc);
    JAGE_CHECK(moved.size() == 1 && moved[0].key == asked[0].key && shown_groups(t.doc, asked[0].key).size() == 1);
    // a part of the level elsewhere is another tree, in both; a part of another level is not
    const auto place_part = [&](const char* level, const char* transform) {
        for (const sc::LocalId id : t.doc.find(t.doc.find_name(level)->id)->children) if (t.doc.find(id)->name == "Crown B") t.doc.find(id)->components["Transform"] = parsed(transform);
    };
    for (const char* other : {"Level 0", "Level 2"}) place_part(other, R"({ "position": [0.1, 2, 0.1] })");
    JAGE_CHECK(requests_of(t.doc)[0].key == asked[0].key && shown_groups(t.doc, asked[0].key).size() == 1);
    place_part("Level 1", R"({ "position": [0.1, 2, 0.1] })");
    const std::vector<rn::ImpostorRequest> changed = requests_of(t.doc);
    JAGE_CHECK(changed.size() == 1 && changed[0].key != asked[0].key && shown_groups(t.doc, asked[0].key).empty() && shown_groups(t.doc, changed[0].key).size() == 1);
}

// The rain and the snow meet the same cover whether a tree is drawn as its parts or as its impostor (manual chapter 15, "The map from above").
JAGE_TEST(impostor, a_tree_far_away_keeps_the_rain_off_as_its_parts_do) {
    TreeProject t("group-impostor-cover");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const sc::LocalId root = t.tree_with_levels();
    t.doc.find(root)->components["Impostor"] = parsed(R"({ "screen_fraction": 0.1, "frames": 4, "frame_size": 32 })");
    const auto parts = t.doc.find(t.doc.find_name("Level 1")->id)->children;
    const auto set = [&](std::size_t first, const char* cover, const char* shadow) {
        for (std::size_t i = first; i < parts.size(); ++i) {
            json::Value& mr = t.doc.find(parts[i])->components["MeshRenderer"];
            mr.set("weather_cover", json::Value(cover));
            mr.set("shadow_casting_mode", json::Value(shadow));
        }
        const std::vector<rn::ImpostorRequest> asked = requests_of(t.doc);
        return std::pair{asked.size() == 1 ? asked[0].parts.size() : 0, shown_groups(t.doc, asked.size() == 1 ? asked[0].key : 0)};
    };
    const auto is = [](const std::pair<std::size_t, std::vector<rn::ExtractedInstance>>& got, std::size_t count, bool covers, bool casts) {
        return got.first == count && got.second.size() == 1 && rn::covers_from_above(got.second[0]) == covers && rn::casts_in_lights(got.second[0]) == casts;
    };
    JAGE_CHECK(is(set(0, "Auto", "On"), 4, true, true) && is(set(0, "Auto", "Off"), 4, false, false) && is(set(0, "Off", "On"), 4, false, true) && is(set(0, "On", "Off"), 4, true, false));
    // an unseen cover is no part of the picture
    JAGE_CHECK(is(set(0, "Off", "On"), 4, false, true) && is(set(3, "Only", "On"), 3, false, true));
}

// An impostor leaves with a far-field cell when that cell holds every part of its picture, whichever part is missing.
JAGE_TEST(impostor, an_impostor_leaves_with_the_far_field_cell_that_holds_all_its_parts) {
    TreeProject t("group-impostor-cells");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    t.doc.find(t.tree_with_levels())->components["Impostor"] = parsed(R"({ "screen_fraction": 0.1, "frames": 4, "frame_size": 32 })");
    const std::vector<rn::ImpostorRequest> asked = requests_of(t.doc);
    JAGE_CHECK(asked.size() == 1);
    if (asked.size() != 1) return;
    std::vector<rn::ExtractedInstance> all = instances_of(t.doc, asked[0].key);
    // the impostor's cell with part `k` of level `level` in `cell` and every other one in cell 3
    const auto cell = [&](std::uint32_t level, int k, std::int32_t other) {
        for (rn::ExtractedInstance& e : all) e.hlod_cell = e.group_impostor ? -7 : e.lod_group != 0 && e.lod_level == level && k-- == 0 ? other : 3;
        rn::cell_group_impostors(all);
        const auto it = std::ranges::find_if(all, [](const rn::ExtractedInstance& e) { return e.group_impostor; });
        return it != all.end() ? it->hlod_cell : -8;
    };
    JAGE_CHECK(cell(1, -1, 3) == 3);
    for (int k = 0; k < 4; ++k) JAGE_CHECK(cell(1, k, -1) == -1 && cell(1, k, 4) == -1 && cell(0, k, -1) == 3 && cell(2, k, -1) == 3);
}

// Two trees of one kind share one impostor, and what cannot be in it stays out of it by name.
JAGE_TEST(impostor, equal_trees_share_one_impostor_and_moving_parts_stay_out) {
    TreeProject t("group-impostor-share");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const sc::LocalId first = t.tree_with_levels(), second = t.tree_with_levels();
    for (const sc::LocalId id : {first, second}) t.doc.find(id)->components["Impostor"] = parsed(R"({ "screen_fraction": 0.1, "frames": 4, "frame_size": 32 })");
    std::vector<rn::ImpostorRequest> asked = requests_of(t.doc);
    JAGE_CHECK(asked.size() == 1 && asked[0].repeats.size() == 1 && shown_groups(t.doc, asked[0].key).size() == 2);
    for (const sc::LocalId id : t.doc.subtree(second)) if (t.doc.find(id)->name == "Crown C") t.doc.find(id)->components["Cloth"] = parsed("{}");
    asked = requests_of(t.doc);
    JAGE_CHECK(asked.size() == 2);
    if (asked.size() == 2) JAGE_CHECK(asked[1].parts.size() == 3);
    rn::ImpostorSwitch made;
    std::string why;
    JAGE_CHECK(t.switch_to(second, true, 0.2f, made, why) && why.empty());
    JAGE_CHECK(std::ranges::any_of(made.stays, [](const rn::ImpostorSwitch::Stay& s) { return s.entity == "Crown C"; }));
}

// On and off again leave the document as it was, with a LOD group, without one and with one endless level made by hand, and a part's own impostor is left alone.
JAGE_TEST(impostor, the_switch_takes_back_what_it_added_and_nothing_else) {
    for (const char* form : {"levels", "flat", "flat by distance", "by hand"}) {
        const bool levels = std::string_view(form) == "levels", by_hand = std::string_view(form) == "by hand";
        TreeProject t(by_hand ? "group-impostor-by-hand" : levels ? "group-impostor-on-off" : "group-impostor-on-off-flat");
        JAGE_CHECK(t.ok);
        if (!t.ok) return;
        const sc::LocalId root = levels ? t.tree_with_levels() : t.tree_without_levels();
        if (by_hand) {
            t.doc.find(root)->components["LodGroup"] = parsed(R"({ "size": 3, "reference_point": [0, 1, 0], "cross_fade": true, "levels": [{ "screen_height": 0, "fade_width": 0.05 }] })");
            for (const sc::LocalId id : t.doc.subtree(root)) if (t.doc.find(id)->components.contains("MeshRenderer")) t.doc.find(id)->components["LodMember"] = parsed("{ \"group\": \"" + root.str() + "\", \"level\": 0 }");
        }
        sc::LocalId stem;
        for (const sc::LocalId id : t.doc.subtree(root)) if (t.doc.find(id)->name == "Stem") { stem = id; break; }
        t.doc.find(stem)->components["Impostor"] = parsed(R"({ "screen_fraction": 0.02, "frames": 6 })");
        const std::string before = json::write(t.doc.entity_json(root));
        rn::ImpostorSwitch on, off;
        std::string why;
        JAGE_CHECK(t.switch_to(root, true, 0.1f, on, why));
        if (!why.empty()) std::printf("    %s\n", why.c_str());
        JAGE_CHECK(on.groups.size() == 1 && on.groups[0].made == (!levels && !by_hand) && on.groups[0].parts == 4 && t.doc.find(root)->components.contains("Impostor") && rn::impostor_switched_on(t.doc, root));
        JAGE_CHECK(requests_of(t.doc).size() == 2);
        rn::ImpostorSwitch again;
        JAGE_CHECK(t.switch_to(root, true, 0.1f, again, why) && again.commands.empty());
        const auto* fades = t.doc.find(root)->components["LodGroup"].find("animate_cross_fade");
        JAGE_CHECK(!on.groups[0].made || (fades != nullptr && fades->as_bool()));
        if (std::string_view(form) == "flat by distance") t.doc.find(root)->components["LodGroup"].set("animate_cross_fade", json::Value(false));  // as an older switch made it
        JAGE_CHECK(t.switch_to(root, false, 0, off, why) && json::write(t.doc.entity_json(root)) == before && off.stays.size() == (by_hand ? 1u : 0u));
    }
}

// The atlas is made of the four parts where they stand: a bake of one wide frame covers what the parts cover.
JAGE_TEST(impostor, the_bake_holds_every_part_where_it_stands) {
    TreeProject t("group-impostor-bake");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const sc::LocalId root = t.tree_with_levels();
    t.doc.find(root)->components["Impostor"] = parsed(R"({ "screen_fraction": 0.1, "frames": 4, "frame_size": 64 })");
    a::Database db(t.tmp.path());
    JAGE_CHECK(db.open());
    db.scan();
    std::vector<rn::ProjectImpostor> made;
    std::string error;
    JAGE_CHECK(rn::derive_project_impostors(t.project, db, t.doc, rn::RenderSettings{}, "desktop", made, error, rn::ImpostorDerivation{.capture = false}));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(made.size() == 1);
    if (made.size() != 1) return;
    const a::ImpostorBlob& b = made[0].blob;
    std::printf("    centre %.2f %.2f %.2f radius %.2f, %u covered texels\n", static_cast<double>(b.center[0]), static_cast<double>(b.center[1]), static_cast<double>(b.center[2]), static_cast<double>(b.radius), b.covered_texels);
    // the model's cube is 2 m wide: the crown's top at 2.51 m, the stem's foot at -0.49 m, 2.6 m from side to side
    JAGE_CHECK(b.center[1] > 0.9f && b.center[1] < 1.1f && b.radius > 1.9f && b.radius < 2.3f && b.covered_texels > 1000);
    std::size_t brown = 0, green = 0;
    for (std::size_t i = 0; i + 3 < b.albedo.size(); i += 4) {
        if (b.albedo[i + 3] < 128) continue;
        brown += b.albedo[i] > b.albedo[i + 1] ? 1 : 0;
        green += b.albedo[i + 1] > b.albedo[i] ? 1 : 0;
    }
    JAGE_CHECK(brown > 50 && green > 500);
}

// Past the fraction one instance draws and no part does, nearer the meshes return, and switched off the frame is the former one to the byte.
JAGE_TEST(impostorgpu, one_instance_stands_for_the_tree_and_off_gives_the_frame_back) {
    if (!jage::test::require_graphics_device(shared().renderer, "one impostor for a whole tree")) return;
    for (const bool levels : {true, false}) {
        TreeProject t(levels ? "group-impostor-frame" : "group-impostor-frame-flat");
        JAGE_CHECK(t.ok);
        if (!t.ok) return;
        const sc::LocalId root = levels ? t.tree_with_levels() : t.tree_without_levels();
        // the tree's 2 m stand for a tenth of the view at 17.3 m
        constexpr float kNear = 6.0f, kFar = 30.0f;
        std::vector<std::uint8_t> far_before, near_before, far_on, near_on, far_off;
        rn::RenderStats s0, s1, s2, s3, s4;
        std::string error;
        JAGE_CHECK(frame_of(t, kFar, far_before, s0, error) && frame_of(t, kNear, near_before, s1, error));
        JAGE_CHECK(s0.impostors == 0 && s0.visible >= 4);
        rn::ImpostorSwitch on, off;
        JAGE_CHECK(t.switch_to(root, true, 0.1f, on, error));
        JAGE_CHECK(frame_of(t, kFar, far_on, s2, error) && frame_of(t, kNear, near_on, s3, error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        std::printf("    %s: far %zu pixels as %u meshes with %llu triangles, %zu as %u impostors with %llu triangles, %u instances in view; near %u impostors\n", levels ? "three levels" : "no level", covered(far_before), s0.visible,
                    static_cast<unsigned long long>(s0.triangles), covered(far_on), s2.impostors, static_cast<unsigned long long>(s2.triangles), s2.visible, s3.impostors);
        JAGE_CHECK(s2.impostors == 1 && s2.visible == 1 && s2.triangles < s0.triangles);
        JAGE_CHECK(covered(far_on) * 10 > covered(far_before) * 7 && covered(far_on) * 10 < covered(far_before) * 13);
        JAGE_CHECK(s3.impostors == 0 && s3.visible == s1.visible && near_on == near_before);
        JAGE_CHECK(t.switch_to(root, false, 0, off, error) && frame_of(t, kFar, far_off, s4, error) && far_off == far_before);
    }
}

// A crown of a material no far-field cell takes keeps its impostor when the trunk's cell shows its proxy, whichever part has the smaller id.
JAGE_TEST(impostorgpu, a_tree_keeps_its_crown_when_its_trunk_goes_into_the_far_field) {
    if (!jage::test::require_graphics_device(shared().renderer, "an impostor in the far field")) return;
    for (const int form : {0, 1, 2}) {  // the whole tree in the cell, then the crowns outside it with the stem's id the smallest and the largest
        TreeProject t("group-impostor-far-field");
        JAGE_CHECK(t.ok);
        if (!t.ok) return;
        if (form != 0) JAGE_CHECK(p::write_text(p::join(t.tmp.path(), "assets/materials/leaf.material.json"), R"({"format": "jage-material", "version": 2, "name": "leaf", "shader": "Unlit", "properties": {"_BaseColor": [0.1, 0.6, 0.15, 1.0]}})" "\n"));
        const sc::LocalId root = t.tree_with_levels();
        t.doc.find(root)->components["Transform"] = parsed(R"({ "position": [8, 0, 8] })");
        std::uint64_t stem = sc::kFirstStableRef + (form == 1 ? 0u : 1000u), crown = sc::kFirstStableRef + 100;
        for (const sc::LocalId id : t.doc.subtree(root)) {
            sc::Entity& e = *t.doc.find(id);
            if (!e.components.contains("MeshRenderer")) continue;
            e.components["MeshRenderer"].set("is_static", json::Value(true));
            e.stable = e.name == "Stem" ? stem++ : crown++;
        }
        rn::ImpostorSwitch on;
        std::string error, folder;
        JAGE_CHECK(t.switch_to(root, true, 0.1f, on, error));
        {
            a::Database db(t.tmp.path());
            JAGE_CHECK(db.open());
            db.scan();
            rn::ProjectHlodBake bake;
            JAGE_CHECK(rn::hlod_folder(t.project, t.doc.name(), folder, error) && rn::bake_scene_hlod(db, t.doc, folder, rn::RenderSettings{}, bake, error) && bake.cells.size() == 1 && bake.static_parts == (form == 0 ? 12u : 3u));
        }
        TreeStage stage(t);
        JAGE_CHECK(stage.ok);
        if (!stage.ok) { std::printf("    %s%s\n", error.c_str(), stage.error.c_str()); return; }
        const auto green = [&](bool cells) {
            stage.settings.hlod_switch_distance = cells ? 10.0f : 4000.0f;
            stage.world.get<sc::Transform>(stage.eye)->position = {8, 1, 38};
            stage.world.advance_tick();
            std::vector<std::uint8_t> im;
            JAGE_CHECK(stage.renderer.render_to_image(stage.world, stage.settings, im, stage.error) && stage.renderer.stats().hlod_proxy_draws == (cells ? 1u : 0u));
            std::size_t n = 0;
            for (std::size_t i = 0; i + 3 < im.size(); i += 4) n += im[i + 1] > im[i] + 20 ? 1 : 0;
            return n;
        };
        const std::size_t before = green(false), after = green(true);
        std::printf("    form %d: %zu green pixels without the cell, %zu with it, %u impostors\n", form, before, after, stage.renderer.stats().impostors);
        JAGE_CHECK(before > 100 && after * 10 > before * 7 && stage.renderer.stats().impostors == (form == 0 ? 0u : 1u));
    }
}

// The parts of a tree in the wind draw the sun's moving tiles only while their group shows them; the impostor's shadow stands still.
JAGE_TEST(impostorgpu, a_swaying_tree_rests_in_the_shadow_maps_while_its_impostor_stands) {
    if (!jage::test::require_graphics_device(shared().renderer, "one impostor for a whole tree")) return;
    TreeProject t("group-impostor-wind");
    JAGE_CHECK(t.ok && p::write_text(p::join(t.tmp.path(), "assets/materials/leaf.material.json"),
                                     R"({"format": "jage-material", "version": 2, "name": "leaf", "shader": "Lit", "properties": {"_BaseColor": [0.1, 0.6, 0.15, 1.0], "_WindSway": 0.05, "_WindFrequency": 1.0, "_WindHeight": 2.0}})" "\n"));
    if (!t.ok) return;
    rn::ImpostorSwitch on;
    std::string error;
    JAGE_CHECK(t.switch_to(t.tree_with_levels(), true, 0.1f, on, error));
    TreeStage stage(t);
    JAGE_CHECK(stage.ok);
    if (!stage.ok) { std::printf("    %s\n", stage.error.c_str()); return; }
    // the moving tiles of the last frame: thirty still ones bring a caster to rest
    const auto moving = [&](float distance, bool impostors, bool has = true) {
        stage.settings.impostors = impostors;
        std::vector<std::uint8_t> pixels;
        for (int k = 0; k < 34; ++k) {
            stage.settings.time_seconds += 1.0 / 30;
            JAGE_CHECK(stage.frame(distance, pixels));
        }
        JAGE_CHECK(stage.renderer.stats().impostors == (impostors && has && distance > 20 ? 1u : 0u));
        return stage.renderer.stats().sun_shadow_views_moving;
    };
    const std::uint32_t near_first = moving(6, true), far = moving(30, true), near_again = moving(6, true), meshes_far = moving(30, false), far_again = moving(30, true);
    std::printf("    the sun's moving tiles: near %u, far %u, near again %u, far without impostors %u, far again %u\n", near_first, far, near_again, meshes_far, far_again);
    JAGE_CHECK(near_first > 0 && far == 0 && near_again == near_first && meshes_far > 0 && far_again == 0);
    // the tree loses its impostor and gets it again while it stands far away and nothing else of it changes
    jage::ecs::Entity root{};
    jage::ecs::Query groups(stage.world, jage::ecs::QueryDesc{{jage::ecs::type_id<rn::Impostor>()}, {}, {}, {}, false});
    for (jage::ecs::ChunkView& v : groups.chunks()) for (const jage::ecs::Entity e : v.entities()) root = e;
    const rn::Impostor* found = stage.world.get<rn::Impostor>(root);
    JAGE_CHECK(found != nullptr);
    if (found == nullptr) return;
    const rn::Impostor kept = *found;
    stage.world.remove(root, jage::ecs::type_id<rn::Impostor>());
    const std::uint32_t without = moving(30, true, false);
    JAGE_CHECK(stage.world.set(root, kept));
    const std::uint32_t with = moving(30, true);
    std::printf("    far with its impostor taken off %u, put back %u\n", without, with);
    JAGE_CHECK(without > 0 && with == 0);
}

// A streamed prefab and a chunk copy what they bind off the document: the copy gives the group the key its world draws by.
JAGE_TEST(impostorgpu, a_streamed_tree_binds_the_impostor_its_world_asks_for) {
    if (!jage::test::require_graphics_device(shared().renderer, "a streamed tree's impostor")) return;
    TreeProject t("group-impostor-streamed");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const sc::LocalId root = t.tree_with_levels();
    t.doc.find(root)->components["Impostor"] = parsed(R"({ "screen_fraction": 0.1, "frames": 4, "frame_size": 32 })");
    // a cloth and a disabled node are in neither
    for (const sc::LocalId id : t.doc.subtree(root)) {
        sc::Entity& e = *t.doc.find(id);
        if (e.name == "Crown A") e.components["Cloth"] = parsed("{}");
        if (e.name == "Crown C") e.components["Enabled"] = parsed(R"({ "value": false })");
    }
    const std::vector<rn::ImpostorRequest> asked = requests_of(t.doc);
    JAGE_CHECK(asked.size() == 1);
    if (asked.size() != 1) return;
    JAGE_CHECK(asked[0].parts.size() == 2 && shown_groups(t.doc, asked[0].key).size() == 1);
    rn::Renderer renderer(*shared().device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::StreamedAssets streamed(renderer, t.project);
    JAGE_CHECK(streamed.start(error) && streamed.want_prefab_document(1, "tree", t.doc));
    for (const jage::test::HangDeadline deadline; streamed.prefabs_pending() != 0 && deadline.open(); p::sleep_ns(200'000)) streamed.upload();
    JAGE_CHECK(streamed.prefabs_pending() == 0 && renderer.impostor_bound(asked[0].key));
}

// The command draws both halves at the height the impostor takes over at and reports what each costs.
JAGE_TEST(impostorgpu, the_preview_shows_the_meshes_beside_the_impostor) {
    if (!jage::test::require_graphics_device(shared().renderer, "the preview of a tree's impostor")) return;
    TreeProject t("group-impostor-preview");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    (void)t.tree_with_levels();
    JAGE_CHECK(t.doc.save());
    std::string folder, before, after, error;
    JAGE_CHECK(t.project.scene_path("main", "", folder, error));
    const std::string file = p::join(folder, "objects/" + t.doc.find_name("Tree")->id.str() + ".json");
    JAGE_CHECK(p::read_text(file, before) && before.find("\"LodGroup\"") != std::string::npos);
    const std::string png = p::join(t.tmp.path(), "preview.png"), report = p::join(t.tmp.path(), "preview.json");
    p::ProcessResult res;
    const std::string_view args[] = {"impostor", "preview", t.tmp.path(), "main", "--entity", "Tree", "--screen-fraction", "0.25", "--out", png, "--report", report};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    std::string text;
    json::Value r;
    json::ParseError at;
    std::vector<std::uint8_t> bytes;
    a::Image picture;
    const bool read = p::read_text(report, text) && json::parse(text, r, at) && p::read_file(png, bytes) && a::decode_image_rgba8(bytes, picture, error);
    JAGE_CHECK(read);
    if (!read) { std::printf("    %s\n", (res.stdout_text + res.stderr_text).c_str()); return; }
    std::printf("    %s\n", text.c_str());
    const auto of = [&](const char* half, const char* key) { return r.find(half)->find(key)->as_double(); };
    JAGE_CHECK(r.find("levels")->as_double() == 3 && r.find("parts")->as_double() == 4 && r.find("shown")->as_double() == 2);
    JAGE_CHECK(of("impostor", "draws") >= 1 && of("impostor", "triangles") < of("mesh", "triangles") && of("mesh", "bytes") > 0 && of("impostor", "bytes") > 0);
    JAGE_CHECK(picture.width == 2 * picture.height);
    // both halves show the tree: about as many pixels off the sky's colour on either side
    std::size_t off_sky[2] = {0, 0};
    for (std::uint32_t y = 0; y < picture.height; ++y) for (std::uint32_t x = 0; x < picture.width; ++x) {
        const std::uint8_t* q = &picture.pixels[(std::size_t{y} * picture.width + x) * 4];
        off_sky[x < picture.height ? 0 : 1] += q[2] < q[1] + 10 || q[0] > q[2] ? 1 : 0;
    }
    std::printf("    %zu pixels as meshes, %zu as impostor\n", off_sky[0], off_sky[1]);
    JAGE_CHECK(off_sky[0] > 200 && off_sky[1] * 10 > off_sky[0] * 7 && off_sky[1] * 10 < off_sky[0] * 13);
    // the scene's file is as it was
    JAGE_CHECK(p::read_text(file, after) && after == before);
}
