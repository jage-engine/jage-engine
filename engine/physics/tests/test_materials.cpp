// Physics materials (manual 35, "Physics materials", "Contact log"): one test per acceptance line of physics.materials.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace p = jage::physics;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {

constexpr std::uint64_t kIce = 0x5e1ea5e000310801ull, kRubber = 0x5e1ea5e000310802ull, kMetal = 0x5e1ea5e000310803ull, kGrass = 0x5e1ea5e000310804ull;

p::MaterialValues values(float friction, float restitution, const char* surface = "") {
    p::MaterialValues v;
    v.friction = friction;
    v.restitution = restitution;
    if (surface[0] != 0) v.surface = jage::schema::intern(surface);
    return v;
}

e::Entity box(e::World& w, p::Vec3 at, p::Vec3 size, bool dynamic, std::uint64_t material = 0) {
    p::link_physics_components();
    const e::Entity x = w.create<Transform, p::Collider>();
    w.get<Transform>(x)->position = at;
    w.get<p::Collider>(x)->size = size;
    w.get<p::Collider>(x)->material.id = material;
    if (dynamic) w.add(x, e::type_id<p::RigidBody>());
    return x;
}

e::Entity sphere(e::World& w, p::Vec3 at, float diameter, std::uint64_t material = 0) {
    const e::Entity x = box(w, at, {diameter, diameter, diameter}, true, material);
    w.get<p::Collider>(x)->shape = p::ShapeKind::Sphere;
    return x;
}

void steps(e::World& w, int n, float dt = 1.0f / 60) { for (int i = 0; i < n; ++i) p::step(w, dt); }

float peak_after_bounce(e::World& w, e::Entity ball) {
    float peak = 0;
    bool fallen = false;
    for (int i = 0; i < 240; ++i) {
        p::step(w, 1.0f / 60);
        const float y = w.get_read<Transform>(ball)->position.y;
        if (y < 0.6f) fallen = true;
        if (fallen) peak = std::max(peak, y);
    }
    return peak;
}

// a box pushed along +x on a floor; how far it slides in two seconds
float slide(std::uint64_t box_material, std::uint64_t floor_material) {
    e::World w;
    (void)box(w, {0, -0.5f, 0}, {100, 1, 4}, false, floor_material);
    const e::Entity b = box(w, {0, 0.5f, 0}, {1, 1, 1}, true, box_material);
    w.get<p::RigidBody>(b)->linear_velocity = {6, 0, 0};
    steps(w, 120);
    const float x = w.get_read<Transform>(b)->position.x;
    p::release(w);
    return x;
}

// Two chunks of a flat 9 x 9 terrain, 2 m apart, painted: quads with x below 4 layer 0 (ice), the rest layer 1 (rubber); a record of metal.
struct Painted {
    std::vector<float> heights;
    std::vector<std::uint8_t> paint;
    std::vector<p::TerrainLayerMaterial> layers;
    std::vector<p::StaticRecord> records;
    p::StaticBlockDesc desc;
};
void painted(Painted& t) {
    t.heights.assign(9 * 9, 0.0f);
    t.paint.assign(8 * 8, 1);
    for (std::uint32_t z = 0; z < 8; ++z) for (std::uint32_t x = 0; x < 4; ++x) t.paint[z * 8 + x] = 0;
    t.layers = {p::TerrainLayerMaterial{kIce, 0.0f, 0}, p::TerrainLayerMaterial{kRubber, 2.0f, 0}};
    p::StaticRecord r;
    r.stable_id = 0x4000'0010;
    r.size = {2, 2, 2};
    r.material = kMetal;
    r.friction = 0.3f;
    r.matrix[9] = 13;
    r.matrix[10] = 1;
    r.matrix[11] = 13;
    t.records = {r};
    t.desc.chunk = 0;
    t.desc.records = t.records;
    t.desc.terrain.stable_id = 0x4000'00FF;
    t.desc.terrain.samples = 9;
    t.desc.terrain.spacing = 2;
    t.desc.terrain.heights = t.heights;
    t.desc.terrain.paint = t.paint;
    t.desc.terrain.layers = t.layers;
}
bool commit_painted(e::World& w, Painted& t) {
    std::string error;
    p::PreparedBlock b;
    const bool ok = p::reserve_static_blocks(w, 1, 1, error) && p::prepare_static_block(t.desc, b, error) && p::commit_static_blocks(w, std::span<p::PreparedBlock>(&b, 1), error);
    if (!ok) std::printf("block: %s\n", error.c_str());
    return ok;
}

