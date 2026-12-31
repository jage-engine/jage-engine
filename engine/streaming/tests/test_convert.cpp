#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/geo/geo.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/package.hpp"
#include "jage/test/test.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

struct ConvertLink {
    jage::schema::EntityRef target{};
};
JAGE_STRUCT(ConvertLink, 1) { JAGE_FIELD(target); }
struct ConvertHolder {
    ConvertLink link{};
};
JAGE_COMPONENT(ConvertHolder, 1) { JAGE_FIELD(link); }

namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

jage::test::TempDir fresh(const char* tag) { return jage::test::TempDir(std::string("convert-") + tag, false); }

sc::WorldSpec spec_of(sc::WorldLayout layout) {
    jage::physics::link_physics_components();
    sc::WorldSpec s;
    s.layout = layout;
    s.name = layout == sc::WorldLayout::World ? "world" : "src";
    s.count_x = s.count_z = 4;
    s.cell = 64;
    s.entities = sc::Distribution{3, 20, 40, 40, 160};
    s.colliders = sc::Distribution{1, 5, 10, 10, 40};
    s.far_reaching = 1;
    s.outliers = 1;
    s.terrain = 9;
    s.paint = 3;
    s.holes = 1;
    return s;
}

st::ConvertOptions options(std::vector<std::string> scenes, const char* world = "out") {
    st::ConvertOptions o;
    o.scenes = std::move(scenes);
    o.world = world;
    o.cell = 64;
    o.grid_set = true;
    o.count_x = o.count_z = 4;
    o.grid_heights_set = true;
    o.quantum = 1.0 / 1024.0;
    o.verify = true;
    return o;
}

bool convert(const std::string& folder, const st::ConvertOptions& o, st::ConvertResult& r) {
    sc::Project project;
    std::string error;
    const bool ok = project.open(folder, error) && st::convert_to_world(project, o, r, error);
    if (!ok) std::printf("convert: %s\n", error.c_str());
    return ok;
}

std::vector<std::uint8_t> file(const std::string& path) { std::vector<std::uint8_t> b; (void)p::read_file(path, b); return b; }

j::Value follow(const std::string& target) { return j::Value(j::Object{{"target", j::Value(target)}}); }
j::Value at(double x, double z) { return j::Value(j::Object{{"position", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(z)})}}); }

// a project with registered, empty scenes
bool project_with(const std::string& folder, const std::vector<std::string>& scenes, sc::Project& project) {
    std::string error;
    if (!sc::Project::create(folder, "convert", error) || !project.open(folder, error)) return false;
    for (const std::string& n : scenes) (void)project.add_document(n, "scene");
    return project.save(error);
}

std::string ref_of(const sc::Document& d, const char* name, const char* component = "FollowCamera") {
    const sc::Entity* e = d.find_name(name);
    if (e == nullptr || !e->components.contains(component)) return {};
    const j::Value* t = e->components.at(component).find("target");
    return t != nullptr && t->type() == j::Type::String ? t->as_string() : std::string();
}

std::string unit_of(const st::ConvertResult& r, const char* name) {
    const auto m = std::find_if(r.moves.begin(), r.moves.end(), [&](const st::ConvertMove& x) { return x.name == name; });
    return m == r.moves.end() ? std::string("?") : m->unit;
}

}  // namespace

// one scene into 16 chunks: every root in the cell of its position, the outlier in the nearest cell, the same content instantiated,
// and each tile's heights, paint and holes equal to the world the generator writes as chunks
JAGE_TEST(convert, a_scene_splits_by_position_into_chunks_with_its_terrain_cut_on_shared_samples) {
    const jage::test::TempDir flat_dir = fresh("flat"), chunks_dir = fresh("chunks");
    const std::string& flat = flat_dir.path();
    const std::string& chunks = chunks_dir.path();
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(flat, spec_of(sc::WorldLayout::Scene), report, error));
    JAGE_CHECK(sc::generate_synthetic_world(chunks, spec_of(sc::WorldLayout::World), report, error));
    st::ConvertResult r;
    JAGE_CHECK(convert(flat, options({"src"}), r));
    for (const st::BuildIssue& i : r.index.issues) std::printf("  %s\n", i.text().c_str());
    JAGE_CHECK(r.index.errors() == 0 && r.units == 16 && r.tiles == 16 && r.tiles_kept == 0 && r.entities == 161 && r.roots == r.moves.size());
    JAGE_CHECK(r.outliers == 1 && r.always_loaded == 0 && r.index.outliers == 1 && r.index.far_reaching == 1);
    JAGE_CHECK(r.verified && r.source_hash == r.world_hash && r.source_entities == 161 && r.world_entities == 161);
    JAGE_CHECK(r.index.terrain.borders_compared == 24 && r.index.terrain.borders_equal == 24 && r.index.terrain.corners_equal == 9 && r.index.terrain.holes == 1);
    std::size_t tiles_equal = 0;
    for (std::uint32_t z = 0; z < 4; ++z)
        for (std::uint32_t x = 0; x < 4; ++x) {
            char key[16];
            std::snprintf(key, sizeof key, "%03u_%03u", x, z);
            const std::string a = flat + "/scenes/out/chunks/" + key + "/", b = chunks + "/scenes/world/chunks/" + key + "/";
            const std::vector<std::uint8_t> ha = file(a + "terrain.heights"), hb = file(b + "terrain.heights");
            const bool heights = ha.size() == hb.size() && ha.size() > 64 && std::equal(ha.begin() + 64, ha.end(), hb.begin() + 64);
            if (heights && file(a + "terrain.paint") == file(b + "terrain.paint") && file(a + "terrain.holes") == file(b + "terrain.holes")) ++tiles_equal;
        }
    JAGE_CHECK(tiles_equal == 16);
    const auto outlier = std::find_if(r.moves.begin(), r.moves.end(), [](const st::ConvertMove& m) { return m.placement == st::Placement::Outlier; });
    JAGE_CHECK(outlier != r.moves.end() && outlier->x < 0 && !outlier->unit.empty());
    (void)p::remove_directory(flat);
    (void)p::remove_directory(chunks);
}

// the same files with one writer and with four, and from a second run of the generator
JAGE_TEST(convert, the_world_is_the_same_bytes_on_one_and_four_writers) {
    const jage::test::TempDir a_dir = fresh("bytes-a"), b_dir = fresh("bytes-b");
    const std::string& a = a_dir.path();
    const std::string& b = b_dir.path();
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(a, spec_of(sc::WorldLayout::Scene), report, error) && sc::generate_synthetic_world(b, spec_of(sc::WorldLayout::Scene), report, error));
    st::ConvertOptions o = options({"src"});
    st::ConvertResult ra, rb;
    o.workers = 1;
    JAGE_CHECK(convert(a, o, ra));
    o.workers = 4;
    JAGE_CHECK(convert(b, o, rb));
    JAGE_CHECK(sc::directory_digest(a + "/scenes/out") == sc::directory_digest(b + "/scenes/out"));
    JAGE_CHECK(ra.index.bytes == rb.index.bytes && ra.world_hash == rb.world_hash);
    (void)p::remove_directory(a);
    (void)p::remove_directory(b);
}

