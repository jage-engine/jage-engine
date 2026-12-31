// Runtime layers (manual 41, "Runtime layers"): layer directories as units, version 5, layer states and their toggles.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scene;
namespace st = jage::streaming;
namespace p = jage::platform;
namespace e = jage::ecs;

namespace {

struct Pool {
    explicit Pool(unsigned workers) { jage::jobs::start(workers); }
    ~Pool() { jage::jobs::stop(); }
};

// an n x n world of 128 m cells, one boxed entity a chunk, `trees` on the vegetation layer of every cell
bool make(const std::string& folder, std::uint32_t n, std::uint32_t trees, std::uint32_t interiors = 0) {
    jage::physics::link_physics_components();
    st::link_streaming_components();
    (void)p::remove_directory(folder);
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = n;
    spec.cell = 128;
    spec.entities = sc::Distribution{1, 1, 1, 1, static_cast<std::uint64_t>(n) * n};
    spec.colliders = sc::Distribution{1, 1, 1, 1, static_cast<std::uint64_t>(n) * n};
    spec.vegetation = trees;
    spec.interiors = interiors;
    spec.interior_entities = 4;
    sc::WorldReport report;
    std::string error;
    if (!sc::generate_synthetic_world(folder, spec, report, error)) { std::printf("world: %s\n", error.c_str()); return false; }
    return true;
}

bool index_of(const std::string& folder, st::BuildResult& r, st::WorldIndex& w) {
    sc::Project project;
    std::string error;
    if (!project.open(folder, error) || !st::build_world_index(project, "world", st::BuildOptions{}, r, error) || !st::WorldIndex::parse(r.bytes, w, error)) {
        std::printf("index: %s\n", error.c_str());
        return false;
    }
    return true;
}

std::size_t count_issues(const st::BuildResult& r, std::string_view text) {
    return static_cast<std::size_t>(std::count_if(r.issues.begin(), r.issues.end(), [&](const st::BuildIssue& i) { return i.error && i.text().find(text) != std::string::npos; }));
}

// one more chunk directory: `name` with one entity, its stable id and an optional reference by stable id
bool add_chunk(const std::string& folder, const std::string& name, std::uint64_t stable, std::uint64_t ref, std::string_view layer = {}) {
    sc::Document doc;
    doc.set_kind(sc::DocumentKind::Chunk);
    doc.set_name("world/" + name);
    if (!layer.empty()) doc.set_layer(layer);
    sc::Entity& en = doc.create("thing", {}, {}, stable);
    if (ref != 0) en.components["FollowCamera"] = jage::core::json::Value(jage::core::json::Object{{"target", jage::core::json::Value(sc::stable_ref_text(ref))}});
    std::vector<sc::Issue> issues;
    return doc.save(p::join(folder, "scenes/world/chunks/" + name), issues, false);
}

}  // namespace

// A chunk's layer directories are its units: version 5, one package entry per unit, the record's layer bits, the name of each unit.
JAGE_TEST(layers, layer_directories_are_units_of_their_chunk_in_a_version_5_index) {
    const jage::test::TempDir folder_tmp_1("streaming-layers-index", false);
    const std::string& folder = folder_tmp_1.path();
    JAGE_CHECK(make(folder, 4, 3, 1));
    st::BuildResult r;
    st::WorldIndex w;
    JAGE_CHECK(index_of(folder, r, w));
    JAGE_CHECK(r.errors() == 0 && w.version() == st::kIndexVersionFlippedMaterials && w.layer_names().size() == 2);
    JAGE_CHECK(w.chunk_count() == 17 && w.unit_layers() == 2 && w.unit_count() == 34 && r.layer_units == 16 && r.digests.size() == 34);
    const std::uint32_t cell = w.find("001_002");
    JAGE_CHECK(w.record(cell).layers == 3u && w.record(cell).entities == 1 + 3);
    JAGE_CHECK(w.unit_present(cell) && w.unit_present(cell + 17) && w.unit_name(cell + 17) == "001_002@vegetation" && w.unit_layer(cell + 17) == 1);
    const std::uint32_t interior = w.find("interior-000");
    JAGE_CHECK(w.unit_present(interior) && !w.unit_present(interior + 17) && r.unit_dirs[interior + 17].empty());
    // section 5 holds one entry per unit, version 5 kept
    sc::Project project;
    std::string error;
    st::MemoryWorld mem;
    JAGE_CHECK(project.open(folder, error) && st::bake_memory_world(project, "world", mem, error));
    JAGE_CHECK(mem.parsed.version() == st::kIndexVersionFlippedMaterials && mem.parsed.package(st::PackageTarget::Server, cell + 17) != nullptr &&
               mem.parsed.package(st::PackageTarget::Server, cell + 17)->present() && !mem.parsed.package(st::PackageTarget::Server, interior + 17)->present());
    // the same world without vegetation keeps its units as the chunks (unit_layers == 1)
    (void)p::remove_directory(folder);
    JAGE_CHECK(make(folder, 4, 0, 1));
    JAGE_CHECK(index_of(folder, r, w));
    JAGE_CHECK(w.version() == st::kIndexVersionFlippedMaterials && w.unit_count() == w.chunk_count() && r.layer_units == 0);
    (void)p::remove_directory(folder);
}