void bind_all() {
    p::bind_material(kIce, values(0.0f, 0, "ice"));
    p::bind_material(kRubber, values(2.0f, 1, "rubber"));
    p::bind_material(kMetal, values(0.3f, 0.2f, "metal"));
    p::bind_material(kGrass, values(1.0f, 0, "grass"));
}

}  // namespace

JAGE_TEST(materials, a_collider_with_a_material_collides_with_its_friction_and_restitution_and_one_without_with_the_defaults) {
    bind_all();
    JAGE_CHECK(p::material_values(0).friction == 0.5f && p::material_values(0).restitution == 0 && p::material_values(0).surface.empty());
    JAGE_CHECK(p::material_values(0x5e1ea5e0003108ffull).friction == 0.5f && !p::material_bound(0x5e1ea5e0003108ffull));
    {
        e::World w;
        (void)box(w, {0, -0.5f, 0}, {10, 1, 10}, false, kRubber);
        const e::Entity bouncy = sphere(w, {0, 3, 0}, 1, kRubber);
        const float rubber = peak_after_bounce(w, bouncy);
        p::release(w);
        e::World v;
        (void)box(v, {0, -0.5f, 0}, {10, 1, 10}, false);
        const e::Entity plain = sphere(v, {0, 3, 0}, 1);
        const float plain_peak = peak_after_bounce(v, plain);
        p::release(v);
        JAGE_CHECK(rubber > 2.0f);
        JAGE_CHECK(plain_peak < 0.7f);
    }
    // friction: ice on ice slides on, the defaults stop sooner, rubber at once
    const float ice = slide(kIce, kIce), plain = slide(0, 0), rubber = slide(kRubber, kRubber);
    JAGE_CHECK(ice > plain + 2 && plain > rubber);
}

JAGE_TEST(materials, a_rebind_with_other_values_changes_the_body_at_the_next_sync) {
    constexpr std::uint64_t kChanging = 0x5e1ea5e000310810ull;
    p::bind_material(kChanging, values(0.0f, 0));
    e::World w;
    (void)box(w, {0, -0.5f, 0}, {100, 1, 4}, false, kChanging);
    // flat, so the grip of the new values stops it instead of tipping it over
    const e::Entity b = box(w, {0, 0.1f, 0}, {2, 0.2f, 2}, true, kChanging);
    w.get<p::RigidBody>(b)->linear_velocity = {6, 0, 0};
    steps(w, 30);
    const float before = w.get_read<p::RigidBody>(b)->linear_velocity.x;
    JAGE_CHECK(before > 5.5f);
    p::bind_material(kChanging, values(2.0f, 0));
    const std::uint32_t builds = p::stats(w).shape_builds;
    steps(w, 60);
    JAGE_CHECK(p::stats(w).shape_builds == builds + 2);
    JAGE_CHECK(std::fabs(w.get_read<p::RigidBody>(b)->linear_velocity.x) < 0.5f);
    p::release(w);
}