// a reference from one cell into another moves its target into the always-loaded set by stable id; one inside a cell stays local;
// a root without a position is kept in that set
JAGE_TEST(convert, references_across_cells_resolve_through_the_always_loaded_set) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_dir = fresh("refs");
    const std::string& folder = folder_dir.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(folder, "refs", error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    (void)project.add_document("level", "scene");
    JAGE_CHECK(project.save(error));
    sc::Document doc;
    sc::Entity& a = doc.create("a", {});
    a.components["Transform"] = at(10, 10);
    sc::Entity& b = doc.create("b", {});
    b.components["Transform"] = at(100, 10);
    sc::Entity& c = doc.create("c", {});
    c.components["Transform"] = at(110, 20);
    const sc::LocalId aid = a.id, bid = b.id, cid = c.id;
    const std::uint64_t bstable = b.stable;
    doc.find(aid)->components["FollowCamera"] = follow(bid.str());
    doc.find(cid)->components["FollowCamera"] = follow(bid.str());
    sc::Entity& none = doc.create("manager", {});
    (void)none;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.save(scene_dir(project, "level"), issues));
    st::ConvertOptions o;
    o.scenes = {"lev*"};
    o.world = "out";
    o.cell = 64;
    o.verify = true;
    st::ConvertResult r;
    JAGE_CHECK(convert(folder, o, r));
    for (const st::BuildIssue& i : r.index.issues) std::printf("  %s\n", i.text().c_str());
    JAGE_CHECK(r.index.errors() == 0 && r.grid.count_x == 2 && r.grid.count_z == 1 && r.always_loaded == 2 && r.referenced == 1 && r.unplaced == 0);
    JAGE_CHECK(r.source_hash == r.world_hash);
    sc::Document world, cell0, cell1;
    JAGE_CHECK(project.open(folder, error));
    JAGE_CHECK(world.load(scene_dir(project, "out"), issues) && cell0.load(scene_dir(project, "out/000_000"), issues) && cell1.load(scene_dir(project, "out/001_000"), issues));
    JAGE_CHECK(world.find_name("b") != nullptr && world.find_name("manager") != nullptr && cell0.find_name("a") != nullptr && cell1.find_name("c") != nullptr);
    const auto target = [](const sc::Document& d, const char* name) { const sc::Entity* e = d.find_name(name); return e == nullptr ? std::string() : e->components.at("FollowCamera").find("target")->as_string(); };
    JAGE_CHECK(target(cell0, "a") == sc::stable_ref_text(bstable) && target(cell1, "c") == sc::stable_ref_text(bstable));
    const auto moved = std::find_if(r.moves.begin(), r.moves.end(), [](const st::ConvertMove& m) { return m.name == "b"; });
    JAGE_CHECK(moved != r.moves.end() && moved->unit.empty() && moved->placement == st::Placement::Referenced);
    (void)p::remove_directory(folder);
}

// per-cell scenes merge into one world, their vegetation scenes into a layer, each cell's tile kept with its own head; a border
// sample two scenes disagree on refuses the conversion naming both
JAGE_TEST(convert, per_cell_scenes_merge_into_a_world_with_a_layer_and_their_tiles) {
    const jage::test::TempDir folder_dir = fresh("cells");
    const std::string& folder = folder_dir.path();
    sc::WorldSpec s = spec_of(sc::WorldLayout::Cells);
    s.count_x = s.count_z = 3;
    s.far_reaching = 0;
    s.outliers = 0;
    s.vegetation = 2;
    s.entities = sc::Distribution{3, 20, 20, 20, 60};
    s.colliders = sc::Distribution{1, 3, 3, 3, 14};
    sc::WorldReport report;
    std::string error;
    const bool made = sc::generate_synthetic_world(folder, s, report, error);
    if (!made) std::printf("generate: %s\n", error.c_str());
    JAGE_CHECK(made);
    st::ConvertOptions o = options({"src-0*", "src-root"});
    o.count_x = o.count_z = 3;
    o.layer_scenes = {{"vegetation", "src-vegetation-*"}};
    st::ConvertResult r;
    JAGE_CHECK(convert(folder, o, r));
    JAGE_CHECK(r.sources.size() == 19 && r.layers.size() == 2 && r.units == 18 && r.tiles == 9 && r.tiles_kept == 9 && r.index.layer_units == 9 && r.index.errors() == 0);
    JAGE_CHECK(r.source_hash == r.world_hash && r.entities == 61 + 18);
    // a border sample of one cell scene changed: the two scenes disagree there
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    const std::string path = scene_dir(project, "src-001_000") + "/terrain.heights";
    std::vector<std::uint8_t> bytes = file(path);
    float h = 0;
    std::memcpy(&h, bytes.data() + 64, sizeof h);
    h += 1.0f;
    std::memcpy(bytes.data() + 64, &h, sizeof h);
    JAGE_CHECK(p::write_file(path, bytes));
    o.world = "again";
    st::ConvertResult refused;
    JAGE_CHECK(!st::convert_to_world(project, o, refused, error) && error.find("src-000_000 and src-001_000") != std::string::npos);
    JAGE_CHECK(!p::exists(scene_dir(project, "again")) && !p::exists(scene_dir(project, "again") + ".converting"));
    // refused over an existing world with --replace: that world stays byte for byte
    const std::vector<std::uint8_t> kept = file(scene_dir(project, "out") + "/scene.json"), tile = file(scene_dir(project, "out/001_000") + "/terrain.heights");
    o.world = "out";
    o.replace = true;
    JAGE_CHECK(!st::convert_to_world(project, o, refused, error));
    JAGE_CHECK(file(scene_dir(project, "out") + "/scene.json") == kept && file(scene_dir(project, "out/001_000") + "/terrain.heights") == tile && !kept.empty());
    JAGE_CHECK(!p::exists(scene_dir(project, "out") + ".converting"));
    (void)p::remove_directory(folder);
}

// the half-open cell at a border, the nearest cell outside the grid, a null position read as 0, a reference chain closed
JAGE_TEST(convert, roots_go_to_the_cell_of_their_position_and_reference_chains_close) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_dir = fresh("own");
    const std::string& folder = folder_dir.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(folder, "own", error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    (void)project.add_document("level", "scene");
    JAGE_CHECK(project.save(error));
    sc::Document doc;
    const auto root = [&](const char* name, double x, double z) { sc::Entity& e = doc.create(name, {}); e.components["Transform"] = at(x, z); return e.id; };
    (void)root("edge", 64, 10);
    (void)root("below", 63.999, 63.999);
    (void)root("east", 500, 10);
    (void)root("west", -10, 10);
    const sc::LocalId d = root("d", 10, 10), e = root("e", 100, 10), f = root("f", 150, 10);
    doc.find(d)->components["FollowCamera"] = follow(e.str());
    doc.find(e)->components["FollowCamera"] = follow(f.str());
    sc::Entity& lost = doc.create("lost", {});
    lost.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(), j::Value(0.0), j::Value(0.0)})}});
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.save(scene_dir(project, "level"), issues));
    st::ConvertOptions o;
    o.scenes = {"level"};
    o.world = "out";
    o.cell = 64;
    o.grid_set = true;
    o.count_x = 3;
    o.count_z = 1;
    o.verify = true;
    st::ConvertResult r;
    JAGE_CHECK(convert(folder, o, r));
    JAGE_CHECK(r.index.errors() == 0 && r.source_hash == r.world_hash && r.outliers == 2 && r.unplaced == 0 && r.referenced == 2);
    // a scene reads a null position as 0 and says so: the conversion reports it and places the root there
    JAGE_CHECK(std::any_of(r.warnings.begin(), r.warnings.end(), [](const std::string& w) { return w.find("lost") != std::string::npos; }));
    // the new world holds the number, the scene its text
    JAGE_CHECK(project.open(folder, error));
    sc::Document kept, cell;
    std::vector<sc::Issue> kept_issues, cell_issues;
    JAGE_CHECK(kept.load(scene_dir(project, "level"), kept_issues) && cell.load(scene_dir(project, "out/000_000"), cell_issues));
    const auto null_at = [](const sc::Document& d) { const sc::Entity* found = d.find_name("lost"); return found != nullptr && found->components.at("Transform").find("position")->as_array()[0].is_null(); };
    JAGE_CHECK(!kept_issues.empty() && null_at(kept) && cell_issues.empty() && cell.find_name("lost") != nullptr && !null_at(cell));
    const auto unit = [&](const char* name) { const auto m = std::find_if(r.moves.begin(), r.moves.end(), [&](const st::ConvertMove& x) { return x.name == name; }); return m == r.moves.end() ? std::string("?") : m->unit; };
    JAGE_CHECK(unit("edge") == "001_000" && unit("below") == "000_000" && unit("east") == "002_000" && unit("west") == "000_000");
    JAGE_CHECK(unit("d") == "000_000" && unit("e").empty() && unit("f").empty() && unit("lost") == "000_000");
    for (const st::ConvertMove& m : r.moves) {
        if (m.placement != st::Placement::Position) continue;
        const int cx = static_cast<int>(std::floor(m.x / 64.0));
        char key[16];
        std::snprintf(key, sizeof key, "%03d_000", cx);
        JAGE_CHECK(m.unit == key);
    }
    (void)p::remove_directory(folder);
}