// A layer directory of no layer, a second directory for one layer of a chunk, and a reference into another layer are errors.
JAGE_TEST(layers, a_layer_directory_names_a_layer_and_a_chunk_and_references_stay_in_their_layer) {
    const jage::test::TempDir folder_tmp_2("streaming-layers-errors", false);
    const std::string& folder = folder_tmp_2.path();
    JAGE_CHECK(make(folder, 4, 2));
    JAGE_CHECK(add_chunk(folder, "000_000@water", 0x5000000000000001ull, 0));
    JAGE_CHECK(add_chunk(folder, "009_009@vegetation", 0x5000000000000002ull, 0));
    JAGE_CHECK(add_chunk(folder, "002_002", 0x5000000000000003ull, 0, "vegetation"));
    // the vegetation of 003_001 references an object of the chunk's first layer
    JAGE_CHECK(add_chunk(folder, "003_001", 0x5000000000000005ull, 0));
    JAGE_CHECK(add_chunk(folder, "003_001@vegetation", 0x5000000000000004ull, 0x5000000000000005ull));
    st::BuildResult r;
    st::WorldIndex w;
    JAGE_CHECK(index_of(folder, r, w));
    for (const st::BuildIssue& i : r.issues) if (i.error) std::printf("  %s\n", i.text().c_str());
    JAGE_CHECK(count_issues(r, "a layer directory of no layer of this world") == 1);
    JAGE_CHECK(count_issues(r, "a layer directory of no chunk of this world") == 1);
    JAGE_CHECK(count_issues(r, "is also in another directory") == 1);
    JAGE_CHECK(count_issues(r, "in chunk 003_001 from chunk 003_001@vegetation") == 1);
    (void)p::remove_directory(folder);
}

// Layer names make unit names that find their unit: an index with a layer name that holds '@' or repeats another is refused.
JAGE_TEST(layers, an_index_whose_layer_names_do_not_name_their_units_is_refused) {
    const jage::test::TempDir folder_tmp_3("streaming-layers-names", false);
    const std::string& folder = folder_tmp_3.path();
    JAGE_CHECK(make(folder, 2, 1));
    st::BuildResult r;
    st::WorldIndex w;
    JAGE_CHECK(index_of(folder, r, w) && w.version() == st::kIndexVersionFlippedMaterials);
    const std::string_view veg("base\0vegetation\0", 16);
    const auto at = std::search(r.bytes.begin(), r.bytes.end(), veg.begin(), veg.end());
    JAGE_CHECK(at != r.bytes.end());
    // the layer names rewritten in place, the footer hash recomputed
    const auto forged = [&](std::string_view names, std::string_view why) {
        std::vector<std::uint8_t> b = r.bytes;
        std::memcpy(b.data() + (at - r.bytes.begin()), names.data(), names.size());
        const jage::core::Sha256 footer = jage::core::sha256(std::span<const std::uint8_t>(b.data(), b.size() - 32));
        std::memcpy(b.data() + b.size() - 32, footer.bytes.data(), 32);
        st::WorldIndex bad;
        std::string error;
        const bool refused = !st::WorldIndex::parse(b, bad, error) && error.find(why) != std::string::npos;
        if (!refused) std::printf("  expected \"%.*s\", got \"%s\"\n", static_cast<int>(why.size()), why.data(), error.c_str());
        return refused;
    };
    JAGE_CHECK(forged(std::string_view("base\0veg@tation\0", 16), "holds '@'"));
    JAGE_CHECK(forged(std::string_view("base\0base\0\0\0\0\0\0\0", 16), "named twice"));
    (void)p::remove_directory(folder);
}