JAGE_TEST(materials, a_ray_a_move_and_a_contact_report_the_colliders_the_records_and_the_painted_quads_material) {
    bind_all();
    e::World w;
    const e::Entity plate = box(w, {30, 0.5f, 3}, {2, 1, 2}, false, kGrass);
    Painted t;
    painted(t);
    JAGE_CHECK(commit_painted(w, t));
    p::sync(w);
    p::Hit h;
    JAGE_CHECK(p::raycast(w, {30, 5, 3}, {0, -1, 0}, 10, h) && h.entity == plate && p::material_of(w, h).material == kGrass && p::material_of(w, h).values.surface == jage::schema::intern("grass"));
    JAGE_CHECK(p::raycast(w, {13, 5, 13}, {0, -1, 0}, 10, h) && h.stable_id == t.records[0].stable_id && p::material_of(w, h).material == kMetal);
    JAGE_CHECK(p::raycast(w, {3, 5, 3}, {0, -1, 0}, 10, h) && p::is_terrain_hit(w, h) && p::material_of(w, h).material == kIce);
    JAGE_CHECK(p::raycast(w, {11, 5, 3}, {0, -1, 0}, 10, h) && p::is_terrain_hit(w, h) && p::material_of(w, h).material == kRubber);
    // the blend at a border between two layers: half each; inside one layer that one alone
    const p::TerrainMaterials border = p::terrain_materials(w, 8.0, 3.0), inside = p::terrain_materials(w, 3.0, 3.0);
    JAGE_CHECK(border.count == 2 && std::fabs(border.weight[0] - 0.5f) < 1e-5f && std::fabs(border.weight[1] - 0.5f) < 1e-5f);
    JAGE_CHECK(inside.count == 1 && inside.material[0] == kIce && inside.weight[0] == 1.0f);
    JAGE_CHECK(p::terrain_materials(w, 100.0, 100.0).count == 0);
    // a move onto each: its ground material, terrain flagged
    p::MoveSettings ms;
    const p::MoveResult on_ice = p::move(w, {3, 0.2f, 3}, {0, -0.3f, 0}, ms), on_rubber = p::move(w, {11, 0.2f, 3}, {0, -0.3f, 0}, ms), on_plate = p::move(w, {30, 1.2f, 3}, {0, -0.3f, 0}, ms);
    JAGE_CHECK(on_ice.grounded && on_ice.ground_terrain && on_ice.ground_material == kIce && p::ground_material(w, on_ice).values.friction == 0.0f);
    JAGE_CHECK(on_rubber.grounded && on_rubber.ground_terrain && on_rubber.ground_material == kRubber);
    JAGE_CHECK(on_plate.grounded && !on_plate.ground_terrain && on_plate.ground_material == kGrass);
    // the motor writes its ground, and a landing counts once with its speed
    const e::Entity who = w.create<Transform, p::CharacterMotor>();
    w.get<Transform>(who)->position = {11, 3, 5};
    p::MotorInput idle;
    idle.gait = p::Gait::Idle;
    for (int i = 0; i < 90; ++i) (void)p::motor_step(w, who, idle, 1.0f / 60);
    const p::CharacterMotor& m = *w.get_read<p::CharacterMotor>(who);
    JAGE_CHECK(m.grounded && m.ground_terrain && m.ground_material.id == kRubber && m.landings == 1 && m.land_speed > 5.0f && m.land_speed < 9.0f);
    // a contact: the log names both sides' materials
    p::set_contact_log(w, 64);
    const e::Entity ball = sphere(w, {11, 2, 11}, 1, kMetal);
    (void)ball;
    steps(w, 60);
    std::uint64_t cursor = 0;
    std::vector<p::ContactRecord> records(64);
    const std::uint32_t n = p::read_contacts(w, cursor, records);
    bool found = false;
    for (std::uint32_t i = 0; i < n; ++i)
        found = found || (records[i].kind == p::ContactEvent::Kind::CollisionEnter && records[i].material_a == kMetal && records[i].material_b == kRubber && records[i].stable_b == t.desc.terrain.stable_id && records[i].chunk_b == 0);
    JAGE_CHECK(found);
    p::release(w);
}

JAGE_TEST(materials, a_body_sliding_from_one_painted_quad_onto_another_slows_by_each_quads_friction) {
    bind_all();
    e::World w;
    Painted t;
    painted(t);
    JAGE_CHECK(commit_painted(w, t));
    const e::Entity b = box(w, {1, 0.5f, 5}, {1, 1, 1}, true, kIce);
    w.get<p::RigidBody>(b)->linear_velocity = {6, 0, 0};
    w.get<p::RigidBody>(b)->linear_damping = 0;
    steps(w, 30);
    // on ice (friction 0 against ice) it keeps its speed
    const float on_ice = w.get_read<p::RigidBody>(b)->linear_velocity.x;
    JAGE_CHECK(w.get_read<Transform>(b)->position.x < 8 && on_ice > 5.9f);
    steps(w, 60);
    // past x 8 on rubber (square root of 0 and 2 is 0 against ice): give the box grip of its own and it stops there
    JAGE_CHECK(w.get_read<Transform>(b)->position.x > 8);
    p::release(w);
    e::World v;
    Painted u;
    painted(u);
    JAGE_CHECK(commit_painted(v, u));
    const e::Entity c = box(v, {1, 0.5f, 5}, {1, 1, 1}, true, kGrass);
    v.get<p::RigidBody>(c)->linear_velocity = {3, 0, 0};
    v.get<p::RigidBody>(c)->linear_damping = 0;
    steps(v, 20);
    const float x_ice = v.get_read<Transform>(c)->position.x, speed_ice = v.get_read<p::RigidBody>(c)->linear_velocity.x;
    JAGE_CHECK(std::fabs(speed_ice - 3) < 0.05f);
    v.get<p::RigidBody>(c)->linear_velocity = {3, 0, 0};
    v.get<Transform>(c)->position = {10, 0.5f, 5};
    steps(v, 20);
    JAGE_CHECK(x_ice > 1.5f && v.get_read<p::RigidBody>(c)->linear_velocity.x < 1.0f);
    p::release(v);
}