// Bug: an array as long as the highest id: a scene of two objects with one large id took 800 MB
JAGE_TEST(convert, a_scene_with_a_large_id_takes_memory_for_its_objects_alone) {
    const jage::test::TempDir folder = fresh("large-id");
    std::string error;
    JAGE_CHECK(sc::Project::create(folder.path(), "large", error));
    sc::Project project;
    JAGE_CHECK(project.open(folder.path(), error) && project.add_document("level", "scene") && project.save(error));
    sc::Document doc;
    const sc::LocalId far{200'000'000};
    doc.create("far", {}, far).components["Transform"] = at(100, 10);
    sc::Entity& near = doc.create("near", {}, sc::LocalId{1});
    near.components["Transform"] = at(110, 10);
    near.components["FollowCamera"] = follow(far.str());
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.save(scene_dir(project, "level"), issues));
    st::ConvertOptions o;
    o.scenes = {"level"};
    o.world = "out";
    o.cell = 64;
    const std::uint64_t before = p::peak_resident_bytes();
    st::ConvertResult r;
    JAGE_CHECK(convert(folder.path(), o, r) && r.index.errors() == 0 && r.moves.size() == 2);
    const std::uint64_t grown = p::peak_resident_bytes() - before;
    std::printf("    %.1f MB\n", static_cast<double>(grown) / 1e6);
    JAGE_CHECK(grown < 400'000'000);
}