// Layer states: a child is never more active than its parent; a toggle reaches every resident chunk over ticks within the commit
// budget, in an order the sources decide, and the sequence is the same on 1, 4 and every worker and with slow reads.
JAGE_TEST(layers, a_layer_toggle_reaches_every_resident_chunk_within_the_commit_budget_deterministically) {
    const jage::test::TempDir folder_tmp_4("streaming-layers-toggle", false);
    const std::string& folder = folder_tmp_4.path();
    JAGE_CHECK(make(folder, 8, 4));
    sc::Project project;
    st::MemoryWorld mem;
    std::string error;
    JAGE_CHECK(project.open(folder, error) && st::bake_memory_world(project, "world", mem, error));
    st::SoakResult runs[4];
    const unsigned workers[4] = {1, 4, 0, 0};
    for (int i = 0; i < 4; ++i) {
        const Pool pool(workers[i]);
        st::SoakOptions o;
        o.sources = 6;
        o.moving = false;
        o.ticks = 900;
        o.paced = false;
        o.profile.lead_ticks = 10;
        o.source.linger_s = 2;
        o.read_delay_ns = i == 3 ? 2'000'000 : 0;
        o.toggles = {{300, 1, st::LayerState::Unloaded}, {500, 1, st::LayerState::Activated}};
        JAGE_CHECK(st::run_soak(mem.parsed, mem.reader(), o, runs[i], error));
    }
    const st::SoakResult& a = runs[0];
    for (const st::ToggleResult& t : a.toggles)
        std::printf("  vegetation %s at tick %llu: %u units, reached at tick %llu, toggle tick %.3f ms\n", std::string(st::layer_state_name(t.state)).c_str(), static_cast<unsigned long long>(t.tick), t.units,
                    static_cast<unsigned long long>(t.reached), static_cast<double>(t.toggle_cpu_ns) / 1e6);
    for (int i = 1; i < 4; ++i) JAGE_CHECK(runs[i].sequence == a.sequence && runs[i].world_hash == a.world_hash);
    JAGE_CHECK(a.toggles.size() == 2 && a.toggles[0].units > 1 && a.toggles[1].units > 1 && a.toggles[0].reached != 0 && a.toggles[1].reached != 0);
    // off: the unloads go at the unload budget a tick, never all in one; on: one commit a tick after the lead
    const st::ResidencyProfile profile = st::ResidencyProfile::server();
    JAGE_CHECK(a.toggles[0].reached > a.toggles[0].tick && a.toggles[0].reached - a.toggles[0].tick >= (a.toggles[0].units - 1) / profile.unloads_per_tick);
    JAGE_CHECK(a.toggles[1].reached >= a.toggles[1].tick + 10 + a.toggles[1].units - 1);
    // the hierarchy: vegetation.dense under vegetation follows its parent down and never above it
    {
        sc::Document world;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(world.load(p::join(folder, "scenes/world"), issues));
        world.set_layers({"base", "vegetation", "vegetation.dense"});
        JAGE_CHECK(world.save(p::join(folder, "scenes/world"), issues, false));
        JAGE_CHECK(add_chunk(folder, "001_001@vegetation.dense", 0x5000000000000006ull, 0));
        st::BuildResult r;
        st::WorldIndex w;
        JAGE_CHECK(index_of(folder, r, w) && r.errors() == 0 && w.layer_parents().size() == 3 && w.layer_parents()[2] == 1 && w.layer_parents()[1] == st::kNoChunk);
        const Pool pool(1);
        st::MemoryWorld m2;
        e::World ew;
        st::Residency res;
        JAGE_CHECK(project.open(folder, error) && st::bake_memory_world(project, "world", m2, error));
        JAGE_CHECK(res.attach(ew, m2.parsed, m2.reader(), st::ResidencyProfile::server(), error));
        JAGE_CHECK(res.set_layer_state(1, st::LayerState::Loaded) && res.layer_effective(2) == st::LayerState::Loaded && res.layer_state(2) == st::LayerState::Activated);
        JAGE_CHECK(res.set_layer_state(1, st::LayerState::Unloaded) && res.layer_effective(2) == st::LayerState::Unloaded);
        JAGE_CHECK(res.set_layer_state(2, st::LayerState::Loaded) && res.set_layer_state(1, st::LayerState::Activated) && res.layer_effective(2) == st::LayerState::Loaded);
    }
    (void)p::remove_directory(folder);
}