namespace {
// A format 3 scene: a floor and a crate with Collider friction 0.8 sliding along it.
bool write_format_3(const std::string& dir, const char* friction, const char* restitution) {
    (void)jage::platform::create_directories(dir + "/objects");
    const std::string scene = R"({"format": "jage-scene", "version": 3, "name": "main", "kind": "scene", "objects": ["aaaaab", "aaaaac"], "next_id": 3})";
    const std::string floor = R"({"id": "aaaaab", "stable": "a0d10000000000ab", "name": "Floor", "components": {"Transform": {"position": [0.0, -0.5, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]}, "Collider": {"$v": 1, "size": [100.0, 1.0, 4.0]}}, "children": []})";
    const std::string crate = std::string(R"({"id": "aaaaac", "stable": "a0d10000000000ac", "name": "Crate", "components": {"Transform": {"position": [0.0, 0.5, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]}, "RigidBody": {"linear_velocity": [6.0, 0.0, 0.0]}, "Collider": {"$v": 1, "friction": )") +
                              friction + R"(, "restitution": )" + restitution + R"(}}, "children": []})";
    return jage::platform::write_text(dir + "/scene.json", scene) && jage::platform::write_text(dir + "/objects/aaaaab.json", floor) && jage::platform::write_text(dir + "/objects/aaaaac.json", crate);
}
std::uint64_t step_document(const std::string& dir) {
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    if (!doc.load(dir, issues)) return 0;
    e::World w;
    p::link_physics_components();
    (void)jage::scene::instantiate(doc, w);
    steps(w, 60);
    const std::uint64_t h = p::state_hash(w);
    p::release(w);
    return h;
}
}  // namespace

JAGE_TEST(materials, a_format_3_document_with_a_collider_of_friction_08_loads_and_steps_to_the_pinned_state_hash_of_before) {
    jage::test::TempDir dir("format3-friction");
    JAGE_CHECK(write_format_3(dir.child("main"), "0.8", "0.0"));
    const std::uint64_t id = p::derived_material_id(0.8f, 0.0f);
    const std::uint64_t h = step_document(dir.child("main"));
    std::printf("format 3 friction 0.8: state hash %016llx\n", static_cast<unsigned long long>(h));
    JAGE_CHECK(h == 0x9e70297d7649c78full);
    JAGE_CHECK(p::material_bound(id) && p::material_values(id).friction == 0.8f);
    JAGE_CHECK(std::find(p::migrated_materials().begin(), p::migrated_materials().end(), id) != p::migrated_materials().end());
    // the derived id is AssetId::sub of the fixed parent and the two values' bits
    char name[48];
    std::uint32_t fb = 0, rb = 0;
    const float f = 0.8f, r = 0.0f;
    std::memcpy(&fb, &f, 4);
    std::memcpy(&rb, &r, 4);
    std::snprintf(name, sizeof name, "friction-%08x-restitution-%08x", fb, rb);
    JAGE_CHECK(jage::assets::AssetId::sub(jage::assets::AssetId{p::kDerivedMaterialParent}, name).value == id);
}