// a scene named twice, a pattern that names nothing and an existing world without replace are refused
JAGE_TEST(convert, bad_sources_and_an_existing_world_are_refused) {
    const jage::test::TempDir folder_dir = fresh("refuse");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    std::string error;
    sc::WorldSpec s = spec_of(sc::WorldLayout::Scene);
    s.terrain = 0;
    s.paint = 0;
    s.holes = 0;
    JAGE_CHECK(sc::generate_synthetic_world(folder, s, report, error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    st::ConvertResult r;
    JAGE_CHECK(!st::convert_to_world(project, options({"src", "s*"}), r, error) && error.find("named twice") != std::string::npos);
    JAGE_CHECK(!st::convert_to_world(project, options({"nothing*"}), r, error) && error.find("matches") != std::string::npos);
    // a save a kill cut short is taken back by the editor first: its scenes are half old, half new
    const std::string kept = p::join(folder, "cache/recovery/kept"), step = p::join(kept, "open/1-1");
    JAGE_CHECK(p::create_directories(p::join(kept, "open")) && p::create_directories(p::join(kept, "1-1")) && p::write_text(step, "x"));
    JAGE_CHECK(p::write_text(p::join(kept, "1-1/journal.json"), "{\"state\": \"applying\"}"));
    JAGE_CHECK(!st::convert_to_world(project, options({"src"}), r, error) && error.find("not finished") != std::string::npos && p::remove_file(step));
    JAGE_CHECK(st::convert_to_world(project, options({"src"}), r, error));
    JAGE_CHECK(!st::convert_to_world(project, options({"src"}), r, error) && error.find("--replace") != std::string::npos);
    st::ConvertOptions again = options({"src"});
    again.replace = true;
    JAGE_CHECK(st::convert_to_world(project, again, r, error) && r.source_hash == r.world_hash);
    (void)p::remove_directory(folder);
}

// a crash after any step of the swap, or a step that fails, leaves one whole world, the old or the new; the recovery removes the rest
JAGE_TEST(convert, a_crash_or_a_failure_at_every_step_of_the_swap_leaves_one_whole_world) {
    const jage::test::TempDir folder_dir = fresh("swap");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    std::string error;
    sc::WorldSpec s = spec_of(sc::WorldLayout::Scene);
    s.terrain = s.paint = s.holes = 0;
    JAGE_CHECK(sc::generate_synthetic_world(folder, s, report, error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    st::ConvertOptions old_o = options({"src"}), new_o = options({"src"});
    old_o.verify = new_o.verify = false;
    old_o.replace = new_o.replace = true;
    new_o.key = "c{x:03}_{z:03}";
    const auto digest = [&] { return sc::directory_digest(scene_dir(project, "out")); };
    st::ConvertResult r;
    JAGE_CHECK(st::convert_to_world(project, new_o, r, error));
    const jage::core::Sha256 new_digest = digest();
    JAGE_CHECK(st::convert_to_world(project, old_o, r, error));
    const jage::core::Sha256 old_digest = digest();
    JAGE_CHECK(!(old_digest == new_digest));
    using S = st::ConvertStep;
    using F = st::ConvertFault;
    struct Case { S step; F fault; bool new_world; };
    const Case cases[] = {{S::Written, F::Crash, false},    {S::Staged, F::Crash, false},    {S::OldMoved, F::Crash, false},  {S::OldMoved, F::Fail, false},
                          {S::NewMoved, F::Crash, true},    {S::NewMoved, F::Fail, false},   {S::Registered, F::Crash, true}, {S::Registered, F::Fail, true},
                          {S::OldRemoved, F::Crash, true},  {S::OldRemoved, F::Fail, true}};
    for (const Case& c : cases) {
        st::ConvertOptions o = new_o;
        o.fault = [c](S step) { return step == c.step ? c.fault : F::None; };
        st::ConvertResult fr;
        const bool done = st::convert_to_world(project, o, fr, error);
        JAGE_CHECK(done == (c.step == S::OldRemoved && c.fault == F::Fail));
        sc::Project reopened;
        JAGE_CHECK(reopened.open(folder, error));
        std::vector<std::string> notes;
        JAGE_CHECK(st::recover_world_swap(reopened, "out", notes, error));
        const std::string dir = scene_dir(reopened, "out");
        const bool is_new = digest() == new_digest, is_old = digest() == old_digest;
        if (is_new != c.new_world || is_old == c.new_world) std::printf("  step %d fault %d: new %d old %d\n", static_cast<int>(c.step), static_cast<int>(c.fault), is_new, is_old);
        JAGE_CHECK(c.new_world ? is_new : is_old);
        JAGE_CHECK(!p::exists(dir + ".converting") && !p::exists(dir + ".replaced") && reopened.document("out") != nullptr);
        if (c.new_world) JAGE_CHECK(st::convert_to_world(reopened, old_o, r, error) && digest() == old_digest);
        JAGE_CHECK(project.open(folder, error));
    }
    // killed while removing the world it replaced: what is left of that beside the new one goes
    {
        st::ConvertOptions o = new_o;
        o.fault = [](S step) { return step == S::Registered ? F::Crash : F::None; };
        JAGE_CHECK(!st::convert_to_world(project, o, r, error));
        const std::string replaced = scene_dir(project, "out") + ".replaced";
        std::vector<p::FileInfo> list;
        JAGE_CHECK(p::list_directory(replaced + "/chunks", list) && !list.empty() && p::remove_directory(replaced + "/chunks/" + list.front().name));
        std::vector<std::string> notes;
        JAGE_CHECK(st::recover_world_swap(project, "out", notes, error) && digest() == new_digest && !p::exists(replaced) && notes.size() == 1);
    }
    // a new world killed between its move into place and project.json is registered by the recovery and validates
    {
        st::ConvertOptions o = old_o;
        o.world = "fresh";
        o.fault = [](S step) { return step == S::NewMoved ? F::Crash : F::None; };
        JAGE_CHECK(!st::convert_to_world(project, o, r, error));
        sc::Project reopened;
        JAGE_CHECK(reopened.open(folder, error) && reopened.document("fresh") == nullptr);
        std::vector<std::string> notes;
        JAGE_CHECK(st::recover_world_swap(reopened, "fresh", notes, error) && reopened.document("fresh") != nullptr);
        sc::Project again;
        st::BuildResult index;
        JAGE_CHECK(again.open(folder, error) && again.document("fresh") != nullptr && st::build_world_index(again, "fresh", st::BuildOptions{}, index, error) && index.errors() == 0);
    }
    // while a conversion holds the world's lock a second is refused, and the recovery leaves its staging alone
    {
        JAGE_CHECK(project.open(folder, error));
        const std::string lock = std::string(p::parent_path(st::default_index_path(project, "out"))) + "/convert.lock";
        p::FileLock held;
        JAGE_CHECK(held.acquire(lock));
        JAGE_CHECK(!st::convert_to_world(project, old_o, r, error) && error.find("another conversion") != std::string::npos);
        const std::string stage = scene_dir(project, "out") + ".converting";
        JAGE_CHECK(p::create_directories(stage));
        std::vector<std::string> notes;
        JAGE_CHECK(st::recover_world_swap(project, "out", notes, error) && notes.empty() && p::exists(stage));
        held.release();
        JAGE_CHECK(st::recover_world_swap(project, "out", notes, error) && !p::exists(stage));
    }
    (void)p::remove_directory(folder);
}

// a world the validator refuses, or one whose round trip differs, never replaces the old one
JAGE_TEST(convert, a_world_that_fails_validation_or_the_round_trip_keeps_the_old_one) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_dir = fresh("refused");
    const std::string& folder = folder_dir.path();
    sc::Project project;
    JAGE_CHECK(project_with(folder, {"one", "two"}, project));
    std::vector<sc::Issue> issues;
    std::string error;
    sc::Document one, two;
    one.create("a", {}, {}, 0x4000000000000001ull).components["Transform"] = at(10, 10);
    two.create("b", {}, {}, 0x4000000000000002ull).components["Transform"] = at(100, 10);
    JAGE_CHECK(one.save(scene_dir(project, "one"), issues) && two.save(scene_dir(project, "two"), issues));
    st::ConvertOptions o;
    o.scenes = {"one", "two"};
    o.world = "out";
    o.cell = 64;
    o.verify = true;
    o.replace = true;
    st::ConvertResult r;
    JAGE_CHECK(st::convert_to_world(project, o, r, error));
    const jage::core::Sha256 kept = sc::directory_digest(scene_dir(project, "out"));
    const std::string index_path = st::default_index_path(project, "out");
    std::vector<std::uint8_t> index_before, state_before, bytes;
    JAGE_CHECK(p::read_file(index_path, index_before) && p::read_file(index_path + ".state", state_before));
    const auto index_kept = [&] { return p::read_file(index_path, bytes) && bytes == index_before && p::read_file(index_path + ".state", bytes) && bytes == state_before; };
    // the second scene now holds the first one's stable id: the index refuses the world
    sc::Document clash;
    clash.create("b", {}, {}, 0x4000000000000001ull).components["Transform"] = at(100, 10);
    JAGE_CHECK(clash.save(scene_dir(project, "two"), issues));
    JAGE_CHECK(!st::convert_to_world(project, o, r, error) && error.find("validation") != std::string::npos && r.index.errors() != 0);
    JAGE_CHECK(sc::directory_digest(scene_dir(project, "out")) == kept && !p::exists(scene_dir(project, "out") + ".converting"));
    JAGE_CHECK(index_kept());
    // an entity renamed and a tile sample changed in the staged files: the round trip sees both
    JAGE_CHECK(two.save(scene_dir(project, "two"), issues));
    o.fault = [&](st::ConvertStep step) {
        if (step != st::ConvertStep::Written) return st::ConvertFault::None;
        sc::Document chunk;
        std::vector<sc::Issue> ignored;
        const std::string dir = scene_dir(project, "out") + ".converting/chunks/001_000";
        if (chunk.load(dir, ignored) && chunk.find_name("b") != nullptr) { chunk.find(chunk.find_name("b")->id)->name = "renamed"; (void)chunk.save(dir, ignored, false); }
        return st::ConvertFault::None;
    };
    JAGE_CHECK(!st::convert_to_world(project, o, r, error) && error.find("content hash") != std::string::npos && r.verified);
    JAGE_CHECK(sc::directory_digest(scene_dir(project, "out")) == kept && index_kept());
    // the new world cannot move into place: the old one comes back with its index
    o.fault = [](st::ConvertStep step) { return step == st::ConvertStep::NewMoved ? st::ConvertFault::Fail : st::ConvertFault::None; };
    JAGE_CHECK(!st::convert_to_world(project, o, r, error) && sc::directory_digest(scene_dir(project, "out")) == kept && index_kept());
    o.fault = nullptr;
    // names a recovery could mistake for the swap's own directories, and a non-world where the world was
    std::vector<std::string> notes;
    o.world = "out.replaced";
    JAGE_CHECK(!st::convert_to_world(project, o, r, error) && !st::recover_world_swap(project, "../out", notes, error));
    JAGE_CHECK(p::rename(scene_dir(project, "out"), scene_dir(project, "out") + ".replaced") && p::create_directories(scene_dir(project, "out")));
    JAGE_CHECK(!st::recover_world_swap(project, "out", notes, error) && p::exists(scene_dir(project, "out") + ".replaced"));
    (void)p::remove_directory(folder);
}

// the round trip of a world with terrain compares every tile sample with its source: one changed in the staged tile refuses it
JAGE_TEST(convert, the_round_trip_compares_the_tiles_with_their_source_terrain) {
    const jage::test::TempDir folder_dir = fresh("tiles");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec_of(sc::WorldLayout::Scene), report, error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    st::ConvertOptions o = options({"src"});
    o.fault = [&](st::ConvertStep step) {
        if (step != st::ConvertStep::Written) return st::ConvertFault::None;
        const std::string path = scene_dir(project, "out") + ".converting/chunks/002_001/terrain.heights";
        std::vector<std::uint8_t> bytes = file(path);
        float h = 0;
        std::memcpy(&h, bytes.data() + 64 + 40 * 4, sizeof h);
        h += 0.5f;
        std::memcpy(bytes.data() + 64 + 40 * 4, &h, sizeof h);
        (void)p::write_file(path, bytes);
        return st::ConvertFault::None;
    };
    st::ConvertResult r;
    JAGE_CHECK(!st::convert_to_world(project, o, r, error) && error.find("terrain samples") != std::string::npos && r.terrain_wrong == 1);
    JAGE_CHECK(!p::exists(scene_dir(project, "out")));
    o.fault = nullptr;
    JAGE_CHECK(st::convert_to_world(project, o, r, error) && r.terrain_wrong == 0 && r.terrain_checked > 0);
    (void)p::remove_directory(folder);
}

// Bug: the layer table counted painted layers alone, so a layer that is only the second one of a soft border made the world refuse itself.
JAGE_TEST(convert, a_layer_that_is_only_the_second_one_of_a_border_keeps_its_place_and_is_compared) {
    const jage::test::TempDir folder_dir = fresh("soft");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec_of(sc::WorldLayout::Scene), report, error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    // quad (9, 10) of the scene is quad (1, 2) of chunk (1, 1)
    constexpr std::uint16_t word = 6u | (100u << 8);
    std::vector<std::uint16_t> scene(32 * 32, 0), tile(8 * 8, 0);
    scene[10 * 32 + 9] = tile[2 * 8 + 1] = word;
    JAGE_CHECK(p::write_file(scene_dir(project, "src") + "/terrain.blend", sc::blend_bytes(32, scene)));
    st::ConvertOptions o = options({"src"});
    o.fault = [&](st::ConvertStep step) {
        if (step == st::ConvertStep::Written) JAGE_CHECK(p::remove_file(scene_dir(project, "out") + ".converting/chunks/001_001/terrain.blend"));
        return st::ConvertFault::None;
    };
    st::ConvertResult r;
    JAGE_CHECK(!st::convert_to_world(project, o, r, error) && error.find("terrain samples or quads") != std::string::npos && r.terrain_wrong == 1);
    o.fault = nullptr;
    const bool converted = st::convert_to_world(project, o, r, error);
    if (!converted) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(converted && r.terrain_wrong == 0);
    sc::Document world;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(world.load(scene_dir(project, "out"), issues) && world.terrain().layers.size() == 7);
    JAGE_CHECK(file(scene_dir(project, "out/001_001") + "/terrain.blend") == sc::blend_bytes(8, tile));
}

JAGE_TEST(convert, a_dangling_local_cannot_bind_to_a_second_scene_in_the_same_chunk) {
    jage::physics::link_physics_components();
    const auto folder = fresh("dangling-local");
    sc::Project project;
    JAGE_CHECK(project_with(folder.path(), {"one", "two"}, project));
    sc::Document one, two;
    auto& camera = one.create("watcher", {}, {}, 0x4000000000000011ull);
    camera.components["Transform"] = at(10, 10);
    auto& other = two.create("unrelated", {}, sc::LocalId{2}, 0x4000000000000012ull);
    other.components["Transform"] = at(12, 10);
    JAGE_CHECK(!one.find(other.id));
    camera.components["FollowCamera"] = follow(other.id.str());
    std::vector<sc::Issue> issues;
    JAGE_CHECK(one.save(scene_dir(project, "one"), issues) && two.save(scene_dir(project, "two"), issues));
    auto o = options({"one", "two"});
    o.verify = false;
    st::ConvertResult result;
    std::string error;
    JAGE_CHECK(!st::convert_to_world(project, o, result, error));
    JAGE_CHECK(error.find("one: watcher FollowCamera.target") != std::string::npos);
    JAGE_CHECK(error.find(other.id.str()) != std::string::npos);
}

// references between two scenes in both directions: the round trip resolves both, whatever order the scenes are read in
JAGE_TEST(convert, a_reference_cycle_between_scenes_verifies) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_dir = fresh("cycle");
    const std::string& folder = folder_dir.path();
    sc::Project project;
    JAGE_CHECK(project_with(folder, {"one", "two"}, project));
    sc::Document one, two;
    const std::uint64_t sa = 0x4000000000000011ull, sb = 0x4000000000000012ull;
    one.create("a", {}, {}, sa).components["Transform"] = at(10, 10);
    two.create("b", {}, {}, sb).components["Transform"] = at(100, 10);
    one.find(one.find_name("a")->id)->components["FollowCamera"] = follow(sc::stable_ref_text(sb));
    two.find(two.find_name("b")->id)->components["FollowCamera"] = follow(sc::stable_ref_text(sa));
    std::vector<sc::Issue> issues;
    JAGE_CHECK(one.save(scene_dir(project, "one"), issues) && two.save(scene_dir(project, "two"), issues));
    st::ConvertOptions o;
    o.scenes = {"one", "two"};
    o.world = "out";
    o.cell = 64;
    o.verify = true;
    st::ConvertResult r;
    std::string error;
    const bool ok = st::convert_to_world(project, o, r, error);
    if (!ok) std::printf("  %s\n", error.c_str());
    JAGE_CHECK(ok && r.verified && r.source_hash == r.world_hash && r.referenced == 2);
    (void)p::remove_directory(folder);
}

// prefab instances land where they expand: a nested prefab's root, a root override by the prefab root's id; references set by
// overrides, nested in a struct, and by singletons cross cells by stable id; one inside a cell keeps its local id
JAGE_TEST(convert, prefab_instances_overrides_and_singletons_are_placed_and_remapped) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_dir = fresh("prefabs");
    const std::string& folder = folder_dir.path();
    sc::Project project;
    JAGE_CHECK(project_with(folder, {"level"}, project));
    (void)project.add_document("inner", "prefab");
    (void)project.add_document("outer", "prefab");
    std::string error;
    JAGE_CHECK(project.save(error));
    std::vector<sc::Issue> issues;
    sc::Document inner, outer, level;
    inner.set_prefab(true);
    inner.create("rock", {}).components["Transform"] = at(100, 10);
    const std::string inner_root = inner.roots().front().str();
    outer.set_prefab(true);
    outer.create("pile", {}).prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/inner", {}});
    JAGE_CHECK(inner.save(scene_dir(project, "inner"), issues) && outer.save(scene_dir(project, "outer"), issues));
    level.create("nested", {}).prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/outer", {}});
    sc::Entity& moved = level.create("moved", {});
    moved.prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/inner", {}});
    moved.prefab->overrides.push_back(sc::Override{inner_root + "/Transform/position", j::Value(j::Array{j::Value(150.0), j::Value(0.0), j::Value(10.0)})});
    const sc::LocalId far = [&] { sc::Entity& e = level.create("far", {}); e.components["Transform"] = at(170, 10); return e.id; }();
    const sc::LocalId held = [&] { sc::Entity& e = level.create("held", {}); e.components["Transform"] = at(20, 10); return e.id; }();
    const sc::LocalId deep = [&] { sc::Entity& e = level.create("deep", {}); e.components["Transform"] = at(180, 10); return e.id; }();
    const sc::LocalId sung = [&] { sc::Entity& e = level.create("sung", {}); e.components["Transform"] = at(120, 10); return e.id; }();
    sc::Entity& pointer = level.create("pointer", {});
    pointer.components["Transform"] = at(10, 10);
    pointer.prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/inner", {}});
    pointer.prefab->overrides.push_back(sc::Override{inner_root + "/Transform/position", j::Value(j::Array{j::Value(10.0), j::Value(0.0), j::Value(10.0)})});
    pointer.prefab->overrides.push_back(sc::Override{"ConvertHolder/link", j::Value(j::Object{{"target", j::Value(deep.str())}})});
    pointer.prefab->overrides.push_back(sc::Override{"FollowCamera/target", j::Value(far.str())});
    sc::Entity& local = level.create("local", {});
    local.components["Transform"] = at(30, 10);
    local.components["FollowCamera"] = follow(held.str());
    level.singletons()["FollowCamera"] = follow(sung.str());
    JAGE_CHECK(level.save(scene_dir(project, "level"), issues));
    st::ConvertOptions o;
    o.scenes = {"level"};
    o.world = "out";
    o.cell = 64;
    o.grid_set = true;
    o.count_x = 4;
    o.count_z = 1;
    o.verify = true;
    st::ConvertResult r;
    const bool ok = st::convert_to_world(project, o, r, error);
    if (!ok) std::printf("  %s\n", error.c_str());
    for (const st::BuildIssue& i : r.index.issues) std::printf("  %s\n", i.text().c_str());
    JAGE_CHECK(ok && r.index.errors() == 0 && r.source_hash == r.world_hash);
    if (!ok) return;
    JAGE_CHECK(unit_of(r, "nested") == "001_000" && unit_of(r, "moved") == "002_000" && unit_of(r, "pointer") == "000_000");
    JAGE_CHECK(unit_of(r, "far").empty() && unit_of(r, "deep").empty() && unit_of(r, "sung").empty() && unit_of(r, "held") == "000_000");
    sc::Document world, cell0;
    JAGE_CHECK(world.load(scene_dir(project, "out"), issues) && cell0.load(scene_dir(project, "out/000_000"), issues));
    const auto stable_of = [&](const char* name) { const sc::Entity* e = world.find_name(name); return e == nullptr ? std::string("absent") : sc::stable_ref_text(e->stable); };
    const sc::Entity* p0 = cell0.find_name("pointer");
    JAGE_CHECK(p0 != nullptr && p0->prefab != nullptr);
    if (p0 == nullptr || p0->prefab == nullptr) return;
    std::string link, follows;
    for (const sc::Override& ov : p0->prefab->overrides) {
        if (ov.path == "ConvertHolder/link") link = ov.value.find("target")->as_string();
        if (ov.path == "FollowCamera/target") follows = ov.value.as_string();
    }
    JAGE_CHECK(link == stable_of("deep") && follows == stable_of("far"));
    const auto single = world.singletons().find("FollowCamera");
    JAGE_CHECK(single != world.singletons().end() && single->second.find("target")->as_string() == stable_of("sung"));
    JAGE_CHECK(cell0.find_name("held") != nullptr && cell0.find_name("held")->id == held && ref_of(cell0, "local") == held.str());
    // an override naming no entity is the validator's error, as a component's reference is
    sc::Document broken;
    JAGE_CHECK(broken.load(scene_dir(project, "level"), issues));
    broken.find(broken.find_name("nested")->id)->prefab->overrides.push_back(sc::Override{"FollowCamera/target", j::Value("zzzzzy")});
    JAGE_CHECK(broken.save(scene_dir(project, "level"), issues));
    o.world = "broken";
    JAGE_CHECK(!st::convert_to_world(project, o, r, error) && r.index.errors() != 0);
    (void)p::remove_directory(folder);
}

// the border arithmetic of the index on every path: a root exactly on a border of a grid sized from the content is no outlier
JAGE_TEST(convert, a_root_on_a_border_of_a_sized_grid_lands_in_the_cell_above_it) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_dir = fresh("border");
    const std::string& folder = folder_dir.path();
    sc::Project project;
    JAGE_CHECK(project_with(folder, {"level"}, project));
    // a position a 32-bit Transform holds exactly, 53 cells out, whose quotient by the cell rounds below 53
    const double cell = 0x1.8732ade304d49p+1, x = 161.98040771484375;
    JAGE_CHECK(53.0 * cell == x && std::floor(x / cell) == 52.0);
    sc::Document doc;
    doc.create("zero", {}).components["Transform"] = at(0, 0);
    doc.create("border", {}).components["Transform"] = at(x, 0);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.save(scene_dir(project, "level"), issues));
    st::ConvertOptions o;
    o.scenes = {"level"};
    o.world = "out";
    o.cell = cell;
    st::ConvertResult r;
    std::string error;
    JAGE_CHECK(st::convert_to_world(project, o, r, error));
    JAGE_CHECK(r.outliers == 0 && r.grid.count_x == 54 && unit_of(r, "border") == "053_000");
    const st::GridLookup g = st::grid_lookup(r.grid);
    bool outlier = true;
    JAGE_CHECK(st::owning_cell(g, x, 0, outlier) == 53 && !outlier && g.cell_of(x, 0) == 53);
    (void)p::remove_directory(folder);
}