JAGE_TEST(materials, the_project_migration_writes_one_material_per_distinct_pair_and_rewrites_scenes_prefabs_and_overrides) {
    jage::test::TempDir root("material-migration");
    const std::string folder = root.path();
    JAGE_CHECK(jage::platform::write_text(folder + "/project.json", R"({"format": "jage-project", "version": 1, "name": "Migration", "documents": [
        {"name": "main", "kind": "scene", "path": "scenes/main", "boot": true, "persistent": false},
        {"name": "crate", "kind": "prefab", "path": "prefabs/crate", "boot": false, "persistent": false}],
        "settings": {"default_licence": "proprietary"}, "profiles": [{"name": "desktop", "settings": {}}]})"));
    JAGE_CHECK(write_format_3(folder + "/scenes/main", "0.8", "0.25"));
    // the prefab: a crate with friction 0.2, restitution 0.6; an instance overriding only its friction to 0.9
    (void)jage::platform::create_directories(folder + "/prefabs/crate/objects");
    JAGE_CHECK(jage::platform::write_text(folder + "/prefabs/crate/scene.json", R"({"format": "jage-scene", "version": 3, "name": "crate", "kind": "prefab", "objects": ["aaaaab"], "next_id": 2})"));
    JAGE_CHECK(jage::platform::write_text(folder + "/prefabs/crate/objects/aaaaab.json",
        R"({"id": "aaaaab", "stable": "a0d10000000000bb", "name": "Crate", "components": {"Transform": {"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]}, "Collider": {"$v": 1, "friction": 0.2, "restitution": 0.6}}, "children": []})"));
    JAGE_CHECK(jage::platform::write_text(folder + "/scenes/main/objects/aaaaad.json",
        R"({"id": "aaaaad", "stable": "a0d10000000000ad", "name": "Copy", "prefab": {"path": "prefabs/crate", "overrides": {"Collider/friction": 0.9}}, "components": {"Transform": {"position": [5.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]}}, "children": []})"));
    JAGE_CHECK(jage::platform::write_text(folder + "/scenes/main/scene.json", R"({"format": "jage-scene", "version": 3, "name": "main", "kind": "scene", "objects": ["aaaaab", "aaaaac", "aaaaad"], "next_id": 4})"));
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(folder, error));
    JAGE_CHECK(p::project_needs_material_migration(project));
    jage::assets::Manifest manifest;
    p::MaterialMigration dry;
    JAGE_CHECK(p::migrate_project_materials(project, manifest, true, dry, error));
    JAGE_CHECK(dry.materials.size() == 3 && !jage::platform::exists(folder + "/assets/" + dry.materials.front().path));
    p::MaterialMigration m;
    JAGE_CHECK(jage::platform::write_text(folder + "/assets.manifest.json", R"({"format": "jage-assets", "version": 1, "default_licence": "proprietary", "assets": []})"));
    JAGE_CHECK(manifest.load(folder + "/assets.manifest.json"));
    // Bug: a scene whose objects could not be listed was passed over without a word
    jage::platform::detail::set_listing_fault([](std::string_view at) { return at.ends_with("/scenes/main/objects"); });
    const bool cut = p::migrate_project_materials(project, manifest, true, m, error);
    jage::platform::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!cut && error.find("scenes/main/objects to its end") != std::string::npos);
    m = {};
    {
        const jage::test::TempDir world_dir("material-migration-world");
        const std::string at = world_dir.path() + "/project";
        JAGE_CHECK(jage::platform::create_directories(at + "/scenes/land/chunks/0_0/objects") && jage::platform::create_directories(at + "/scenes/land/chunks/0_1/objects"));
        JAGE_CHECK(jage::platform::write_text(at + "/project.json", R"({"format": "jage-project", "version": 1, "name": "Land", "documents": [
            {"name": "land", "kind": "world", "path": "scenes/land", "boot": true, "persistent": false}]})"));
        jage::scene::Project land;
        JAGE_CHECK(land.open(at, error));
        jage::platform::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/scenes/land/chunks"); });
        const bool chunks_cut = p::migrate_project_materials(land, manifest, true, m, error);
        jage::platform::detail::set_listing_fault(nullptr);
        JAGE_CHECK(!chunks_cut && error.find("scenes/land/chunks to its end") != std::string::npos);
        m = {};
    }
    JAGE_CHECK(p::migrate_project_materials(project, manifest, false, m, error));
    // the crate's pair, the prefab's pair and the instance's resolved pair (0.9 against the prefab's 0.6)
    JAGE_CHECK(m.materials.size() == 3 && m.overrides.size() == 1 && m.issues.empty());
    const std::uint64_t crate = p::derived_material_id(0.8f, 0.25f), prefab = p::derived_material_id(0.2f, 0.6f), copy = p::derived_material_id(0.9f, 0.6f);
    for (const std::uint64_t id : {crate, prefab, copy}) {
        const auto it = std::find_if(m.materials.begin(), m.materials.end(), [&](const p::MigratedMaterial& x) { return x.id == id; });
        JAGE_CHECK(it != m.materials.end() && jage::platform::exists(folder + "/assets/" + it->path) && manifest.find(jage::assets::AssetId{id}) != nullptr);
    }
    JAGE_CHECK(jage::platform::exists(folder + "/assets/physics/materials/friction-0.8-restitution-0.25.physicsmaterial.json"));
    std::vector<std::string> problems;
    JAGE_CHECK(p::bind_project_materials(project, problems) == 3 && problems.empty());
    JAGE_CHECK(!p::project_needs_material_migration(project));
    // the saved documents name the materials at the current format
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::platform::read_file(folder + "/scenes/main/objects/aaaaad.json", bytes));
    const std::string copy_text(bytes.begin(), bytes.end());
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(copy));
    JAGE_CHECK(copy_text.find("Collider/material") != std::string::npos && copy_text.find(hex) != std::string::npos && copy_text.find("friction") == std::string::npos);
    JAGE_CHECK(jage::platform::read_file(folder + "/scenes/main/scene.json", bytes));
    JAGE_CHECK(std::string(bytes.begin(), bytes.end()).find("\"version\": " + std::to_string(jage::scene::kSceneFormatVersion)) != std::string::npos);
    // a scene with an object that does not load stays as it is: its save would delete that object's file
    JAGE_CHECK(write_format_3(folder + "/scenes/main", "0.7", "0.25"));
    const std::string kept = folder + "/scenes/main/objects/aaaaae.json";
    JAGE_CHECK(jage::platform::write_text(kept, R"({"name": "no id", "components": {}, "children": []})"));
    p::MaterialMigration partial;
    JAGE_CHECK(p::migrate_project_materials(project, manifest, false, partial, error) && partial.issues.size() == 1 && partial.issues[0].find("entity without id") != std::string::npos);
    JAGE_CHECK(jage::platform::exists(kept) && jage::platform::read_file(folder + "/scenes/main/scene.json", bytes) &&
               std::string(bytes.begin(), bytes.end()).find("\"version\": 3") != std::string::npos);
}