// a fill height that is no finite float, and a cross-chunk reference to a stable id below 2^30, refuse the conversion up front
JAGE_TEST(convert, a_fill_that_is_no_number_and_a_stable_id_no_reference_can_name_are_refused) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_dir = fresh("inputs");
    const std::string& folder = folder_dir.path();
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(folder, spec_of(sc::WorldLayout::Scene), report, error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    st::ConvertOptions o = options({"src"});
    o.fill_set = true;
    st::ConvertResult r;
    // the command line: numbers that are no number
    const jage::core::Command* cli = jage::core::find_command("streaming");
    JAGE_CHECK(cli != nullptr);
    if (cli == nullptr) return;
    const std::string_view fill_text[] = {"convert", folder, "src", "--out", "out", "--cell", "64", "--terrain-fill", "12m"};
    const std::string_view cell_text[] = {"convert", folder, "src", "--out", "out", "--cell", "64x"};
    JAGE_CHECK(cli->fn(fill_text) != 0 && cli->fn(cell_text) != 0 && !p::exists(scene_dir(project, "out")));
    for (const double bad : {std::nan(""), HUGE_VAL, 1e39}) {
        o.fill = bad;
        JAGE_CHECK(!st::convert_to_world(project, o, r, error) && error.find("fill") != std::string::npos && !p::exists(scene_dir(project, "out")));
    }
    (void)project.add_document("low", "scene");
    JAGE_CHECK(project.save(error));
    sc::Document doc;
    doc.create("target", {}, {}, 0x1000).components["Transform"] = at(100, 10);
    const sc::LocalId t = doc.find_name("target")->id;
    doc.create("from", {}).components["Transform"] = at(10, 10);
    doc.find(doc.find_name("from")->id)->components["FollowCamera"] = follow(t.str());
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.save(scene_dir(project, "low"), issues));
    st::ConvertOptions lo;
    lo.scenes = {"low"};
    lo.world = "low-world";
    lo.cell = 64;
    JAGE_CHECK(!st::convert_to_world(project, lo, r, error) && error.find("below 2^30") != std::string::npos && !p::exists(scene_dir(project, "low-world")));
    (void)p::remove_directory(folder);
}

JAGE_TEST(convert, a_scene_loaded_after_a_move_matches_the_first_scene_and_the_baked_cell) {
    jage::physics::link_physics_components();
    jage::geo::link_components();
    const auto folder = fresh("scene-origin");
    sc::Project project;
    JAGE_CHECK(project_with(folder.path(), {"first", "second"}, project));
    sc::Document first, second;
    second.set_space(sc::WorldSpace::Flat);
    sc::Entity& mark = first.create("Mark", {});
    mark.components["Transform"] = at(150.25, 76.5);
    sc::Entity& box = second.create("Box", {});
    box.components["Transform"] = at(150.25, 76.5);
    box.components["Collider"] = j::Value(j::Object{});
    const auto box_id = box.stable;
    sc::Entity& pin = second.create("Pin", {});
    pin.components["Transform"] = at(1, 1);
    const j::Value point(j::Array{j::Value(150.25), j::Value(0.0), j::Value(76.5)});
    pin.components["WorldPosition"] = j::Value(j::Object{{"ecef", point}});
    pin.components["RigidBody"] = j::Value(j::Object{{"motion", j::Value("Dynamic")}});
    pin.components["Collider"] = j::Value(j::Object{});
    pin.components["Joint"] = j::Value(j::Object{{"anchor_b", point}});
    const auto pin_id = pin.stable;
    sc::Entity& beam = second.create("Beam", {});
    sc::AffineTransform affine;
    affine.matrix[3] = 0.25;
    affine.matrix[9] = 150.25;
    affine.matrix[11] = 76.5;
    beam.components["AffineTransform"] = jage::schema::to_json(*jage::schema::find_type("AffineTransform"), &affine);
    sc::Entity& brace = second.create("Brace", {});
    brace.components["Transform"] = at(1, 1);
    brace.components["WorldPosition"] = j::Value(j::Object{{"ecef", point}});
    affine.matrix[9] = 1;
    brace.components["AffineTransform"] = jage::schema::to_json(*jage::schema::find_type("AffineTransform"), &affine);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(first.save(scene_dir(project, "first"), issues) && second.save(scene_dir(project, "second"), issues));

    jage::ecs::World world;
    sc::set_world_space(world, sc::WorldSpace::Flat);
    sc::SceneManager flow(world, project);
    JAGE_CHECK(flow.load("first", sc::LoadMode::Additive, issues).valid());
    const auto early = jage::ecs::find_stable(world, mark.stable);
    const auto load = [&](sc::SceneManager& scenes, double x) {
        auto& w = scenes.world();
        JAGE_CHECK(jage::geo::rebase_origin_immediate(w, {x, 4, -30}));
        scenes.set_deterministic(true);
        const auto h = scenes.load_async("second", sc::LoadMode::Additive);
        scenes.frame();
        JAGE_CHECK(scenes.scene(h)->state == sc::SceneState::Loaded);
        const auto loose = jage::ecs::find_stable(w, box_id), exact = jage::ecs::find_stable(w, pin_id);
        const auto sheared = jage::ecs::find_stable(w, beam.stable), both = jage::ecs::find_stable(w, brace.stable);
        const auto* joint = w.get_read<jage::physics::Joint>(exact);
        const auto* wp = w.get_read<sc::WorldPosition>(exact);
        JAGE_CHECK(wp != nullptr && wp->ecef.x == 150.25 && wp->ecef.z == 76.5);
        JAGE_CHECK(joint != nullptr && static_cast<double>(joint->anchor_b.x) == 150.25 - x && joint->anchor_b.y == -4 && joint->anchor_b.z == 106.5f);
        sc::TransformSystem transforms;
        (void)transforms.update(w);
        for (const auto root : {loose, exact, sheared, both}) {
            const auto* pose = w.get_read<sc::LocalToWorld>(root);
            JAGE_CHECK(pose != nullptr);
            if (pose == nullptr) continue;
            const auto place = sc::to_world(w, pose->position());
            std::printf("  %s at origin x %.2f m: world (%.2f, %.2f, %.2f) m\n", std::string(scenes.name_of(root)).c_str(), x, place.x, place.y, place.z);
            JAGE_CHECK(place.x == 150.25 && place.y == 0 && place.z == 76.5);
            if (root == sheared || root == both) JAGE_CHECK(pose->up().x == 0.25f);
        }
        return h;
    };
    const auto loaded = load(flow, 2001.5);
    JAGE_CHECK(sc::world_matrix(world, early).m[12] == sc::world_matrix(world, jage::ecs::find_stable(world, box_id)).m[12]);
    JAGE_CHECK(jage::geo::rebase_origin_immediate(world, {3000, 0, 0}));
    JAGE_CHECK(sc::world_matrix(world, jage::ecs::find_stable(world, brace.stable)).m[12] == 150.25f - 3000);
    JAGE_CHECK(flow.unload(loaded) && !jage::ecs::find_stable(world, box_id).valid());
    (void)load(flow, 10008);
    jage::ecs::World client;
    sc::set_world_space(client, sc::WorldSpace::Flat);
    sc::SceneManager joining(client, project);
    (void)load(joining, 125);

    st::ConvertResult result;
    JAGE_CHECK(convert(folder.path(), options({"second"}), result));
    for (const char* name : {"Box", "Pin", "Beam", "Brace"}) JAGE_CHECK(unit_of(result, name) == "002_001");
    std::string error;
    sc::Project baked;
    sc::Document grid;
    JAGE_CHECK(baked.open(folder.path(), error) && grid.load(scene_dir(baked, "out"), issues));
    std::vector<std::uint8_t> bytes;
    st::PackageStats stats;
    st::ServerPackage package;
    JAGE_CHECK(st::bake_server_chunk(baked, scene_dir(baked, "out/002_001"), grid.grid(), 2, 1, bytes, stats, issues));
    JAGE_CHECK(st::decode_server_package(bytes, package, error) && package.statics.size() == 1);
    if (package.statics.size() != 1) return;
    const auto position = st::record_world_position(package, package.statics.front());
    std::printf("  baked box in cell 002_001 at (%.2f, %.2f, %.2f) m\n", position.x, position.y, position.z);
    JAGE_CHECK(package.statics.front().stable == box_id && position.x == 150.25 && position.y == 0 && position.z == 76.5);
}