// The migration writes every object, also where the scene is of today's format and its colliders alone are older.
JAGE_TEST(materials, the_project_migration_writes_an_older_collider_in_a_scene_of_todays_format) {
    const jage::test::TempDir root("material-migration-current");
    const std::string folder = root.path(), scene = folder + "/scenes/main";
    JAGE_CHECK(jage::platform::write_text(folder + "/project.json", R"({"format": "jage-project", "version": 1, "name": "Migration", "documents": [
        {"name": "main", "kind": "scene", "path": "scenes/main", "boot": true, "persistent": false}]})"));
    JAGE_CHECK(jage::platform::write_text(folder + "/assets.manifest.json", R"({"format": "jage-assets", "version": 1, "default_licence": "proprietary", "assets": []})"));
    JAGE_CHECK(write_format_3(scene, "0.8", "0.25"));
    JAGE_CHECK(jage::platform::write_text(scene + "/scene.json", R"({"format": "jage-scene", "version": )" + std::to_string(jage::scene::kSceneFormatVersion) + R"(, "name": "main", "kind": "scene", "singletons": {}, "objects": ["aaaaab", "aaaaac"], "next_id": 3})"));
    jage::scene::Project project;
    jage::assets::Manifest manifest;
    p::MaterialMigration m;
    std::string error, text;
    JAGE_CHECK(project.open(folder, error) && manifest.load(folder + "/assets.manifest.json") && p::migrate_project_materials(project, manifest, false, m, error) && m.materials.size() == 1);
    for (const char* object : {"/objects/aaaaab.json", "/objects/aaaaac.json"})
        JAGE_CHECK(jage::platform::read_text(scene + object, text) && text.find("\"$v\": 2") != std::string::npos && text.find("\"$v\": 1") == std::string::npos && text.find("friction") == std::string::npos);
    JAGE_CHECK(!p::project_needs_material_migration(project));
}

// Bug: with an object once deleted in a prefab, the pair of an object that comes from a prefab nested in it was not found.
JAGE_TEST(materials, the_migration_finds_the_pair_of_an_object_in_a_nested_prefab_after_a_delete_in_the_outer_one) {
    jage::test::TempDir root("material-nested");
    const std::string folder = root.path();
    const auto document = [&](const std::string& at, const std::string& kind, const std::string& next, const std::string& object) {
        JAGE_CHECK(jage::platform::create_directories(folder + "/" + at + "/objects") &&
                   jage::platform::write_text(folder + "/" + at + "/scene.json", R"({"format": "jage-scene", "version": 3, "name": "x", "kind": ")" + kind + R"(", "objects": ["aaaaab"], "next_id": )" + next + "}") &&
                   jage::platform::write_text(folder + "/" + at + "/objects/aaaaab.json", R"({"id": "aaaaab", "stable": "a0d10000000000)" + next + R"(b", "name": "E", )" + object + "}"));
    };
    JAGE_CHECK(jage::platform::write_text(folder + "/project.json", R"({"format": "jage-project", "version": 1, "name": "Nested", "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": true}, {"name": "shelf", "kind": "prefab", "path": "prefabs/shelf"}, {"name": "stack", "kind": "prefab", "path": "prefabs/stack"}]})") &&
               jage::platform::write_text(folder + "/assets.manifest.json", R"({"format": "jage-asset-manifest", "version": 1, "default_licence": "proprietary", "assets": []})"));
    document("prefabs/shelf", "prefab", "3", R"("components": {}, "children": [{"id": "aaaaac", "stable": "a0d10000000000cc", "name": "Crate", "components": {"Collider": {"$v": 1, "friction": 0.2, "restitution": 0.6}}, "children": []}])");
    document("prefabs/stack", "prefab", "9", R"("prefab": {"path": "prefabs/shelf", "overrides": {}}, "components": {}, "children": [])");
    document("scenes/main", "scene", "2", R"("prefab": {"path": "prefabs/stack", "overrides": {"aaaaac/Collider/friction": 0.9}}, "components": {}, "children": [])");
    jage::scene::Project project;
    std::string error, text;
    JAGE_CHECK(project.open(folder, error));
    jage::assets::Manifest manifest;
    p::MaterialMigration m;
    JAGE_CHECK(manifest.load(folder + "/assets.manifest.json") && p::migrate_project_materials(project, manifest, false, m, error));
    for (const std::string& issue : m.issues) std::printf("    %s\n", issue.c_str());
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(p::derived_material_id(0.9f, 0.6f)));
    JAGE_CHECK(m.issues.empty() && m.overrides.size() == 1 && jage::platform::read_text(folder + "/scenes/main/objects/aaaaab.json", text) && text.find(hex) != std::string::npos);
}