// positions on the Earth: a root with a WorldPosition goes to the cell the floating origin puts it in, whatever its stored Transform;
// the WorldOrigin stays loaded; without one the conversion is refused
JAGE_TEST(convert, a_root_on_the_earth_is_placed_by_its_world_position_in_the_origins_frame) {
    jage::physics::link_physics_components();
    jage::geo::link_components();
    namespace g = jage::core::geo;
    const jage::test::TempDir folder_dir = fresh("earth");
    const std::string& folder = folder_dir.path();
    sc::Project project;
    JAGE_CHECK(project_with(folder, {"level", "lost"}, project));
    const jage::core::Vec3d origin{4027893.0, 307045.0, 4919475.0};
    const jage::core::Vec3d there = g::from_local(g::enu_frame_at(origin), jage::core::Vec3d{150.0, 2.0, 20.0});
    const auto ecef = [](const jage::core::Vec3d& v) { return j::Value(j::Object{{"ecef", j::Value(j::Array{j::Value(v.x), j::Value(v.y), j::Value(v.z)})}}); };
    sc::Document doc, lost;
    sc::Entity& o = doc.create("origin", {});
    o.components["WorldOrigin"] = ecef(origin);
    o.components["Transform"] = at(100, 10);
    sc::Entity& ship = doc.create("ship", {});
    ship.components["WorldPosition"] = ecef(there);
    ship.components["Transform"] = at(10, 10);
    lost.create("adrift", {}).components["WorldPosition"] = ecef(there);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.save(scene_dir(project, "level"), issues) && lost.save(scene_dir(project, "lost"), issues));
    st::ConvertOptions co;
    co.scenes = {"level"};
    co.world = "out";
    co.cell = 64;
    co.grid_set = true;
    co.count_x = 4;
    co.count_z = 1;
    st::ConvertResult r;
    std::string error;
    const bool ok = st::convert_to_world(project, co, r, error);
    if (!ok) std::printf("  %s\n", error.c_str());
    JAGE_CHECK(ok);
    const auto move = std::find_if(r.moves.begin(), r.moves.end(), [](const st::ConvertMove& m) { return m.name == "ship"; });
    JAGE_CHECK(move != r.moves.end() && move->unit == "002_000" && std::fabs(move->x - 150.0) < 1e-3);
    JAGE_CHECK(unit_of(r, "origin").empty());
    // Bug: the origin's ecef placed the root, not the authored frame the blocks and the bake use; without a frame it is refused
    const jage::core::Vec3d elsewhere = g::from_local(g::enu_frame_at(origin), jage::core::Vec3d{5000.0, 0, 0});
    j::Value framed = ecef(elsewhere);
    framed.set("$v", j::Value(std::int64_t{2}));
    framed.set("frame_ecef", *ecef(origin).find("ecef"));
    o.components["WorldOrigin"] = framed;
    JAGE_CHECK(doc.save(scene_dir(project, "level"), issues));
    co.world = "framed";
    st::ConvertResult by_frame;
    JAGE_CHECK(st::convert_to_world(project, co, by_frame, error));
    const auto framed_move = std::find_if(by_frame.moves.begin(), by_frame.moves.end(), [](const st::ConvertMove& m) { return m.name == "ship"; });
    JAGE_CHECK(framed_move != by_frame.moves.end() && std::fabs(framed_move->x - 150.0) < 1e-3);
    j::Value frameless = ecef(origin);
    frameless.set("$v", j::Value(std::int64_t{2}));
    o.components["WorldOrigin"] = frameless;
    JAGE_CHECK(doc.save(scene_dir(project, "level"), issues));
    co.world = "frameless";
    JAGE_CHECK(!st::convert_to_world(project, co, r, error) && error.find("frame_ecef") != std::string::npos);
    co.scenes = {"lost"};
    co.world = "adrift";
    JAGE_CHECK(!st::convert_to_world(project, co, r, error) && error.find("WorldOrigin") != std::string::npos);
    (void)p::remove_directory(folder);
}