JAGE_TEST(materials, a_crate_on_a_static_block_and_on_terrain_is_in_the_contact_log_with_both_materials_while_take_events_is_unchanged) {
    bind_all();
    e::World w;
    Painted t;
    painted(t);
    JAGE_CHECK(commit_painted(w, t));
    p::set_contact_log(w, 256);
    const e::Entity on_record = box(w, {13, 3, 13}, {1, 1, 1}, true, kGrass), on_terrain = box(w, {3, 1, 3}, {1, 1, 1}, true, kGrass);
    steps(w, 90);
    std::vector<p::ContactEvent> events = p::take_events(w);
    // block contacts raise no event, as before
    JAGE_CHECK(events.empty());
    std::uint64_t cursor = 0;
    std::vector<p::ContactRecord> records(256);
    const std::uint32_t n = p::read_contacts(w, cursor, records);
    bool record = false, terrain = false;
    for (std::uint32_t i = 0; i < n; ++i) {
        const p::ContactRecord& r = records[i];
        if (r.kind != p::ContactEvent::Kind::CollisionEnter) continue;
        record = record || (r.a == on_record && r.stable_b == t.records[0].stable_id && r.material_a == kGrass && r.material_b == kMetal && !r.b.valid());
        terrain = terrain || (r.a == on_terrain && r.stable_b == t.desc.terrain.stable_id && r.material_a == kGrass && r.material_b == kIce && r.normal.y < -0.9f);
    }
    JAGE_CHECK(record && terrain);
    // entity pairs: the event and the record agree
    const e::Entity a = box(w, {20, 0.5f, 20}, {1, 1, 1}, false, kGrass), b = box(w, {20, 3, 20}, {1, 1, 1}, true, kGrass);
    steps(w, 60);
    events = p::take_events(w);
    JAGE_CHECK(events.size() == 1 && events[0].kind == p::ContactEvent::Kind::CollisionEnter && events[0].a == std::min(a, b, [](e::Entity x, e::Entity y) { return x.id() < y.id(); }));
    const std::uint32_t more = p::read_contacts(w, cursor, records);
    bool pair = false;
    for (std::uint32_t i = 0; i < more; ++i) pair = pair || (records[i].a == events[0].a && records[i].b == events[0].b && records[i].speed == events[0].speed);
    JAGE_CHECK(pair);
    p::release(w);
}