// Bug: the world was written without the space of its scenes, so a flat scene became a local world
JAGE_TEST(convert, a_converted_world_names_the_space_of_its_scenes) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_dir = fresh("space");
    sc::Project project;
    JAGE_CHECK(project_with(folder_dir.path(), {"level", "quiet", "earth"}, project));
    std::vector<sc::Issue> issues;
    std::string error;
    const auto scene = [&](const char* name, double x, std::optional<sc::WorldSpace> says) {
        sc::Document d;
        d.set_name(name);
        if (says) d.set_space(*says);
        d.create(std::string("rock-") + name, {}).components["Transform"] = at(x, 10);
        return d;
    };
    sc::Document level = scene("level", 10, sc::WorldSpace::Flat);
    sc::Entity& ship = level.create("ship", {});
    ship.components["Transform"] = at(10, 10);
    ship.components["WorldPosition"] = j::Value(j::Object{{"ecef", j::Value(j::Array{j::Value(150.0), j::Value(2.0), j::Value(20.0)})}});
    JAGE_CHECK(level.save(scene_dir(project, "level"), issues) && scene("quiet", 70, {}).save(scene_dir(project, "quiet"), issues) &&
               scene("earth", 130, sc::WorldSpace::Geodetic).save(scene_dir(project, "earth"), issues));
    struct Case { std::vector<std::string> scenes; const char* world; std::optional<sc::WorldSpace> says; bool warns; };
    const Case cases[] = {{{"quiet"}, "unsaid", {}, false}, {{"level"}, "flat", sc::WorldSpace::Flat, false}, {{"quiet", "level"}, "joined", sc::WorldSpace::Flat, false},
                          {{"level", "earth"}, "both", sc::WorldSpace::Flat, true}};
    for (const Case& c : cases) {
        st::ConvertOptions o = options(c.scenes, c.world);
        o.count_z = 1;
        st::ConvertResult r;
        const bool ok = st::convert_to_world(project, o, r, error);
        if (!ok) std::printf("    %s: %s\n", c.world, error.c_str());
        sc::Document made;
        JAGE_CHECK(ok && project.load_document(c.world, made, issues, error));
        std::printf("    world %s names %s\n", c.world, made.names_space() ? std::string(sc::world_space_name(made.space())).c_str() : "no space");
        JAGE_CHECK(made.names_space() == c.says.has_value() && made.space() == c.says.value_or(sc::WorldSpace::Local));
        const bool warned = std::any_of(r.warnings.begin(), r.warnings.end(), [](const std::string& w) { return w.find("earth") != std::string::npos && w.find("space") != std::string::npos; });
        JAGE_CHECK(warned == c.warns);
        if (c.says) JAGE_CHECK(unit_of(r, "ship") == "002_000");
    }
}

// Bug: a world made from a scene that its WorldOrigin makes flat was a geodetic one, whether the scene named no space or the wrong one
JAGE_TEST(convert, a_world_is_flat_by_the_world_origin_of_its_scene) {
    jage::physics::link_physics_components();
    jage::geo::link_components();
    const jage::test::TempDir folder_dir = fresh("origin-space");
    sc::Project project;
    JAGE_CHECK(project_with(folder_dir.path(), {"level"}, project));
    const auto metres = [](double x, double y, double z) { return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)}); };
    for (const bool wrong : {false, true}) {
        std::vector<sc::Issue> issues;
        std::string error;
        sc::Document d;
        d.set_name("level");
        if (wrong) d.set_space(sc::WorldSpace::Geodetic);
        d.create("quay", {}).components["WorldOrigin"] = j::Value(j::Object{{"$v", j::Value(std::int64_t{2})}, {"ecef", metres(0, 0, 0)}, {"frame_ecef", metres(0, 0, 0)}, {"space", j::Value("Flat")}});
        sc::Entity& ship = d.create("ship", {});
        ship.components["Transform"] = at(10, 10);
        ship.components["WorldPosition"] = j::Value(j::Object{{"ecef", metres(150, 2, 20)}});
        JAGE_CHECK(d.save(scene_dir(project, "level"), issues));
        st::ConvertOptions o = options({"level"}, wrong ? "from-wrong" : "from-none");
        o.count_z = 1;
        st::ConvertResult r;
        const bool ok = st::convert_to_world(project, o, r, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        sc::Document made;
        JAGE_CHECK(ok && project.load_document(o.world, made, issues, error));
        std::printf("    the world from a scene that names %s is %s\n", wrong ? "geodetic" : "no space", std::string(sc::world_space_name(made.space())).c_str());
        JAGE_CHECK(made.space() == sc::WorldSpace::Flat && made.names_space() == wrong && unit_of(r, "ship") == "002_000" && unit_of(r, "quay").empty());
    }
}

// An AffineTransform root without Transform is assigned to the cell of its translation (matrix[9], matrix[11]).
JAGE_TEST(convert, an_affine_transform_root_moves_to_the_cell_of_its_translation) {
    jage::physics::link_physics_components();
    const jage::test::TempDir folder_dir = fresh("affine-root");
    const std::string& folder = folder_dir.path();
    sc::Project project;
    JAGE_CHECK(project_with(folder, {"level"}, project));
    sc::Document doc;
    auto arr_d = [](std::initializer_list<double> vs) { j::Array a; for (double v : vs) a.emplace_back(v); return j::Value(std::move(a)); };
    sc::Entity& mirrored = doc.create("mirrored_arch", {});
    mirrored.components["AffineTransform"] = j::Value(j::Object{{"matrix", arr_d({-1.0, 0.0, 0.0, 0.25, 1.0, 0.0, 0.0, 0.0, 1.0, 150.0, 2.0, 90.0})}});
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.save(scene_dir(project, "level"), issues));
    st::ConvertOptions co = options({"level"}, "out");
    st::ConvertResult r;
    std::string error;
    JAGE_CHECK(st::convert_to_world(project, co, r, error));
    const auto move = std::find_if(r.moves.begin(), r.moves.end(), [](const st::ConvertMove& m) { return m.name == "mirrored_arch"; });
    JAGE_CHECK(move != r.moves.end() && move->unit == "002_001" && std::fabs(move->x - 150.0) < 1e-6 && std::fabs(move->z - 90.0) < 1e-6);
    (void)p::remove_directory(folder);
}