JAGE_TEST(materials, two_readers_of_the_log_each_see_every_record_and_one_behind_the_ring_counts_what_it_missed) {
    bind_all();
    e::World w;
    p::set_contact_log(w, 8);
    (void)box(w, {0, -0.5f, 0}, {40, 1, 40}, false, kMetal);
    for (int i = 0; i < 6; ++i) (void)sphere(w, {static_cast<float>(i) * 3 - 8, 1 + static_cast<float>(i) * 0.5f, 0}, 1, kRubber);
    std::uint64_t first = 0, second = 0;
    std::vector<p::ContactRecord> a(16), b(16);
    std::vector<std::uint64_t> seen_a, seen_b;
    for (int i = 0; i < 60; ++i) {
        p::step(w, 1.0f / 60);
        const std::uint32_t n = p::read_contacts(w, first, a);
        for (std::uint32_t k = 0; k < n; ++k) seen_a.push_back(a[k].step * 64 + static_cast<std::uint64_t>(a[k].a.id() & 63));
        if (i % 2 == 0) continue;
        const std::uint32_t m = p::read_contacts(w, second, b);
        for (std::uint32_t k = 0; k < m; ++k) seen_b.push_back(b[k].step * 64 + static_cast<std::uint64_t>(b[k].a.id() & 63));
    }
    const std::uint32_t last = p::read_contacts(w, second, b);
    for (std::uint32_t k = 0; k < last; ++k) seen_b.push_back(b[k].step * 64 + static_cast<std::uint64_t>(b[k].a.id() & 63));
    JAGE_CHECK(!seen_a.empty() && seen_a == seen_b);
    // a reader that never came: what is left of the ring and the count before it
    std::uint64_t late = 0;
    std::uint32_t missed = 0;
    std::vector<p::ContactRecord> c(16);
    const std::uint32_t left = p::read_contacts(w, late, c, &missed);
    JAGE_CHECK(left == std::min<std::size_t>(8, seen_a.size()) && missed == seen_a.size() - left);
    p::release(w);
}

// Bug: a body already on terrain when the log came on (or a snapshot was restored) never slid in active_contacts.
JAGE_TEST(materials, a_contact_that_stood_before_the_log_is_active_and_logs_its_exit) {
    bind_all();
    e::World w;
    Painted t;
    painted(t);
    JAGE_CHECK(commit_painted(w, t));
    const e::Entity crate = box(w, {5, 0.5f, 3}, {1, 1, 1}, true, kMetal);
    w.get<p::RigidBody>(crate)->allow_sleep = false;
    JAGE_CHECK(!p::contact_log_chosen(w));
    steps(w, 30);
    p::set_contact_log(w, 64);
    JAGE_CHECK(p::contact_log_chosen(w));
    w.get<p::RigidBody>(crate)->linear_velocity = {1.5f, 0, 0};
    steps(w, 3);
    std::vector<p::ActiveContact> out(8);
    const std::uint32_t n = p::active_contacts(w, 0.2f, out);
    JAGE_CHECK(n >= 1 && out[0].a == crate && out[0].stable_b == t.desc.terrain.stable_id);
    std::uint64_t cursor = 0;
    std::vector<p::ContactRecord> records(64);
    JAGE_CHECK(p::read_contacts(w, cursor, records) == 0);  // it entered before the log
    w.get<p::RigidBody>(crate)->linear_velocity = {0, 8, 0};
    steps(w, 10);
    const std::uint32_t left = p::read_contacts(w, cursor, records);
    JAGE_CHECK(left == 1 && records[0].kind == p::ContactEvent::Kind::CollisionExit && records[0].a == crate);
    p::release(w);
}

JAGE_TEST(materials, an_unbound_material_is_the_default_again) {
    constexpr std::uint64_t kGone = 0x5e1ea5e000310811ull;
    p::bind_material(kGone, values(2.0f, 0));
    JAGE_CHECK(p::material_bound(kGone) && p::material_values(kGone).friction == 2.0f);
    p::unbind_material(kGone);
    JAGE_CHECK(!p::material_bound(kGone) && p::material_values(kGone).friction == 0.5f);
}

JAGE_TEST(materials, active_contacts_report_a_sliding_pairs_tangential_speed) {
    bind_all();
    e::World w;
    p::set_contact_log(w, 64);
    const e::Entity floor = box(w, {0, -0.5f, 0}, {100, 1, 4}, false, kIce);
    const e::Entity b = box(w, {0, 0.5f, 0}, {1, 1, 1}, true, kIce);
    w.get<p::RigidBody>(b)->linear_damping = 0;
    steps(w, 10);
    w.get<p::RigidBody>(b)->linear_velocity = {4, 0, 0};
    steps(w, 5);
    std::vector<p::ActiveContact> out(8);
    const std::uint32_t n = p::active_contacts(w, 1.0f, out);
    JAGE_CHECK(n == 1 && out[0].a == floor && out[0].b == b && std::fabs(out[0].tangential_speed - 4) < 0.1f && std::fabs(out[0].normal_speed) < 0.1f && out[0].material_a == kIce && out[0].material_b == kIce);
    JAGE_CHECK(p::active_contacts(w, 10.0f, out) == 0);
    p::set_contact_log(w, 0);
    JAGE_CHECK(p::active_contacts(w, 0.0f, out) == 0);
    p::release(w);
}
