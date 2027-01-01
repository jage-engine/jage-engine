// Streamed worlds in a build: the server chunk packages, the version 5 index and the start's check (manual 28 and 41).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "listed_build.hpp"
#include "shader_census.hpp"
#include "undrawn_runtime.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/patch.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/navigation/bake_world.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/group_impostor.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/proxy_package.hpp"
#include "jage/streaming/residency.hpp"
#if JAGE_BUILD_TERRAIN
#include "jage/terrain/render.hpp"
#endif
#include "jage/test/project.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/vegetation/vegetation.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scene;

namespace {

// True when runtime_dir/runtime.json declares a drawing runtime with precompiled shaders (not Linux's graphics="none").
bool runtime_has_shader_census(const std::string& runtime_dir, std::string& graphics_out) {
    graphics_out.clear();
    std::string rt_text;
    if (!p::read_text(p::join(runtime_dir, "runtime.json"), rt_text)) return false;
    j::Value rt_doc;
    j::ParseError rt_pe;
    if (!j::parse(rt_text, rt_doc, rt_pe) || rt_doc.type() != j::Type::Object) return false;
    const j::Value* sh = rt_doc.find("shaders");
    const j::Value* gr = rt_doc.find("graphics");
    graphics_out = gr != nullptr && gr->type() == j::Type::String ? gr->as_string() : std::string();
    return sh != nullptr && sh->type() == j::Type::String && sh->as_string() == "precompiled" &&
           !graphics_out.empty() && graphics_out != "none";
}

std::string runtime_at(const std::string& root) {
    JAGE_CHECK(p::create_directories(p::join(root, "csharp")));
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_file(p::join(root, "jage-player"), std::vector<std::uint8_t>(64 * 1024, 0x5a)));
    JAGE_CHECK(p::write_text(p::join(root, "csharp/Jage.Runtime.dll"), "runtime assembly"));
    return root;
}

// a 2 x 2 world of 64 m cells with a 9 x 9 terrain a chunk; three chunks hold 20 entities, the generator's smallest 1
std::string world_project(const std::string& root, sc::WorldReport& report) {
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{20, 20, 20, 20, 61};
    spec.colliders = sc::Distribution{10, 10, 10, 10, 31};
    spec.terrain = 9;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(root, spec, report, error));
    sc::Project proj;
    JAGE_CHECK(proj.open(root, error));
    JAGE_CHECK(b::set_app_setting(proj.settings(), "bundle_identifier", j::Value("de.silentfuture.jage-test.synthetic-world"), error));
    JAGE_CHECK(proj.save(error));
    return root;
}

b::BuildResult build(const std::string& project, const std::string& runtime, const std::string& out, bool server) {
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = out;
    o.runtime = runtime;
    o.server = server;
    b::BuildResult r;
    std::string error;
    const bool ok = b::build_project(o, r, error);
    if (!ok) std::printf("build failed: %s\n", error.c_str());
    JAGE_CHECK(ok);
    return r;
}

b::PatchReport estimate(const std::string& base, const std::string& next) {
    b::ChunkIndex a, c;
    std::string error;
    JAGE_CHECK(b::index_build(next, 0, c, error) && b::index_build(base, c.chunk, a, error));
    b::PatchReport r;
    JAGE_CHECK(b::estimate_patch(a, c, next, b::Store::steam(), r, error));
    return r;
}

j::Value manifest_of(const std::string& out) {
    std::string text;
    j::Value m;
    j::ParseError e;
    JAGE_CHECK(p::read_text(p::join(b::layout_directory(out), "manifest.json"), text) && j::parse(text, m, e));
    return m;
}

bool listed(const j::Value& m, std::string_view path) {
    for (const j::Value& f : m.find("content")->as_array()) if (f.find("path")->as_string() == path) return true;
    return false;
}

}  // namespace

namespace {
// A model of one box `size` metres wide, imported; the id of its mesh.
std::string box_model(const std::string& root, float size) {
    namespace a = jage::assets;
    a::MeshPrimitive q;
    q.name = "Box";
    const float h = size / 2;
    for (const float x : {-h, h}) for (const float y : {-h, h}) for (const float z : {-h, h}) { q.positions.push_back({x, y, z}); q.normals.push_back({0, 1, 0}); q.uv0.push_back({0, 0}); }
    q.indices = {0, 1, 3, 0, 3, 2, 4, 7, 5, 4, 6, 7, 0, 5, 1, 0, 4, 5, 2, 3, 7, 2, 7, 6, 0, 2, 6, 0, 6, 4, 1, 5, 7, 1, 7, 3};
    q.bounds_min = {-h, -h, -h};
    q.bounds_max = {h, h, h};
    a::Model model;
    model.meshes = {a::MeshData{"Box", {q}}};
    JAGE_CHECK(p::create_directories(p::join(root, "assets/models")) && p::write_file(p::join(root, "assets/models/crate.glb"), a::save_glb(model)));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan(a::ScanMode::Verify);
    JAGE_CHECK(db.save());
    for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:Box") return sub.id.str();
    return {};
}
}  // namespace

JAGE_TEST(streaming, a_server_keeps_a_chunk_asset_also_named_by_a_development_scene) {
    const jage::test::TempDir tmp("server-chunk-use");
    sc::WorldReport world;
    const auto root = world_project(p::join(tmp.path(), "project"), world);
    std::string error;
    sc::Project project;
    JAGE_CHECK(project.open(root, error) && project.add_document("preview", "scene", false, false, &error));
    for (auto& entry : project.documents()) if (entry.name == "preview") {
        entry.ship = false;
        entry.ship_development = true;
    }
    JAGE_CHECK(project.save(error));
    const auto preview = p::join(root, "scenes/preview");
    const auto chunk = scene_dir(project, "world/001_000");
    JAGE_CHECK(p::create_directories(preview) && p::create_directories(p::join(root, "assets")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/shared.bytes"), "shared"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/preview.bytes"), "preview"));
    JAGE_CHECK(p::write_text(p::join(preview, "references.json"), R"(["shared.bytes","preview.bytes"])"));
    JAGE_CHECK(p::write_text(p::join(chunk, "references.json"), R"(["shared.bytes"])"));
    b::testing::list_sources(root);
    const auto out = p::join(tmp.path(), "out");
    const auto built = build(root, runtime_at(p::join(tmp.path(), "runtime")), out, true);
    if (built.build_id.empty()) return;
    const auto manifest = manifest_of(out);
    JAGE_CHECK(listed(manifest, "assets/shared.bytes") && !listed(manifest, "assets/preview.bytes"));
    b::ChunkIndex index;
    JAGE_CHECK(b::index_build(out, 0, index, error));
    const auto release = b::index_json(index);
    JAGE_CHECK(std::ranges::any_of(release.find("content")->as_array(), [](const auto& entry) {
        return entry.find("path")->as_string() == "assets/shared.bytes" && entry.find("block") && entry.find("block")->as_int() > 0;
    }));
}

// Bug: a package's key did not hold what its colliders' meshes hold, so a replaced model kept its old collision shape in every later run.
JAGE_TEST(streaming, a_replaced_model_bakes_the_chunks_whose_colliders_use_it_again_and_no_other) {
    namespace st = jage::streaming;
    const jage::test::TempDir dir("streaming-collider-mesh");
    sc::WorldReport report;
    world_project(dir.path(), report);
    const std::string mesh = box_model(dir.path(), 2);
    JAGE_CHECK(!mesh.empty());
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(dir.path(), error));
    const std::string chunk = scene_dir(project, "world/001_000");
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(chunk, issues));
    sc::Entity& crate = doc.create("Crate", {});
    crate.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(96.0), j::Value(2.0), j::Value(32.0)})}});
    crate.components["Collider"] = j::Value(j::Object{{"shape", j::Value("Mesh")}, {"mesh", j::Value(mesh)}});
    JAGE_CHECK(doc.save(chunk, issues, false));
    const auto package = [&](st::PackageTarget target, const char* key) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", target, key), bytes));
        return bytes;
    };
    for (const st::PackageTarget target : {st::PackageTarget::Server, st::PackageTarget::Client}) {
        JAGE_CHECK(box_model(dir.path(), 2) == mesh);
        st::PackResult first, again, replaced;
        const bool packed = st::pack_world(project, "world", target, 2, first, error) && st::pack_world(project, "world", target, 2, again, error);
        if (!packed) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(packed && first.baked == 4 && again.baked == 0 && again.reused == 4);
        const std::vector<std::uint8_t> with = package(target, "001_000"), without = package(target, "000_000");
        JAGE_CHECK(box_model(dir.path(), 6) == mesh && st::pack_world(project, "world", target, 2, replaced, error));
        std::printf("    %s: %u baked again, %u reused\n", target == st::PackageTarget::Server ? "server" : "client", replaced.baked, replaced.reused);
        JAGE_CHECK(replaced.baked == 1 && replaced.reused == 3 && package(target, "001_000") != with && package(target, "000_000") == without);
    }
}

namespace {
// A model whose one primitive has these points and corners, imported as `name`.glb; the id of its mesh, empty when it has none.
std::string thin_model(const std::string& root, const std::string& name, const std::vector<jage::assets::Vec3>& points, std::vector<std::uint32_t> corners) {
    namespace a = jage::assets;
    a::MeshPrimitive q;
    q.name = name;
    for (const jage::assets::Vec3& v : points) { q.positions.push_back(v); q.normals.push_back({0, 1, 0}); q.uv0.push_back({0, 0}); }
    q.indices = std::move(corners);
    q.bounds_max = {4, 0, 0};
    a::Model model;
    model.meshes = {a::MeshData{name, {q}}};
    JAGE_CHECK(p::create_directories(p::join(root, "assets/models")) && p::write_file(p::join(root, "assets/models/" + name + ".glb"), a::save_glb(model)));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan(a::ScanMode::Verify);
    JAGE_CHECK(db.save());
    for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:" + name) return sub.id.str();
    return {};
}
}  // namespace

// A plant asks for its mesh with the levels its table names: a chain of its own the build ships, so a built game derives none.
JAGE_TEST(streaming, a_built_game_holds_the_levels_its_worlds_plants_draw) {
    namespace a = jage::assets;
    namespace vg = jage::vegetation;
    const jage::test::TempDir dir("streaming-plant-levels");
    const std::string root = p::join(dir.path(), "project"), out = p::join(dir.path(), "out");
    sc::WorldReport report;
    world_project(root, report);
    std::vector<a::Vec3> points;
    std::vector<std::uint32_t> corners;
    for (std::uint32_t y = 0; y <= 20; ++y) for (std::uint32_t x = 0; x <= 20; ++x) points.push_back({static_cast<float>(x) * 0.2f, static_cast<float>((x * 7 + y * 3) % 5) * 0.02f, static_cast<float>(y) * 0.2f});
    for (std::uint32_t y = 0; y < 20; ++y) for (std::uint32_t x = 0; x < 20; ++x) for (const std::uint32_t c : {0u, 21u, 1u, 1u, 21u, 22u}) corners.push_back(y * 21 + x + c);
    const std::string mesh = thin_model(root, "fern", points, corners);
    JAGE_CHECK(!mesh.empty());
    vg::VegetationTable t;
    vg::VegetationClass k;
    k.material.id = report.materials.empty() ? 1 : report.materials.front();
    t.classes = {k};
    vg::VegetationPlant one, two;
    one.mesh.id = two.mesh.id = a::AssetId::parse(mesh).value;
    one.reach = two.reach = 50;  // 15/16 of the world's 64 m chunks allow 60 m
    two.levels = 2;
    t.plants = {one, two};
    vg::VegetationCover c;
    c.places = 2;
    c.plants[0] = 0;
    c.plants[1] = 1;
    c.shares[0] = c.shares[1] = 0.5f;
    t.covers = {c};
    sc::Project project;
    sc::Document world;
    std::vector<sc::Issue> issues;
    std::string error;
    JAGE_CHECK(project.open(root, error));
    const std::string folder = scene_dir(project, "world");
    JAGE_CHECK(p::create_directories(p::join(folder, "vegetation")) && p::write_text(p::join(folder, "vegetation/ferns.vegtable.json"), j::write(vg::table_to_json(t))) && world.load(folder, issues));
    world.set_vegetation_table("vegetation/ferns.vegtable.json");
    JAGE_CHECK(world.save(issues));
    (void)build(root, runtime_at(p::join(dir.path(), "runtime")), out, false);
    b::Content content;
    JAGE_CHECK(content.open(out, b::trusted_manifest_key(), error));
    const std::string mounted = p::join(b::layout_directory(out), "content");
    content.mount(mounted);
    a::Database db(mounted);
    JAGE_CHECK(db.open());
    a::MeshPrimitive prim;
    jage::core::Sha256 hash;
    JAGE_CHECK(a::load_model_primitive(db, a::AssetId::parse(mesh), prim, hash, error));
    const bool whole = a::mesh_derived(db.derivations(), hash, prim.name, a::MeshTarget{}), plants = a::mesh_derived(db.derivations(), hash, prim.name, a::MeshTarget::with_levels(2));
    std::printf("    the built game holds the default chain: %d, the plants' of 2 levels: %d\n", whole ? 1 : 0, plants ? 1 : 0);
    JAGE_CHECK(whole && plants);
}

// A built game's streamer asks the packs for what its next assets read together, a block's parts in few reads and each part once.
JAGE_TEST(streaming, the_streamer_of_a_built_game_reads_a_chunks_blocks_in_few_reads) {
    namespace a = jage::assets;
    namespace rn = jage::renderer;
    auto device = jage::test::try_create_native_device("streamed-blocks", true);
    if (!jage::test::require_graphics_device(device != nullptr, "a built world's blocks")) return;
    const jage::test::TempDir dir("streaming-blocks");
    const std::string root = p::join(dir.path(), "project"), out = p::join(dir.path(), "out");
    constexpr std::size_t kPictures = 24;
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 1;
    spec.cell = 64;
    spec.entities = spec.colliders = sc::Distribution{1, 1, 1, 1, 1};
    spec.render = {JAGE_BUILD_FIXTURES "/meshopt_plain.glb"};
    spec.render_copies = 1;
    for (std::size_t i = 0; i < kPictures; ++i) {
        a::Image img;
        img.width = img.height = 128;
        img.format = a::PixelFormat::RGBA8;
        img.pixels.resize(128 * 128 * 4);
        std::uint32_t noise = static_cast<std::uint32_t>(i) * 7919 + 1;
        for (std::uint8_t& b8 : img.pixels) { noise = noise * 1664525u + 1013904223u; b8 = static_cast<std::uint8_t>(noise >> 24); }
        const std::string file = p::join(dir.path(), "picture_" + std::to_string(i) + ".png");
        JAGE_CHECK(p::write_file(file, a::encode_png(img)));
        spec.render.push_back(file);
    }
    sc::WorldReport report;
    std::string error;
    sc::Project project;
    const bool made = sc::generate_synthetic_world(root, spec, report, error) && project.open(root, error);
    if (!made) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(made && report.materials.size() == kPictures);
    if (!made) return;
    JAGE_CHECK(b::set_app_setting(project.settings(), "bundle_identifier", j::Value("de.silentfuture.jage-test.synthetic-world"), error) && project.save(error));
    b::testing::list_sources(root);
    if (build(root, runtime_at(p::join(dir.path(), "runtime")), out, false).build_id.empty()) return;
    b::Content content;
    JAGE_CHECK(content.open(out, b::trusted_manifest_key(), error));
    const std::string mounted = p::join(b::layout_directory(out), "content");
    content.mount(mounted);
    std::mutex mutex;
    std::vector<b::StartRead> asked;
    b::detail::set_read_ahead_hook([&](const b::StartRead& r) { const std::lock_guard lock(mutex); asked.push_back(r); });
    {
        const bool jobs_here = !jage::jobs::started();
        if (jobs_here) jage::jobs::start();
        sc::Project game;
        rn::Renderer renderer(*device);
        JAGE_CHECK(game.open(mounted, error) && renderer.init(error));
        rn::StreamedAssets sa(renderer, game);
        JAGE_CHECK(sa.start(error));
        std::vector<std::uint64_t> ids = report.materials;
        ids.insert(ids.end(), report.meshes.begin(), report.meshes.end());
        std::ranges::sort(ids);  // as a chunk's package holds them
        std::int64_t first_ns = 0;
        const std::int64_t began = p::monotonic_ns();
        sa.want(1, ids);
        for (const jage::test::HangDeadline deadline; !sa.ready(1) && deadline.open(); p::sleep_ns(50'000)) {
            sa.upload();
            if (first_ns == 0 && sa.counters().textures_loaded != 0) first_ns = p::monotonic_ns() - began;
        }
        const double stands_ms = static_cast<double>(p::monotonic_ns() - began) / 1e6;
        const rn::StreamedAssetCounters c = sa.counters();
        JAGE_CHECK(sa.ready(1) && c.failed == 0 && c.bound == ids.size());
        std::vector<b::StartRead> streamed;
        { const std::lock_guard lock(mutex); streamed = std::exchange(asked, {}); }
        const std::size_t reads = streamed.size();
        std::uint64_t bytes = 0;
        for (const b::StartRead& r : streamed) bytes += r.size;
        std::printf("    %zu assets and %llu pictures in %zu reads of %llu KiB, the first picture after %.2f ms, the chunk after %.2f ms\n", ids.size(),
                    static_cast<unsigned long long>(c.textures_read), reads, static_cast<unsigned long long>(bytes >> 10), static_cast<double>(first_ns) / 1e6, stands_ms);
        // two pictures at once and then by halves, each ask in one or two reads: one for every part would be 50
        JAGE_CHECK(c.textures_read == kPictures && reads != 0 && reads <= kPictures * 2 / 3);
        // the documents and the model's file went in one ask: the reads of one call with all of them are among these
        a::Database db(mounted);
        JAGE_CHECK(db.open());
        std::vector<std::string> files;
        for (const std::uint64_t id : ids) {
            std::shared_ptr<const a::AssetRecord> rec = db.find(a::AssetId{id});
            if (rec == nullptr) rec = db.find_subasset_owner(a::AssetId{id});
            if (rec != nullptr) files.push_back(db.checked_file(rec->path));
        }
        std::vector<std::uint64_t> sizes(files.size());
        JAGE_CHECK(files.size() == ids.size() && p::read_ahead_files(files, std::uint64_t{8} << 20, sizes) == files.size());
        std::vector<b::StartRead> together;
        { const std::lock_guard lock(mutex); together = std::exchange(asked, {}); }
        JAGE_CHECK(!together.empty() && std::ranges::all_of(together, [&](const b::StartRead& read) { return std::ranges::find(streamed, read) != streamed.end(); }));
        if (jobs_here) jage::jobs::stop();
    }
    b::detail::set_read_ahead_hook(nullptr);
    p::unmount(mounted);
}

// Bug: one collider without a usable triangle failed its chunk's bake, and with it the whole world.
JAGE_TEST(streaming, colliders_that_do_not_bake_are_left_out_of_a_packed_world_and_listed_by_a_build) {
    namespace st = jage::streaming;
    const jage::test::TempDir dir("streaming-left-out");
    sc::WorldReport report;
    world_project(dir.path(), report);
    const std::string good = box_model(dir.path(), 2);
    const std::string line = thin_model(dir.path(), "Line", {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {4, 0, 0}}, {0, 1, 2, 1, 2, 3});
    const std::string empty = thin_model(dir.path(), "Empty", {{0, 0, 0}, {1, 0, 0}}, {});
    JAGE_CHECK(!good.empty() && !line.empty() && empty.empty());  // the import keeps no mesh without a corner
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(dir.path(), error));
    const std::string chunk = scene_dir(project, "world/001_000");
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(chunk, issues));
    const std::pair<const char*, std::string> wanted[] = {{"Good crate", good}, {"Line crate", line}, {"Empty crate", empty}, {"Lost crate", "00000000deadbeef"}};
    std::vector<std::uint64_t> ids;
    for (const auto& [name, mesh] : wanted) {
        sc::Entity& e = doc.create(name, {});
        e.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(70.0 + 6.0 * static_cast<double>(ids.size())), j::Value(2.0), j::Value(32.0)})}});
        e.components["Collider"] = j::Value(j::Object{{"shape", j::Value("Mesh")}, {"mesh", j::Value(mesh)}});
        ids.push_back(e.stable);
    }
    JAGE_CHECK(doc.save(chunk, issues, false));
    for (const st::PackageTarget target : {st::PackageTarget::Server, st::PackageTarget::Client}) {
        st::PackResult first, again;
        const bool packed = st::pack_world(project, "world", target, 2, first, error);
        if (!packed) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(packed && first.baked == 4);
        if (!packed) continue;
        for (const st::LeftOut& l : first.left_out) std::printf("    %s\n", l.text().c_str());
        JAGE_CHECK(first.left_out.size() == 3 && std::ranges::all_of(first.left_out, [&](const st::LeftOut& l) { return l.chunk == "001_000" && l.part == "Collider" && !l.reason.empty() && std::ranges::find(ids, l.stable) != ids.end(); }));
        // said again at every pack until it is repaired
        JAGE_CHECK(st::pack_world(project, "world", target, 2, again, error) && again.baked == 1 && again.reused == 3 && again.left_out.size() == 3);
        if (target == st::PackageTarget::Client) continue;
        std::vector<std::uint8_t> bytes;
        st::ServerPackage package;
        JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", target, "001_000"), bytes) && st::decode_server_package(bytes, package, error));
        JAGE_CHECK(package.find(ids[0]) != nullptr && package.find(ids[1]) == nullptr && package.find(ids[2]) == nullptr && package.find(ids[3]) == nullptr);
    }
    const std::string runtime = runtime_at(p::join(dir.path(), "runtime"));
    for (const bool server : {false, true}) {
        b::BuildOptions o;
        o.project = dir.path();
        o.platform = b::host_platform();
        o.out = p::join(dir.path(), server ? "out-server" : "out-client");
        o.runtime = runtime;
        o.server = server;
        b::BuildResult r;
        const bool built = b::build_project(o, r, error);
        std::printf("    build: %s\n", error.c_str());
        JAGE_CHECK(!built && error.find("\"Line crate\"") != std::string::npos && error.find("\"Empty crate\"") != std::string::npos && error.find("\"Lost crate\"") != std::string::npos);
        JAGE_CHECK(error.find("Good crate") == std::string::npos);
    }
    sc::Document kept;
    JAGE_CHECK(kept.load(chunk, issues));
    std::size_t colliders = 0;
    for (const sc::LocalId id : kept.all()) if (std::ranges::find(ids, kept.find(id)->stable) != ids.end() && kept.find(id)->components.contains("Collider")) ++colliders;
    JAGE_CHECK(colliders == 4);
}

// Whatever one object holds that no bake takes leaves only that object or its part out; the chunk and the world stay.
JAGE_TEST(streaming, no_broken_object_keeps_a_world_from_packing_and_a_build_lists_them_all) {
    namespace st = jage::streaming;
    const jage::test::TempDir dir("streaming-broken-objects");
    sc::WorldReport report;
    world_project(dir.path(), report);
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(dir.path(), error));
    const std::string chunk = scene_dir(project, "world/001_000");
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(chunk, issues));
    const auto value = [](std::string_view text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; };
    const auto make = [&](const char* name) -> sc::Entity& {
        sc::Entity& e = doc.create(name, {});
        e.components["Transform"] = value(R"({"position": [96.0, 2.0, 32.0]})");
        return e;
    };
    const std::uint64_t whole = make("Whole").stable;
    doc.find(doc.roots().back())->components["Collider"] = value(R"({"shape": "Box"})");
    make("Unknown component").components["NobodyWroteThis"] = value(R"({"value": 1})");
    make("Bad value").components["Collider"] = value(R"({"shape": 7, "size": "wide"})");
    make("Lost local reference").components["Joint"] = value(R"({"kind": "Fixed", "body_a": "zzzzzz"})");
    make("Lost world reference").components["Joint"] = value(R"({"kind": "Fixed", "body_a": "8000000000000001"})");
    sc::Entity& singular = make("Singular");
    singular.components["AffineTransform"] = value(R"({"matrix": [0, 0, 0, 0, 0, 0, 0, 0, 0, 90, 2, 30]})");
    singular.components["MeshRenderer"] = value("{}");
    sc::Entity& instance = make("Lost prefab");
    instance.prefab = std::make_unique<sc::PrefabInstance>();
    instance.prefab->path = "prefabs/nowhere";
    JAGE_CHECK(doc.save(chunk, issues, false));
    // two objects of one name are two entries, and an object without a name or without an id keeps no world shut
    std::set<std::uint64_t> trees;
    for (int i = 0; i < 2; ++i) trees.insert(make("Tree").stable);
    for (const sc::LocalId id : doc.all()) if (doc.find(id)->name == "Tree") doc.find(id)->components["Collider"] = value(R"({"shape": "Box", "size": "wide"})");
    const std::uint64_t unnamed = make("").stable;
    doc.find(doc.roots().back())->components["Joint"] = value(R"({"kind": "Fixed", "body_a": "yyyyyy"})");
    JAGE_CHECK(doc.save(chunk, issues, false) && p::write_text(p::join(chunk, "objects/noid.json"), "{\"name\": \"No id\", \"components\": {}}\n"));
    // an object file that is no JSON, listed by the chunk
    const std::string torn = p::join(chunk, "objects/" + doc.roots().front().str() + ".json");
    std::string before;
    JAGE_CHECK(p::read_text(torn, before) && p::write_text(torn, before.substr(0, before.size() / 2)));
    const char* names[] = {"Unknown component", "Bad value", "Lost local reference", "Lost world reference", "Singular", "Lost prefab"};
    for (const st::PackageTarget target : {st::PackageTarget::Server, st::PackageTarget::Client}) {
        st::PackResult r;
        const bool packed = st::pack_world(project, "world", target, 2, r, error);
        if (!packed) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(packed);
        if (!packed) continue;
        for (const st::LeftOut& l : r.left_out) std::printf("    %s\n", l.text().c_str());
        for (const char* name : names) JAGE_CHECK(std::ranges::any_of(r.left_out, [&](const st::LeftOut& l) { return l.entity == name && l.chunk == "001_000" && !l.reason.empty(); }));
        std::set<std::string> objects;
        std::set<std::uint64_t> stables;
        for (const st::LeftOut& l : r.left_out) { objects.insert(l.entity); stables.insert(l.stable); }
        JAGE_CHECK(std::ranges::includes(stables, trees) && stables.contains(unnamed));
        JAGE_CHECK(objects.size() == std::size(names) + 3);  // the torn file, "Tree" and ""
        if (target == st::PackageTarget::Client) continue;
        std::vector<std::uint8_t> bytes;
        st::ServerPackage package;
        JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", target, "001_000"), bytes) && st::decode_server_package(bytes, package, error) && package.find(whole) != nullptr);
    }
    const std::string runtime = runtime_at(p::join(dir.path(), "runtime"));
    b::BuildOptions o;
    o.project = dir.path();
    o.platform = b::host_platform();
    o.out = p::join(dir.path(), "out");
    o.runtime = runtime;
    o.server = true;
    b::BuildResult r;
    JAGE_CHECK(!b::build_project(o, r, error));
    std::printf("    build: %s\n", error.c_str());
    for (const char* name : names) JAGE_CHECK(error.find("\"" + std::string(name) + "\"") != std::string::npos);
    JAGE_CHECK(error.starts_with("the chunks do not bake whole:") && error.contains("scene.empty_dead_names"));
    // a load names the file that does not read, which is what the editor's save asks about; a save keeps all the other broken data
    sc::Document kept;
    issues.clear();
    JAGE_CHECK(kept.load(chunk, issues) && kept.unread().size() == 2);
    JAGE_CHECK(p::write_text(torn, before));
    issues.clear();
    JAGE_CHECK(kept.load(chunk, issues) && kept.unread().size() == 1);
    kept.create("New", {});
    JAGE_CHECK(kept.save(chunk, issues, false));
    sc::Document again;
    issues.clear();
    JAGE_CHECK(again.load(chunk, issues));
    std::size_t found = 0;
    for (const sc::LocalId id : again.all()) {
        const sc::Entity* e = again.find(id);
        found += e->components.contains("NobodyWroteThis") || (e->name == "Bad value" && e->components.contains("Collider") && e->components.at("Collider").find("size")->as_string() == "wide") || (e->prefab != nullptr && e->prefab->path == "prefabs/nowhere") || e->components.contains("AffineTransform") ? 1 : 0;
    }
    JAGE_CHECK(found == 4);
}

// A component whose row fits no chunk.
struct RowOfTwentyKib { float v[5120] = {}; };
JAGE_COMPONENT(RowOfTwentyKib, 1) { b.internal(); JAGE_FIELD(v); }

namespace {
// The Errors of one subsystem while it lives, from any thread.
struct Errors {
    std::mutex mutex;
    std::vector<std::string> lines;
    jage::core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
    Errors() {
        before = jage::core::diagnostic_sink(&before_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* self = static_cast<Errors*>(u);
            if (d.severity != jage::core::Severity::Error || d.subsystem != "streaming") return;
            const std::lock_guard<std::mutex> lock(self->mutex);
            self->lines.emplace_back(d.message);
        }, this);
    }
    ~Errors() { jage::core::set_diagnostic_sink(before, before_user); }
    Errors(const Errors&) = delete;
    Errors& operator=(const Errors&) = delete;
};

j::Value json_of(std::string_view text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; }

sc::Entity& placed(sc::Document& doc, const char* name, const char* transform) {
    sc::Entity& e = doc.create(name, {});
    e.components["Transform"] = json_of(transform);
    return e;
}
}  // namespace

// A row over 16 KiB, a joint without its body, a moving body whose mesh builds nothing: each leaves only itself out, by name.
JAGE_TEST(streaming, a_row_too_large_a_joint_without_its_body_and_a_moving_collider_without_a_shape_are_left_out_by_name) {
    namespace st = jage::streaming;
    const jage::test::TempDir dir("streaming-left-out-rows");
    sc::WorldReport report;
    world_project(dir.path(), report);
    const std::string line = thin_model(dir.path(), "Line", {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {4, 0, 0}}, {0, 1, 2, 1, 2, 3});
    sc::Project project;
    std::string error;
    JAGE_CHECK(!line.empty() && project.open(dir.path(), error));
    const std::string chunk = scene_dir(project, "world/001_000");
    constexpr const char* kAt = R"({"position": [96.0, 2.0, 32.0]})";
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(chunk, issues));
    sc::Entity& huge = placed(doc, "Huge", kAt);
    huge.components["RowOfTwentyKib"] = json_of("{}");
    const std::string huge_id = huge.id.str();
    const std::uint64_t whole = placed(doc, "Whole", kAt).stable;
    doc.find(doc.roots().back())->components["Collider"] = json_of(R"({"shape": "Box"})");
    const std::uint64_t held = placed(doc, "Held", kAt).stable;
    doc.find(doc.roots().back())->components["RigidBody"] = json_of("{}");
    doc.find(doc.roots().back())->components["Joint"] = json_of("{\"kind\": \"Fixed\", \"body_b\": \"" + huge_id + "\"}");
    sc::Entity& moving = placed(doc, "Moving line", kAt);
    moving.components["RigidBody"] = json_of("{}");
    moving.components["Collider"] = json_of("{\"shape\": \"Convex\", \"mesh\": \"" + line + "\"}");
    sc::Entity& lost = placed(doc, "Moving lost", kAt);
    lost.components["RigidBody"] = json_of("{}");
    lost.components["Collider"] = json_of(R"({"shape": "Convex", "mesh": "00000000deadbeef"})");
    const std::uint64_t bodies[] = {moving.stable, lost.stable};
    JAGE_CHECK(doc.save(chunk, issues, false));
    st::PackResult r;
    const bool packed = st::pack_world(project, "world", st::PackageTarget::Server, 2, r, error);
    if (!packed) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(packed);
    if (!packed) return;
    for (const st::LeftOut& l : r.left_out) std::printf("    %s\n", l.text().c_str());
    const auto named = [&](const char* name, std::string_view part) { return std::ranges::count_if(r.left_out, [&](const st::LeftOut& l) { return l.entity == name && l.part == part && l.chunk == "001_000" && !l.reason.empty(); }); };
    JAGE_CHECK(named("Huge", "") == 1 && named("Held", "Joint") == 1 && named("Moving line", "Collider") == 1 && named("Moving lost", "Collider") == 1 && r.left_out.size() == 4);
    std::vector<std::uint8_t> bytes;
    st::ServerPackage package;
    JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, "001_000"), bytes) && st::decode_server_package(bytes, package, error));
    JAGE_CHECK(package.find(whole) != nullptr);
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> rows;
    JAGE_CHECK(st::commit_server_package(world, package, rows, error));
    const jage::ecs::TypeId joint = jage::schema::find_type("Joint")->hash, collider = jage::schema::find_type("Collider")->hash;
    const jage::ecs::Entity body = jage::ecs::find_stable(world, held);
    JAGE_CHECK(body.valid() && !world.has(body, joint));
    for (const std::uint64_t id : bodies) JAGE_CHECK(jage::ecs::find_stable(world, id).valid() && !world.has(jage::ecs::find_stable(world, id), collider));
}

// A reference into another chunk is empty whichever of the two loads first; one id in two chunks is named and both objects stay.
JAGE_TEST(streaming, a_reference_into_another_chunk_is_empty_in_either_load_order_and_an_id_held_twice_keeps_both_objects) {
    namespace st = jage::streaming;
    const jage::test::TempDir dir("streaming-far-reference");
    sc::WorldReport report;
    world_project(dir.path(), report);
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(dir.path(), error));
    const std::string b_dir = scene_dir(project, "world/001_000"), a_dir = scene_dir(project, "world/000_000");
    sc::Document a, b;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(a.load(a_dir, issues) && b.load(b_dir, issues));
    sc::Entity& body = placed(a, "Far body", R"({"position": [32.0, 2.0, 32.0]})");
    body.components["RigidBody"] = json_of("{}");
    const std::uint64_t target = body.stable;
    sc::Entity& follower = placed(b, "Follower", R"({"position": [96.0, 2.0, 32.0]})");
    follower.components["RigidBody"] = json_of("{}");
    follower.components["FollowCamera"] = json_of("{\"target\": \"" + sc::stable_ref_text(target) + "\"}");
    follower.components["Joint"] = json_of("{\"kind\": \"Fixed\", \"body_b\": \"" + sc::stable_ref_text(target) + "\"}");
    const std::uint64_t from = follower.stable;
    sc::Entity& first = placed(a, "Twin", R"({"position": [30.0, 2.0, 30.0]})");
    first.components["RigidBody"] = json_of("{}");
    const std::uint64_t twin = first.stable;
    b.create("Twin", {}, {}, twin).components = first.components;
    b.find(b.roots().back())->components["Transform"] = json_of(R"({"position": [98.0, 2.0, 32.0]})");
    JAGE_CHECK(a.save(a_dir, issues, false) && b.save(b_dir, issues, false));
    st::PackResult r;
    const bool packed = st::pack_world(project, "world", st::PackageTarget::Server, 2, r, error);
    if (!packed) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(packed);
    if (!packed) return;
    for (const st::LeftOut& l : r.left_out) std::printf("    %s\n", l.text().c_str());
    JAGE_CHECK(std::ranges::any_of(r.left_out, [&](const st::LeftOut& l) { return l.stable == from; }) && std::ranges::any_of(r.left_out, [&](const st::LeftOut& l) { return l.stable == twin && l.kept; }));
    const jage::schema::Type* camera = jage::schema::find_type("FollowCamera");
    std::uint32_t offset = 0;
    for (const jage::schema::Field& field : camera->fields) if (field.name == "target") offset = field.offset;
    for (const bool target_first : {true, false}) {
        jage::ecs::World world;
        for (const char* key : {target_first ? "000_000" : "001_000", target_first ? "001_000" : "000_000"}) {
            std::vector<std::uint8_t> bytes;
            st::ServerPackage package;
            std::vector<jage::ecs::Entity> rows;
            JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", st::PackageTarget::Server, key), bytes) && st::decode_server_package(bytes, package, error) && st::commit_server_package(world, package, rows, error));
        }
        const jage::ecs::Entity e = jage::ecs::find_stable(world, from);
        JAGE_CHECK(e.valid() && jage::ecs::find_stable(world, target).valid());
        if (!e.valid()) continue;
        jage::schema::EntityRef ref{1};
        if (const void* row = world.get_read(e, camera->hash); row != nullptr) std::memcpy(&ref, static_cast<const std::uint8_t*>(row) + offset, sizeof ref);
        std::printf("    %s first: target %llu, joint %d\n", target_first ? "the target's chunk" : "the follower's chunk", static_cast<unsigned long long>(ref.id), world.has(e, jage::schema::find_type("Joint")->hash));
        JAGE_CHECK(ref.id == 0 && !world.has(e, jage::schema::find_type("Joint")->hash));
        std::size_t twins = 0;
        jage::ecs::Query ids(world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::ecs::StableId>()}, {}, {}, {}, false});
        ids.each_chunk([&](jage::ecs::ChunkView& v) { for (std::uint32_t i = 0; i < v.count; ++i) twins += v.get_read<jage::ecs::StableId>()[i].value == twin ? 1u : 0u; });
        JAGE_CHECK(twins == 2);
    }
}

// Thousands of broken objects write one line per type and reason. The result keeps every one that lost a part, and counts those with a component no code knows.
JAGE_TEST(streaming, ten_thousand_broken_objects_are_two_lines_and_a_full_list) {
    namespace st = jage::streaming;
    const jage::test::TempDir dir("streaming-many-broken", false);
    sc::WorldReport report;
    world_project(dir.path(), report);
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(dir.path(), error));
    const std::string chunk = scene_dir(project, "world/001_000");
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(chunk, issues));
    constexpr std::size_t kBroken = 10'000;
    for (std::size_t i = 0; i < kBroken; ++i) {
        sc::Entity& e = placed(doc, "Rock", R"({"position": [96.0, 2.0, 32.0]})");
        if (i % 2 == 0) e.components["Collider"] = json_of(R"({"shape": "Mesh", "mesh": "00000000deadbeef"})");
        else e.components["NobodyWroteThis"] = json_of("{}");
    }
    JAGE_CHECK(doc.save(chunk, issues, false));
    for (const st::PackageTarget target : {st::PackageTarget::Server, st::PackageTarget::Client}) {
        const Errors errors;
        st::PackResult r;
        const std::int64_t t0 = p::monotonic_ns();
        const bool packed = st::pack_world(project, "world", target, 2, r, error);
        std::printf("    %s: %zu left out in %zu lines, packed in %.2f s\n", target == st::PackageTarget::Server ? "server" : "client", r.left_out.size(), errors.lines.size(), static_cast<double>(p::monotonic_ns() - t0) / 1e9);
        std::size_t objects = 0;
        for (const st::LeftOut& o : r.left_out) objects += std::max<std::size_t>(1, o.objects);
        JAGE_CHECK(packed && r.left_out.size() == kBroken / 2 + 1 && objects == kBroken && errors.lines.size() == 2);
        std::size_t colliders = 0, unknown = 0;
        for (const std::string& l : errors.lines) {
            std::printf("    %s\n", l.c_str());
            JAGE_CHECK(l.contains("object \"Rock\" ("));
            colliders += l.contains("its Collider is left out") && l.contains("5000 objects in all") ? 1u : 0u;
            unknown += l.contains("unknown component NobodyWroteThis on this and 4999 more objects") ? 1u : 0u;
        }
        JAGE_CHECK(colliders == 1 && unknown == 1);
    }
}

// Bug: a field of a newer engine left its object out of a build's world, and an edit of the object threw the field away.
JAGE_TEST(streaming, a_field_no_code_declares_keeps_its_object_in_the_packages_and_the_build) {
    namespace st = jage::streaming;
    const jage::test::TempDir dir("streaming-unknown-field");
    sc::WorldReport report;
    const std::string root = world_project(dir.path(), report);
    sc::Project project;
    std::string error;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(project.open(root, error) && project.add_document("Crate", "prefab"));
    {
        sc::Document prefab;
        prefab.set_name("Crate");
        prefab.set_prefab(true);
        sc::Entity& e = placed(prefab, "Crate", R"({"position": [0, 0, 0]})");
        e.components["Collider"] = json_of(R"({"shape": "Box"})");
        JAGE_CHECK(project.save_document("Crate", prefab, issues, error) && project.save(error));
    }
    const std::string chunk = scene_dir(project, "world/001_000");
    sc::Document doc;
    JAGE_CHECK(doc.load(chunk, issues));
    sc::Entity& rock = placed(doc, "Rock", R"({"position": [96.0, 2.0, 32.0], "wobble": [1, {"deep": true}]})");
    rock.components["Collider"] = json_of(R"({"shape": "Box", "softness": 0.5})");
    const std::uint64_t whole = rock.stable;
    const std::string file = p::join(chunk, "objects/" + rock.id.str() + ".json");
    sc::Entity& crate = placed(doc, "Crate 1", R"({"position": [90.0, 2.0, 32.0]})");
    crate.prefab = std::make_unique<sc::PrefabInstance>();
    crate.prefab->path = project.document("Crate")->path;
    crate.prefab->overrides.push_back(sc::Override{"Collider/softness", j::Value(0.25)});
    JAGE_CHECK(doc.save(chunk, issues, false));
    std::string before, after;
    JAGE_CHECK(p::read_text(file, before));
    std::vector<std::string> said;
    void* user = nullptr;
    const jage::core::DiagnosticSink sink = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) { if (d.message.find("unknown field") != std::string_view::npos) static_cast<std::vector<std::string>*>(to)->emplace_back(d.message); }, &said);
    for (const st::PackageTarget target : {st::PackageTarget::Server, st::PackageTarget::Client}) {
        said.clear();
        st::PackResult r;
        const bool packed = st::pack_world(project, "world", target, 1, r, error);
        for (const std::string& l : said) std::printf("    %s\n", l.c_str());
        JAGE_CHECK(packed && r.left_out.empty() && said.size() == 2 && std::ranges::any_of(said, [&](const std::string& l) { return l.contains("on this and 1 more object") && l.contains("objects/"); }));
        for (const char* field : {"component Collider field softness", "component Transform field wobble"}) JAGE_CHECK(std::ranges::any_of(said, [&](const std::string& l) { return l.contains(field) && l.contains("chunks/001_000"); }));
        if (target == st::PackageTarget::Client) continue;
        std::vector<std::uint8_t> bytes;
        st::ServerPackage package;
        JAGE_CHECK(p::read_file(st::packed_package_path(project, "world", target, "001_000"), bytes) && st::decode_server_package(bytes, package, error) && package.find(whole) != nullptr);
    }
    said.clear();
    (void)build(root, runtime_at(p::join(dir.path(), "runtime")), p::join(dir.path(), "out"), true);
    jage::core::set_diagnostic_sink(sink, user);
    JAGE_CHECK(said.size() == 2 && p::read_text(file, after) && after == before);
}

// The client's bake fails with its own reason, not with the first thing the load reported.
JAGE_TEST(streaming, a_client_bake_that_fails_names_its_own_reason_first) {
    namespace st = jage::streaming;
    const jage::test::TempDir dir("streaming-client-reason");
    sc::WorldReport report;
    world_project(dir.path(), report);
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(dir.path(), error));
    const std::string chunk = scene_dir(project, "world/001_000");
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(chunk, issues));
    placed(doc, "Unknown", R"({"position": [96.0, 2.0, 32.0]})").components["NobodyWroteThis"] = json_of("{}");
    JAGE_CHECK(doc.save(chunk, issues, false) && p::write_text(p::join(chunk, sc::kTerrainFile), "no heights"));
    st::ChunkSlot slot;
    slot.x = 1;
    std::vector<std::uint8_t> bytes;
    st::ClientStats stats;
    issues.clear();
    JAGE_CHECK(!st::bake_client_chunk(project, chunk, slot, bytes, stats, issues));
    if (!issues.empty()) std::printf("    %s\n", issues.front().text().c_str());
    JAGE_CHECK(!issues.empty() && !issues.front().text().contains("NobodyWroteThis"));
}

namespace {
std::string g_torn;  // the chunk.json a bake's first mesh binding tears
bool tear_after_the_first_read(const sc::Project&, const sc::Document&, std::vector<std::string>&) {
    if (!g_torn.empty()) (void)p::write_text(std::exchange(g_torn, {}), "{");
    return true;
}
}  // namespace

// A chunk that reads once and not again, and a package that does not decode, say so instead of leaving the tiles without a word.
JAGE_TEST(streaming, a_chunk_that_changes_during_its_bake_and_a_package_that_does_not_decode_are_named) {
    namespace st = jage::streaming;
    const jage::test::TempDir dir("streaming-changed-during-bake");
    sc::WorldReport report;
    world_project(dir.path(), report);
    sc::Project project;
    std::string error;
    st::BuildResult built;
    st::WorldIndex index;
    JAGE_CHECK(project.open(dir.path(), error) && st::build_world_index(project, "world", {}, built, error) && st::WorldIndex::parse(built.bytes, index, error));
    const st::BakeWorld world(project, "world", index, built);
    g_torn = p::join(scene_dir(project, "world/000_000"), "chunk.json");
    JAGE_CHECK(p::exists(g_torn));
    st::set_bake_mesh_binder(&tear_after_the_first_read);
    error.clear();
    JAGE_CHECK(world.unit(0, error) == nullptr);
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(error.contains("changed during the bake"));
    const Errors errors;
    std::vector<st::NavigationEntry> tiles;
    const std::vector<std::vector<std::uint8_t>> packages{{}, std::vector<std::uint8_t>(64, 0x5a)};
    JAGE_CHECK(st::navigation_summary(packages, tiles, error) && tiles.empty());
    JAGE_CHECK(errors.lines.size() == 1 && errors.lines.front().contains("unit 1 adds no navigation tiles"));
}

// Server build ships chunk packages and version 5 index; move patches one chunk and index; missing package fails start.
JAGE_TEST(streaming, a_server_build_ships_one_package_per_chunk_and_patches_one_moved_object_as_its_package_and_the_index) {
    const jage::test::TempDir dir_tmp_1("build-streaming", false);
    const std::string& dir = dir_tmp_1.path();
    sc::WorldReport report;
    const std::string first = world_project(p::join(dir, "a/project"), report);
    const std::string runtime = runtime_at(p::join(dir, "runtime"));
    const b::BuildResult r1 = build(first, runtime, p::join(dir, "out1"), true);
    std::vector<std::string> stages;
    for (const b::BuildStage& s : r1.stages) stages.push_back(s.name);
    JAGE_CHECK(std::find(stages.begin(), stages.end(), "streaming") != stages.end());
    const j::Value m = manifest_of(p::join(dir, "out1"));
    const j::Value* worlds = m.find("worlds");
    JAGE_CHECK(worlds != nullptr && worlds->as_array().size() == 1);
    if (worlds != nullptr && !worlds->as_array().empty()) {
        const j::Value& w = worlds->as_array()[0];
        JAGE_CHECK(w.find("name")->as_string() == "world" && w.find("index")->as_string() == "streaming/world/world.jageworld" && w.find("target")->as_string() == "server");
    }
    std::vector<std::string> keys;
    for (std::uint32_t k = 0; k < 4; ++k) keys.push_back(sc::WorldGrid{}.key_of(k % 2, k / 2));
    for (const std::string& key : keys) JAGE_CHECK(listed(m, "streaming/world/server/" + key + ".jagechunk"));
    // the chunk documents themselves stay out of a server build
    for (const j::Value& f : m.find("content")->as_array()) JAGE_CHECK(f.find("path")->as_string().find("/chunks/") == std::string::npos);
    {
        b::Content c;
        std::string error;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(c.open(p::join(dir, "out1"), b::trusted_manifest_key(), error) && c.read("streaming/world/world.jageworld", bytes, error));
        jage::streaming::WorldIndex index;
        JAGE_CHECK(jage::streaming::WorldIndex::parse(bytes, index, error) && index.version() == jage::streaming::kIndexVersionFlippedMaterials && index.has_target(jage::streaming::PackageTarget::Server));
        for (std::uint32_t k = 0; k < 4; ++k) {
            const jage::streaming::PackageEntry* e = index.package(jage::streaming::PackageTarget::Server, k);
            std::vector<std::uint8_t> pkg;
            JAGE_CHECK(e != nullptr && e->present() && c.read("streaming/world/server/" + keys[k] + ".jagechunk", pkg, error) && std::memcmp(jage::core::sha256(pkg).bytes.data(), e->sha256, 32) == 0);
        }
        JAGE_CHECK(c.check_worlds(error));
    }

    // a second checkout elsewhere, its derivation cache empty: no delta
    const std::string second = p::join(dir, "elsewhere/b/project");
    std::string copy_error;
    JAGE_CHECK(jage::test::copy_project(first, second, copy_error));
    const b::BuildResult r2 = build(second, runtime, p::join(dir, "out2"), true);
    JAGE_CHECK(r1.build_id == r2.build_id);
    const b::PatchReport same = estimate(p::join(dir, "out1"), p::join(dir, "out2"));
    JAGE_CHECK(same.download == 0 && same.files.empty() && same.changed_packages.empty());

    // one moved object in a chunk of 20: its package and the index
    std::uint32_t full = 0;
    while (report.entities[full] != 20) ++full;
    sc::Document chunk;
    std::vector<sc::Issue> issues;
    const std::string chunk_dir = p::join(first, "scenes/world/chunks/" + keys[full]);
    JAGE_CHECK(chunk.load(chunk_dir, issues));
    j::Value* position = chunk.find(chunk.roots().front())->components["Transform"].find("position");
    position->as_array()[1] = j::Value(position->as_array()[1].as_double() + 1.0);
    JAGE_CHECK(chunk.save(chunk_dir, issues));
    (void)build(first, runtime, p::join(dir, "out3"), true);
    const b::PatchReport moved = estimate(p::join(dir, "out1"), p::join(dir, "out3"));
    std::vector<std::string> changed = moved.changed_packages;
    std::sort(changed.begin(), changed.end());
    std::printf("streaming build: one moved object, %zu changed packages, %llu bytes to download\n", changed.size(), static_cast<unsigned long long>(moved.download));
    JAGE_CHECK((changed == std::vector<std::string>{"streaming/world/server/" + keys[full] + ".jagechunk", "streaming/world/world.jageworld"}));

    // a package missing from the content table: the start refuses, naming the chunk
    const std::string root = b::layout_directory(p::join(dir, "out1"));
    j::Value edited = manifest_of(p::join(dir, "out1"));
    j::Array& content = edited.find("content")->as_array();
    const std::string gone = "streaming/world/server/" + keys[full] + ".jagechunk";
    content.erase(std::remove_if(content.begin(), content.end(), [&](const j::Value& f) { return f.find("path")->as_string() == gone; }), content.end());
    const std::string text = j::write(edited) + "\n";
    const b::SigningKey key = b::SigningKey::development();
    JAGE_CHECK(p::write_text(p::join(root, "manifest.json"), text) && p::write_text(p::join(root, "manifest.sig"), key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
    {
        b::Content c;
        b::GameSetup setup;
        std::string error;
        JAGE_CHECK(c.begin_game(p::join(dir, "out1"), key.public_hex(), p::join(dir, "state"), setup, error));
        JAGE_CHECK(!c.finish_game(setup, error) && error.find("chunk " + keys[full]) != std::string::npos && error.find("not in the build's content table") != std::string::npos);
        std::printf("streaming build: the start refused: %s\n", error.c_str());
    }
    b::VerifyReport v;
    std::string error;
    JAGE_CHECK(b::verify_build(p::join(dir, "out1"), key.public_hex(), v, error));
    JAGE_CHECK(v.mismatches.size() == 1 && v.mismatches.front().find("chunk " + keys[full]) != std::string::npos);
    (void)p::remove_directory(dir);
}

// Acceptance: the navigation tiles of a scene outside a world ship in its document's item, client and server, and are what the scene's bake gives.
JAGE_TEST(streaming, a_build_ships_the_navigation_tiles_of_a_scene) {
    const jage::test::TempDir tmp("build-scene-tiles", false);
    const std::string root = p::join(tmp.path(), "project"), runtime = runtime_at(p::join(tmp.path(), "runtime"));
    std::string error;
    jage::physics::link_physics_components();
    JAGE_CHECK(sc::Project::create(root, "demo", error));
    sc::Project project;
    JAGE_CHECK(project.open(root, error) && b::set_app_setting(project.settings(), "bundle_identifier", j::Value("de.silentfuture.jage-test.scene-tiles"), error) && project.save(error));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(project.load_document("main", doc, issues, error));
    sc::Entity& floor = doc.create("floor", sc::LocalId{}, sc::LocalId{}, 0x5400000000000001ull);
    floor.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(16.0), j::Value(-0.5), j::Value(16.0)})}});
    floor.components["Collider"] = j::Value(j::Object{{"shape", j::Value(std::string("Box"))}, {"size", j::Value(j::Array{j::Value(32.0), j::Value(1.0), j::Value(32.0)})}});
    doc.singletons()["NavSettings"] = j::Value(j::Object{});
    JAGE_CHECK(project.save_document("main", doc, issues, error, false));
    std::vector<std::uint8_t> baked;
    bool present = false;
    std::vector<jage::navigation::MissingTile> missing;
    JAGE_CHECK(project.load_document("main", doc, issues, error) && jage::navigation::bake_scene_tiles(project, doc, baked, present, missing, error) && present && !baked.empty());
    for (const bool server : {false, true}) {
        const std::string out = p::join(tmp.path(), server ? "server" : "client");
        (void)build(root, runtime, out, server);
        b::Content c;
        std::vector<std::uint8_t> shipped;
        JAGE_CHECK(c.open(out, b::trusted_manifest_key(), error) && c.read("nav/main.jagenav", shipped, error));
        std::printf("    %s: nav/main.jagenav %zu bytes, the bake's %d\n", server ? "server" : "client", shipped.size(), shipped == baked);
        JAGE_CHECK(shipped == baked);
    }
}

JAGE_TEST(streaming, a_client_packs_a_chunk_only_impostor_once) {
    const jage::test::TempDir tmp("build-chunk-impostor", false);
    sc::WorldReport report;
    const auto root = world_project(p::join(tmp.path(), "project"), report);
    const auto mesh = box_model(root, 2);
    JAGE_CHECK(!mesh.empty());
    const auto dir = p::join(root, "scenes/world/chunks/000_000");
    sc::Document cell;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(cell.load(dir, issues));
    auto& box = cell.create("OnlyHere", {});
    box.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(8.0), j::Value(1.0), j::Value(8.0)})}});
    box.components["MeshRenderer"] = j::Value(j::Object{{"mesh", j::Value(mesh)}});
    box.components["Impostor"] = j::Value(j::Object{{"frames", j::Value(4)}, {"frame_size", j::Value(32)}});
    JAGE_CHECK(cell.save(dir, issues));
    const auto result = build(root, runtime_at(p::join(tmp.path(), "runtime")), p::join(tmp.path(), "out"), false);
    JAGE_CHECK(result.impostors.size() == 1 && result.impostor_bytes > 0);
    if (!result.impostors.empty()) {
        const auto& packed = result.impostors.front();
        JAGE_CHECK(packed.name == "world/000_000/OnlyHere" && packed.atlas_size == 128 && packed.bytes == result.impostor_bytes);
    }
}

// Two equal trees with the whole-tree switch on stand in one chunk alone, in no scene and no prefab: the build packs their one impostor.
JAGE_TEST(streaming, a_client_packs_the_one_impostor_of_a_chunks_whole_trees) {
    namespace rn = jage::renderer;
    const jage::test::TempDir tmp("build-chunk-tree", false);
    sc::WorldReport report;
    const auto root = world_project(p::join(tmp.path(), "project"), report);
    const auto mesh = box_model(root, 2);
    std::vector<sc::Issue> issues;
    std::string why;
    const auto dir = p::join(root, "scenes/world/chunks/000_000");
    sc::Document cell;
    JAGE_CHECK(cell.load(dir, issues));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    for (const double x : {8.0, 20.0}) {
        const sc::LocalId top = cell.create(x < 10.0 ? "Left" : "Right", {}).id;
        cell.find(top)->components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(8.0)})}});
        for (const double y : {1.0, 3.0}) {
            sc::Entity& part = cell.create(y < 2.0 ? "Stem" : "Crown", top);
            part.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(0.0), j::Value(y), j::Value(0.0)})}});
            part.components["MeshRenderer"] = j::Value(j::Object{{"mesh", j::Value(mesh)}});
        }
        rn::ImpostorSwitch on;
        JAGE_CHECK(rn::switch_impostor(cell, top, true, 0.1f, [](std::string_view) -> const sc::Document* { return nullptr; }, rn::database_mesh_boxes(db), on, why));
        for (const sc::Command& c : on.commands) JAGE_CHECK(sc::apply(cell, c).ok);
        JAGE_CHECK(on.groups.size() == 1 && on.groups[0].parts == 2 && rn::impostor_switched_on(cell, top));
        cell.find(top)->components["Impostor"] = json_of(R"({"screen_fraction": 0.1, "frames": 4, "frame_size": 32})");
    }
    JAGE_CHECK(cell.save(dir, issues));
    const auto result = build(root, runtime_at(p::join(tmp.path(), "runtime")), p::join(tmp.path(), "out"), false);
    for (const auto& packed : result.impostors) std::printf("    %s: atlas %u, %llu bytes\n", packed.name.c_str(), packed.atlas_size, static_cast<unsigned long long>(packed.bytes));
    JAGE_CHECK(result.impostors.size() == 1 && result.impostor_bytes > 0);
    if (!result.impostors.empty()) JAGE_CHECK(result.impostors.front().atlas_size == 128 && result.impostors.front().name.starts_with("world/000_000/"));
}

// A client build ships each chunk's client package and the index with the client target, the chunk rule puts each column into its pack;
// the world's far terrain ships beside the index
JAGE_TEST(streaming, a_client_build_ships_client_packages_by_the_chunk_rule_and_an_index_naming_them) {
    const jage::test::TempDir dir_tmp_2("build-streaming-client", false);
    const std::string& dir = dir_tmp_2.path();
    sc::WorldReport report;
    const std::string project = world_project(p::join(dir, "project"), report);
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), R"({"format": "jage-packs", "version": 1, "packs": [
        {"name": "base", "include": [{"type": ["project", "scene", "prefab", "world"]}]}, {"name": "west", "include": [{"chunk": "world/000_*"}]},
        {"name": "east", "include": [{"chunk": "world/001_*"}]}]})"));
    sc::Document cell;
    std::vector<sc::Issue> issues;
    const std::string folder = p::join(project, "scenes/world/chunks/000_000");
    JAGE_CHECK(cell.load(folder, issues));
    cell.create("lost", sc::LocalId{}).components["MeshRenderer"] = j::Value(j::Object{{"material", j::Value("1234567890abcdef")}});
    JAGE_CHECK(cell.save(folder, issues));
    const auto result = build(project, runtime_at(p::join(dir, "runtime")), p::join(dir, "out"), false);
    JAGE_CHECK(std::any_of(result.warnings.begin(), result.warnings.end(), [](const std::string& w) {
        return w.find("1234567890abcdef") != std::string::npos && w.find("default Lit") != std::string::npos;
    }));
    const j::Value m = manifest_of(p::join(dir, "out"));
    std::vector<std::string> pack_names;
    for (const j::Value& pk : m.find("packs")->as_array()) pack_names.push_back(pk.find("name")->as_string());
    std::size_t chunk_files = 0, packages = 0;
    for (const j::Value& f : m.find("content")->as_array()) {
        const std::string& path = f.find("path")->as_string();
        const std::string& pack = pack_names[static_cast<std::size_t>(f.find("pack")->as_int())];
        if (path.starts_with("streaming/world/client/000_")) JAGE_CHECK(pack == "west");
        else if (path.starts_with("streaming/world/client/001_")) JAGE_CHECK(pack == "east");
        else JAGE_CHECK(pack != "west" && pack != "east");
        chunk_files += path.find("scenes/world/chunks/") == 0 ? 1u : 0u;
        packages += path.starts_with("streaming/world/client/") && path.ends_with(".jagechunk") ? 1u : 0u;
    }
    const j::Value* worlds = m.find("worlds");
    JAGE_CHECK(worlds != nullptr && worlds->as_array().size() == 1 && worlds->as_array()[0].find("target") != nullptr && worlds->as_array()[0].find("target")->as_string() == "client");
    JAGE_CHECK(chunk_files == 0 && packages == report.entities.size());
    b::Content c;
    std::string error;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(c.open(p::join(dir, "out"), b::trusted_manifest_key(), error) && c.read("streaming/world/world.jageworld", bytes, error) && c.check_worlds(error));
    jage::streaming::WorldIndex index;
    JAGE_CHECK(jage::streaming::WorldIndex::parse(bytes, index, error) && index.version() == jage::streaming::kIndexVersionFlippedMaterials && index.has_target(jage::streaming::PackageTarget::Client) && !index.has_target(jage::streaming::PackageTarget::Server));
    jage::streaming::FarTerrain far;
    JAGE_CHECK(c.read("streaming/world/terrain.jagefar", bytes, error) && jage::streaming::read_far_terrain(bytes, far, error) && far.head.tile_samples == 9 && far.head.count_x == 1 && far.codes.size() == 1);
    // a server ships the same land, from which it reads the clouds' heights as every client does
    (void)build(project, runtime_at(p::join(dir, "runtime")), p::join(dir, "server"), true);
    b::Content hosted;
    std::vector<std::uint8_t> land;
    JAGE_CHECK(hosted.open(p::join(dir, "server"), b::trusted_manifest_key(), error) && hosted.read("streaming/world/terrain.jagefar", land, error) && land == bytes);
    (void)p::remove_directory(dir);
}

// Bug: a build baked its chunks on plain threads while a job pool ran (the texture pass before it had started one), and the transform
// system a chunk with a parented entity runs opens a command scope, fatal outside the running pool.
JAGE_TEST(streaming, a_client_and_a_server_build_bake_their_chunks_while_a_job_pool_runs) {
    const jage::test::TempDir dir_tmp("build-streaming-pool", false);
    const std::string& dir = dir_tmp.path();
    sc::WorldReport report;
    const std::string project = world_project(p::join(dir, "project"), report);
    const std::string runtime = runtime_at(p::join(dir, "runtime"));
    {
        sc::Project proj;
        std::string error;
        JAGE_CHECK(proj.open(project, error));
        const std::string chunk = scene_dir(proj, "world/001_000");
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(chunk, issues));
        sc::Entity& rig = doc.create("Rig", {});
        rig.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(96.0), j::Value(0.0), j::Value(32.0)})}});
        const sc::LocalId rig_id = rig.id;
        sc::Entity& arm = doc.create("Arm", rig_id);
        arm.components["Transform"] = j::Value(j::Object{{"position", j::Value(j::Array{j::Value(0.0), j::Value(2.0), j::Value(0.0)})}});
        arm.components["Light"] = j::Value(j::Object{{"kind", j::Value("Point")}});
        JAGE_CHECK(doc.save(chunk, issues, false));
    }
    const jage::jobs::ScopedStart pool;
    JAGE_CHECK(jage::jobs::started());
    for (const bool server : {false, true}) {
        const std::string out = p::join(dir, server ? "server" : "client");
        (void)build(project, runtime, out, server);
        const j::Value m = manifest_of(out);
        std::size_t packages = 0;
        for (const j::Value& f : m.find("content")->as_array()) {
            const std::string& path = f.find("path")->as_string();
            packages += path.starts_with(server ? "streaming/world/server/" : "streaming/world/client/") && path.ends_with(".jagechunk") ? 1u : 0u;
        }
        JAGE_CHECK(packages >= report.entities.size() && listed(manifest_of(out), std::string(server ? "streaming/world/server/" : "streaming/world/client/") + "001_000.jagechunk"));
    }
    (void)p::remove_directory(dir);
}

// A client build ships each chunk's far-field proxy package beside its client package and names both in the index; the world's bake
// folder itself is not content, a server build ships no proxy, and a chunk changed after its bake refuses the client build naming it
JAGE_TEST(streaming, a_client_build_ships_each_chunks_proxy_package_and_refuses_a_stale_one) {
    const jage::test::TempDir dir_tmp_3("build-streaming-proxy", false);
    const std::string& dir = dir_tmp_3.path();
    sc::WorldReport report;
    const std::string project = world_project(p::join(dir, "project"), report);
    sc::Project opened;
    std::string error;
    JAGE_CHECK(opened.open(project, error));
    sc::Document world;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(world.load(scene_dir(opened, "world"), issues));
    std::vector<std::string> keys;
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::string key = world.grid().key_of(k % 2, k / 2);
        const std::string folder = jage::streaming::proxy_folder(opened, "world", key);
        const std::string index = R"({"format": "jage-hlod-index", "version": 1, "chunk": ")" + sc::directory_digest(scene_dir(opened, "world/" + key)).hex() + R"(", "sources": [], "cells": [{"x": 0, "z": 0, "file": "c0_0.jagehlod"}]})";
        JAGE_CHECK(p::create_directories(folder) && p::write_text(p::join(folder, "index.json"), index) && p::write_file(p::join(folder, "c0_0.jagehlod"), std::vector<std::uint8_t>(48, static_cast<std::uint8_t>(k))));
        keys.push_back(key);
    }
    const std::string runtime = runtime_at(p::join(dir, "runtime"));
    (void)build(project, runtime, p::join(dir, "out"), false);
    const j::Value m = manifest_of(p::join(dir, "out"));
    std::size_t proxies = 0, baked_files = 0;
    for (const j::Value& f : m.find("content")->as_array()) {
        const std::string& path = f.find("path")->as_string();
        proxies += path.starts_with("streaming/world/proxy/") && path.ends_with(".jagechunk") ? 1u : 0u;
        baked_files += path.find("/hlod/") != std::string::npos ? 1u : 0u;
    }
    JAGE_CHECK(proxies == 4 && baked_files == 0);
    b::Content c;
    std::vector<std::uint8_t> bytes, package;
    JAGE_CHECK(c.open(p::join(dir, "out"), b::trusted_manifest_key(), error) && c.read("streaming/world/world.jageworld", bytes, error) && c.check_worlds(error));
    jage::streaming::WorldIndex index;
    JAGE_CHECK(jage::streaming::WorldIndex::parse(bytes, index, error) && index.has_target(jage::streaming::PackageTarget::Client) && index.has_target(jage::streaming::PackageTarget::Proxy));
    // the index names the shipped bytes, which decode as the chunk's proxies
    for (std::uint32_t k = 0; k < index.chunk_count(); ++k) {
        const std::string key(index.name(k));
        JAGE_CHECK(c.read("streaming/world/proxy/" + key + ".jagechunk", package, error));
        const jage::streaming::PackageEntry* pe = index.package(jage::streaming::PackageTarget::Proxy, k);
        JAGE_CHECK(pe != nullptr && std::memcmp(pe->sha256, jage::core::sha256(package).bytes.data(), 32) == 0);
        jage::streaming::ProxyPackage view;
        JAGE_CHECK(jage::streaming::decode_proxy_package(package, view, error) && view.cells() == 1 && view.files[1].bytes.size() == 48);
    }
    // the server: no proxy packages, no proxy target
    (void)build(project, runtime, p::join(dir, "server"), true);
    const j::Value sm = manifest_of(p::join(dir, "server"));
    for (const j::Value& f : sm.find("content")->as_array()) JAGE_CHECK(f.find("path")->as_string().find("/proxy/") == std::string::npos);
    // one chunk's files changed after its bake: the client build stops and names the chunk
    JAGE_CHECK(p::write_text(p::join(jage::streaming::proxy_folder(opened, "world", keys[1]), "index.json"), R"({"format": "jage-hlod-index", "version": 1, "chunk": ")" + std::string(64, 'a') + R"(", "cells": []})"));
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = p::join(dir, "stale");
    o.runtime = runtime;
    b::BuildResult r;
    error.clear();
    JAGE_CHECK(!b::build_project(o, r, error) && error.find(keys[1]) != std::string::npos && error.find("jage hlod bake") != std::string::npos);
    (void)p::remove_directory(dir);
}

namespace {
// Chunks and documents in the clear base, the folder secret in the encrypted story, the rest in art.
constexpr const char* kWorldSecretPacks = R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab", "world", "chunk"]}]}, )"
                                          R"({"name": "story", "include": [{"folder": "secret"}], "encrypted": true}, {"name": "art", "include": [{"all": true}], "exclude": [{"folder": "secret"}, {"type": ["project", "scene", "prefab", "world", "chunk"]}]}]})";
constexpr const char* kWorldClearPacks = R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab", "world", "chunk"]}]}, )"
                                         R"({"name": "story", "include": [{"folder": "secret"}]}, {"name": "art", "include": [{"all": true}], "exclude": [{"folder": "secret"}, {"type": ["project", "scene", "prefab", "world", "chunk"]}]}]})";
std::vector<std::string> g_notes;
void capture_note(const jage::core::Diagnostic& d, void*) {
    if (d.severity == jage::core::Severity::Info && d.subsystem == "build") g_notes.emplace_back(d.message);
}
bool build_keyed(const std::string& project, const std::string& runtime, const std::string& out, std::string& error) {
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = out;
    o.runtime = runtime;
    b::PackKey key{};
    key.fill(0x73);
    o.pack_keys["story"] = key;
    b::BuildResult r;
    return b::build_project(o, r, error);
}
}  // namespace

// A chunk's far-field proxies hold rendered pixels of what its bake sampled, which the bake names beside its digest: the build refuses
// proxies of a clear chunk that carry an encrypted pack's texture, and a bake that names no sources beside an encrypted pack.
JAGE_TEST(streaming, far_field_proxies_that_carry_an_encrypted_packs_texture_fail_the_build) {
    const jage::test::TempDir dir_tmp("build-streaming-proxy-owner", false);
    const std::string& dir = dir_tmp.path();
    sc::WorldReport report;
    const std::string project = world_project(p::join(dir, "project"), report);
    JAGE_CHECK(p::create_directories(p::join(project, "assets/secret")) && p::write_text(p::join(project, "assets/secret/x.txt"), "story"));
    {
        jage::assets::Database db(project);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), kWorldSecretPacks));
    sc::Project opened;
    std::string error;
    JAGE_CHECK(opened.open(project, error));
    sc::Document world;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(world.load(scene_dir(opened, "world"), issues));
    const std::string key = world.grid().key_of(0, 0);
    const std::string folder = jage::streaming::proxy_folder(opened, "world", key);
    const std::string digest = sc::directory_digest(scene_dir(opened, "world/" + key)).hex();
    JAGE_CHECK(p::create_directories(folder) && p::write_file(p::join(folder, "c0_0.jagehlod"), std::vector<std::uint8_t>(48, 7)));
    const std::string runtime = runtime_at(p::join(dir, "runtime"));
    const auto bake = [&](const std::string& sources) {
        JAGE_CHECK(p::write_text(p::join(folder, "index.json"), R"({"format": "jage-hlod-index", "version": 1, "chunk": ")" + digest + "\"" + sources + R"(, "cells": [{"x": 0, "z": 0, "file": "c0_0.jagehlod"}]})"));
    };
    bake(R"(, "sources": ["secret/x.txt"])");
    const bool built = build_keyed(project, runtime, p::join(dir, "out"), error);
    std::printf("    clear chunk, encrypted source: built %d, error '%s'\n", built ? 1 : 0, error.c_str());
    JAGE_CHECK(!built && error.find("the far-field proxies of chunk world/" + key + " ships with world/" + key + " in pack base") != std::string::npos &&
               error.find("which is clear, but carries assets/secret/x.txt of the encrypted pack story") != std::string::npos);
    bake("");
    error.clear();
    const bool unnamed = build_keyed(project, runtime, p::join(dir, "out"), error);
    std::printf("    no sources: built %d, error '%s'\n", unnamed ? 1 : 0, error.c_str());
    JAGE_CHECK(!unnamed && error.find("names no sources and the layout has the encrypted pack story") != std::string::npos && error.find("jage hlod bake") != std::string::npos);
    // without an encrypted pack an unsourced bake builds and says once how to record its sources
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), kWorldClearPacks));
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(&capture_note, nullptr);
    g_notes.clear();
    const b::BuildResult clear = build(project, runtime, p::join(dir, "clear"), false);
    jage::core::set_diagnostic_sink(previous, previous_user);
    std::size_t notes = 0;
    for (const std::string& n : g_notes) notes += n.find("far-field bakes of 1 chunks name no sources") != std::string::npos && n.find("jage hlod bake") != std::string::npos ? 1u : 0u;
    std::printf("    no sources, clear layout: built %d, notes %zu\n", clear.layout.empty() ? 0 : 1, notes);
    JAGE_CHECK(!clear.layout.empty() && notes == 1);
}

#if JAGE_BUILD_TERRAIN
// A streamed world's terrain layer arrays hold every layer texture's pixels and ship with the world document: layer textures in an
// encrypted pack and the world in a clear one fail the build; in one clear pack it builds.
JAGE_TEST(streaming, streamed_terrain_layers_of_an_encrypted_pack_in_a_clear_world_fail_the_build) {
    const jage::test::TempDir dir_tmp("build-streaming-layer-owner", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = p::join(dir, "project");
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{8, 8, 8, 8, 25};
    spec.colliders = sc::Distribution{4, 4, 4, 4, 13};
    spec.terrain = 129;
    spec.paint = 2;
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(project, spec, report, error));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/secret")));
    for (const char* f : {"a0.png", "a1.png"}) {
        jage::assets::Image img;
        img.width = img.height = 32;
        img.format = jage::assets::PixelFormat::RGBA8;
        img.pixels.assign(32u * 32u * 4u, f[1] == '0' ? 90 : 170);
        JAGE_CHECK(p::write_file(p::join(project, std::string("assets/secret/") + f), jage::assets::encode_png(img)));
    }
    const std::string layers_rel = "assets/secret/layers.json";
    JAGE_CHECK(p::write_text(p::join(project, layers_rel), R"({"layers": [{"index": 0, "albedo": "a0.png"}, {"index": 1, "albedo": "a1.png"}]})"));
    {
        sc::Project proj;
        JAGE_CHECK(proj.open(project, error));
        JAGE_CHECK(b::set_app_setting(proj.settings(), "bundle_identifier", j::Value("de.silentfuture.jage-test.layer-owner"), error));
        j::Object client_o;
        client_o.emplace_back("terrain_layers", j::Value(layers_rel));
        j::Object stream_o;
        stream_o.emplace_back("client", j::Value(std::move(client_o)));
        proj.settings().as_object().emplace_back("streaming", j::Value(std::move(stream_o)));
        JAGE_CHECK(proj.save(error));
    }
    jage::assets::Database db(project);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), kWorldSecretPacks));
    const std::string runtime = runtime_at(p::join(dir, "runtime"));
    const bool built = build_keyed(project, runtime, p::join(dir, "out"), error);
    std::printf("    layers in story, world in base: built %d, error '%s'\n", built ? 1 : 0, error.c_str());
    JAGE_CHECK(!built && error.find("the streamed terrain layers of world world ships with document world in pack base, which is clear, but carries assets/secret/a0.png of the encrypted pack story") != std::string::npos);
    // the layers in a clear pack: built, the arrays with the world
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"all": true}]}]})"));
    error.clear();
    const bool clear = build_keyed(project, runtime, p::join(dir, "out"), error);
    std::printf("    one clear pack: built %d %s\n", clear ? 1 : 0, error.c_str());
    JAGE_CHECK(clear);
}
#endif

// A server build whose chunk pack is deflated: the index names the stored (deflated) lengths and the build's reader hands the
// plain bytes, so the residency loads every chunk without comparing the two lengths.
JAGE_TEST(streaming, a_server_build_with_a_deflated_chunk_pack_loads_every_chunk_through_the_residency) {
    const jage::test::TempDir dir_tmp_4("build-streaming-deflated", false);
    const std::string& dir = dir_tmp_4.path();
    sc::WorldReport report;
    const std::string project = world_project(p::join(dir, "project"), report);
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), R"({"format": "jage-packs", "version": 1, "packs": [
        {"name": "base", "include": [{"type": ["project", "scene", "prefab", "world"]}]},
        {"name": "chunks", "include": [{"chunk": "*"}], "compression": {"chunk": "deflate"}}]})"));
    const std::string out = p::join(dir, "out");
    (void)build(project, runtime_at(p::join(dir, "runtime")), out, true);
    const jage::streaming::BuildOpener opener = jage::streaming::build_opener();
    JAGE_CHECK(opener != nullptr);
    if (opener == nullptr) return;
    jage::streaming::OpenedBuild opened;
    jage::streaming::WorldIndex index;
    std::string error;
    JAGE_CHECK(opener(out, "world", opened, error) && jage::streaming::WorldIndex::parse(opened.index, index, error));
    jage::jobs::start(0);
    {
        jage::ecs::World world;
        jage::streaming::Residency residency;
        sc::TransformSystem transforms;
        JAGE_CHECK(residency.attach(world, index, opened.reader, jage::streaming::ResidencyProfile{}, error));
        const jage::ecs::Entity source = world.create<sc::Transform, jage::streaming::StreamingSource>();
        world.get<sc::Transform>(source)->position = jage::schema::Vec3{32.0f, 0.0f, 32.0f};
        bool all = false;
        for (std::uint64_t tick = 0; tick < 400 && !all; ++tick) {
            (void)transforms.update(world);
            residency.update(world, tick);
            residency.commit(world, tick);
            all = true;
            for (std::uint32_t k = 0; k < 4; ++k) all = all && residency.activated(k);
            if (!all) p::sleep_ns(1'000'000);
        }
        if (!all) std::printf("chunk 0: %s\n", std::string(residency.failure(0)).c_str());
        JAGE_CHECK(all && residency.broken() == jage::streaming::kNoChunk);
    }
    jage::jobs::stop();
    (void)p::remove_directory(dir);
}

#if JAGE_BUILD_TERRAIN
// Client build with srgb: false and external colour_map under assets/: strips raw PNGs, ships RGBA8Unorm colour blob + terrain.layers.json flags, loads read-only, and refuses odd BC3 size.
JAGE_TEST(streaming, a_client_build_with_unorm_layers_and_external_colour_map_strips_sources_ships_blobs_and_refuses_odd_bc3) {
    const jage::test::TempDir dir_tmp_5("build-streaming-unorm-cmap", false);
    const std::string& dir = dir_tmp_5.path();
    (void)p::remove_directory(dir);
    const std::string project = p::join(dir, "project");
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{8, 8, 8, 8, 25};
    spec.colliders = sc::Distribution{4, 4, 4, 4, 13};
    spec.terrain = 129;
    spec.paint = 2;
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(project, spec, report, error));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/terrain_layers")));
    auto make_png = [](std::uint32_t side, std::uint8_t val) {
        jage::assets::Image img;
        img.width = img.height = side;
        img.format = jage::assets::PixelFormat::RGBA8;
        img.pixels.assign(static_cast<std::size_t>(side) * side * 4u, val);
        for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
        return jage::assets::encode_png(img);
    };
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/a0.png"), make_png(32, 128)));
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/a1.png"), make_png(32, 180)));
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/far.png"), make_png(64, 128)));
    const std::string layers_rel = "assets/terrain_layers/layers.json";
    JAGE_CHECK(p::write_text(p::join(project, layers_rel),
                             "{\"srgb\":false,\"compression\":\"none\",\"colour_map\":\"far.png\",\"colour_map_srgb\":false,"
                             "\"layers\":[{\"index\":0,\"albedo\":\"a0.png\"},{\"index\":1,\"albedo\":\"a1.png\"}]}"));
    {
        sc::Project proj;
        JAGE_CHECK(proj.open(project, error));
        JAGE_CHECK(b::set_app_setting(proj.settings(), "bundle_identifier", j::Value("de.silentfuture.jage-test.unorm-cmap"), error));
        j::Object client_o;
        client_o.emplace_back("terrain_layers", j::Value(layers_rel));
        j::Object stream_o;
        stream_o.emplace_back("client", j::Value(std::move(client_o)));
        proj.settings().as_object().emplace_back("streaming", j::Value(std::move(stream_o)));
        JAGE_CHECK(proj.save(error));
    }
    jage::assets::Database db(project);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());

    const std::string runtime = runtime_at(p::join(dir, "runtime"));
    const std::string out = p::join(dir, "out");
    (void)build(project, runtime, out, false);
    const j::Value m = manifest_of(out);
    // Raw layer PNGs and external colour_map PNG under assets/ are stripped once derived.
    JAGE_CHECK(listed(m, layers_rel));
    JAGE_CHECK(!listed(m, "assets/terrain_layers/a0.png"));
    JAGE_CHECK(!listed(m, "assets/terrain_layers/a1.png"));
    JAGE_CHECK(!listed(m, "assets/terrain_layers/far.png"));
    b::Content c;
    JAGE_CHECK(c.open(out, b::trusted_manifest_key(), error));
    std::vector<std::uint8_t> desc_bytes, far_bytes, cmap_bytes;
    const std::string desc_rel = "streaming/world/" + std::string(jage::terrain::kTerrainLayersFile);
    JAGE_CHECK(c.read(desc_rel, desc_bytes, error) && c.read("streaming/world/terrain.jagefar", far_bytes, error));
    const std::string desc_text(reinterpret_cast<const char*>(desc_bytes.data()), desc_bytes.size());
    j::Value desc_doc;
    j::ParseError pe;
    JAGE_CHECK(j::parse(desc_text, desc_doc, pe) && desc_doc.type() == j::Type::Object);
    JAGE_CHECK(desc_doc.find("albedo_srgb") != nullptr && !desc_doc.find("albedo_srgb")->as_bool());
    JAGE_CHECK(desc_doc.find("colour_map_srgb") != nullptr && !desc_doc.find("colour_map_srgb")->as_bool());
    JAGE_CHECK(desc_doc.find("colour_map_source") != nullptr && desc_doc.find("colour_map_source")->as_bool());
    JAGE_CHECK(desc_doc.find("compression") != nullptr && desc_doc.find("compression")->as_string() == "none");
    const std::string ckey = desc_doc.find("colour_map_key")->as_string();
    const std::string cblob_path = "cache/derived/" + ckey.substr(0, 2) + "/" + ckey;
    JAGE_CHECK(listed(m, cblob_path) && c.read(cblob_path, cmap_bytes, error));
    jage::assets::TextureBlob cblob;
    JAGE_CHECK(jage::assets::deserialize_texture(cmap_bytes, cblob) && cblob.format == jage::rhi::Format::RGBA8Unorm && !cblob.srgb && cblob.mips.size() == 7u);

    // Mount built pack read-only and load the prebaked UNORM layers + external colour map without source PNGs.
    const std::string mount_root = p::join(dir, "ro-mount");
    c.mount(mount_root);
    jage::terrain::TerrainLayerTableOptions opts;
    JAGE_CHECK(jage::terrain::read_layer_table_options(p::join(mount_root, layers_rel), opts, error));
    JAGE_CHECK(!opts.albedo_srgb && opts.compression == jage::terrain::LayerCompression::None && !opts.colour_map_srgb && !opts.colour_map_file.empty());
    jage::core::Sha256 lhash;
    JAGE_CHECK(jage::terrain::terrain_layers_descriptor_hash(p::join(mount_root, layers_rel), 2, lhash, error));
    jage::assets::DerivationCache ro_cache(p::join(mount_root, "cache/derived"));
    JAGE_CHECK(ro_cache.read_only());
    jage::terrain::PrebakedTerrainLayers pre;
    JAGE_CHECK(jage::terrain::load_streamed_terrain_layers(desc_text, ro_cache, 0, true, opts.compression, lhash, nullptr, far_bytes, 512, pre, error,
                                                           opts.albedo_srgb, opts.colour_map_srgb, !opts.colour_map_file.empty()));
    JAGE_CHECK(pre.valid && !pre.albedo_srgb && !pre.colour_map_srgb && pre.colour_map_source &&
               pre.albedo[0].format == jage::rhi::Format::RGBA8Unorm && pre.colour_map.format == jage::rhi::Format::RGBA8Unorm);
    p::unmount(mount_root);

    // Non-divisible-by-4 external colour map with default BC3Srgb (colour_map_srgb omitted -> true) refuses jage build naming file and size.
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/far.png"), make_png(50, 128)));
    JAGE_CHECK(p::write_text(p::join(project, layers_rel),
                             "{\"srgb\":false,\"compression\":\"none\",\"colour_map\":\"far.png\","
                             "\"layers\":[{\"index\":0,\"albedo\":\"a0.png\"},{\"index\":1,\"albedo\":\"a1.png\"}]}"));
    b::BuildOptions bad_o;
    bad_o.project = project;
    bad_o.platform = b::host_platform();
    bad_o.out = p::join(dir, "out-odd-bc3");
    bad_o.runtime = runtime;
    b::BuildResult bad_r;
    std::string bad_err;
    JAGE_CHECK(!b::build_project(bad_o, bad_r, bad_err) && bad_err.find("far.png") != std::string::npos && bad_err.find("50x50") != std::string::npos);
    (void)p::remove_directory(dir);
}
JAGE_TEST(streaming, a_project_opened_through_a_link_strips_its_derived_layer_sources) {
    const jage::test::TempDir dir_tmp("build-streaming-linked-root", false);
    const std::string& dir = dir_tmp.path();
    (void)p::remove_directory(dir);
    JAGE_CHECK(p::create_directories(p::join(dir, "real")) && p::create_directory_link(p::join(dir, "real"), p::join(dir, "linked")));
    const std::string project = p::join(dir, "linked/project");
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{8, 8, 8, 8, 25};
    spec.colliders = sc::Distribution{4, 4, 4, 4, 13};
    spec.terrain = 129;
    spec.paint = 2;
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(project, spec, report, error));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/terrain_layers")));
    auto make_png = [](std::uint32_t side, std::uint8_t val) {
        jage::assets::Image img;
        img.width = img.height = side;
        img.format = jage::assets::PixelFormat::RGBA8;
        img.pixels.assign(static_cast<std::size_t>(side) * side * 4u, val);
        for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
        return jage::assets::encode_png(img);
    };
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/a0.png"), make_png(32, 128)));
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/a1.png"), make_png(32, 180)));
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/far.png"), make_png(64, 128)));
    const std::string layers_rel = "assets/terrain_layers/layers.json";
    JAGE_CHECK(p::write_text(p::join(project, layers_rel),
                             "{\"srgb\":false,\"compression\":\"none\",\"colour_map\":\"far.png\",\"colour_map_srgb\":false,"
                             "\"layers\":[{\"index\":0,\"albedo\":\"a0.png\"},{\"index\":1,\"albedo\":\"a1.png\"}]}"));
    {
        sc::Project proj;
        JAGE_CHECK(proj.open(project, error));
        JAGE_CHECK(b::set_app_setting(proj.settings(), "bundle_identifier", j::Value("de.silentfuture.jage-test.linked-root"), error));
        j::Object client_o;
        client_o.emplace_back("terrain_layers", j::Value(layers_rel));
        j::Object stream_o;
        stream_o.emplace_back("client", j::Value(std::move(client_o)));
        proj.settings().as_object().emplace_back("streaming", j::Value(std::move(stream_o)));
        JAGE_CHECK(proj.save(error));
    }
    jage::assets::Database db(project);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());

    const std::string runtime = runtime_at(p::join(dir, "runtime"));
    const std::string out = p::join(dir, "out");
    (void)build(project, runtime, out, false);
    const j::Value m = manifest_of(out);
    // Raw layer PNGs and external colour_map PNG under assets/ are stripped once derived.
    JAGE_CHECK(listed(m, layers_rel));
    JAGE_CHECK(!listed(m, "assets/terrain_layers/a0.png"));
    JAGE_CHECK(!listed(m, "assets/terrain_layers/a1.png"));
    JAGE_CHECK(!listed(m, "assets/terrain_layers/far.png"));
    (void)p::remove_directory(dir);
}

#endif

// A client build whose CDLOD terrain sets surface_material only in layers.json outside assets/ ships terrain.layers.json with
// surface_material, packs the material/graph/CustomFunction .hlsl/derived texture, fails on a missing .hlsl, and invalidates census.key.
JAGE_TEST(streaming, client_build_ships_terrain_surface_material_hlsl_derived_texture_and_invalidates_census_key) {
    const jage::test::TempDir dir_tmp_5("build-streaming-surface-hook", false);
    const std::string& dir = dir_tmp_5.path();
    sc::WorldReport report;
    const std::string project = world_project(p::join(dir, "project"), report);

    auto write_solid_png = [](const std::string& path, std::uint32_t side, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
        jage::assets::Image img;
        img.width = img.height = side;
        img.format = jage::assets::PixelFormat::RGBA8;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4u);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4u) {
            img.pixels[i + 0] = r; img.pixels[i + 1] = g; img.pixels[i + 2] = b; img.pixels[i + 3] = a;
        }
        return p::write_file(path, jage::assets::encode_png(img));
    };

    // Place layers.json OUTSIDE assets/ and set "surface_material" ONLY in layers.json (streaming.client.terrain_surface_material unset).
    const std::string cfg_dir = p::join(project, "terrain_cfg");
    const std::string assets_dir = p::join(project, "assets");
    JAGE_CHECK(p::create_directories(cfg_dir) && p::create_directories(assets_dir));
    JAGE_CHECK(write_solid_png(p::join(cfg_dir, "l0_albedo.png"), 32, 128, 140, 110, 200));
    JAGE_CHECK(write_solid_png(p::join(cfg_dir, "l0_normal.png"), 32, 128, 128, 255, 255));
    const std::string layers_path = p::join(cfg_dir, "layers.json");
    const auto make_layers_json = [](const std::string& surface_mat) {
        return std::string(R"({"surface_material": ")") + surface_mat +
               R"(", "layers": [{"index": 0, "albedo": "l0_albedo.png", "normal": "l0_normal.png", "tile_size": 16.0}]})";
    };
    JAGE_CHECK(p::write_text(layers_path, make_layers_json("terrain_hook.material.json")));

    // Write material, graph (TerrainSurface + Texture2D + file CustomFunction), .hlsl include, and texture under assets/.
    JAGE_CHECK(write_solid_png(p::join(assets_dir, "detail.png"), 32, 220, 200, 180, 255));
    const std::string hlsl_path = p::join(assets_dir, "terrain_helper.hlsl");
    JAGE_CHECK(p::write_text(hlsl_path, "void TerrainHelper_float(float3 Albedo, float4 Tint, out float3 Out) { Out = Albedo * Tint.rgb; }\n"));
    const std::string graph_json = R"({
  "format": "jage-shadergraph",
  "version": 1,
  "name": "terrain-build-hook",
  "kind": "shader",
  "target": {"material": "unlit", "surface": "opaque"},
  "properties": [
    {"id": "p0", "name": "Detail", "reference": "_DetailMap", "type": "texture2d", "exposed": true}
  ],
  "nodes": [
    {"id": "b_vpos", "kind": "Block", "settings": {"descriptor": "VertexDescription.Position"}},
    {"id": "b_vnrm", "kind": "Block", "settings": {"descriptor": "VertexDescription.Normal"}},
    {"id": "b_vtgn", "kind": "Block", "settings": {"descriptor": "VertexDescription.Tangent"}},
    {"id": "b_col", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
    {"id": "n_ts", "kind": "TerrainSurface", "settings": {}},
    {"id": "n_ptex", "kind": "Property", "settings": {"property": "p0"}},
    {"id": "n_smp", "kind": "SampleTexture2D", "settings": {}},
    {"id": "n_cf", "kind": "CustomFunction", "settings": {
      "source_type": "file",
      "file": "terrain_helper.hlsl",
      "function": "TerrainHelper",
      "inputs": [{"id": 0, "name": "Albedo", "type": "vector3"}, {"id": 1, "name": "Tint", "type": "vector4"}],
      "outputs": [{"id": 2, "name": "Out", "type": "vector3"}]
    }}
  ],
  "edges": [
    {"from": ["n_ptex", 0], "to": ["n_smp", 1]},
    {"from": ["n_ts", 7], "to": ["n_smp", 2]},
    {"from": ["n_ts", 0], "to": ["n_cf", 0]},
    {"from": ["n_smp", 0], "to": ["n_cf", 1]},
    {"from": ["n_cf", 2], "to": ["b_col", 0]}
  ],
  "vertex_blocks": ["b_vpos", "b_vnrm", "b_vtgn"],
  "fragment_blocks": ["b_col"]
})";
    JAGE_CHECK(p::write_text(p::join(assets_dir, "terrain_hook.shadergraph.json"), graph_json));
    const auto make_mat_json = [](const std::string& graph_ref) {
        return std::string(R"({"shader": "ShaderGraph", "graph": ")") + graph_ref +
               R"(", "properties": {}, "textures": {"_DetailMap": "detail.png"}})";
    };
    JAGE_CHECK(p::write_text(p::join(assets_dir, "terrain_hook.material.json"), make_mat_json("terrain_hook.shadergraph.json")));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "terrain_hook_alt.material.json"), make_mat_json("terrain_hook.shadergraph.json")));

    {
        sc::Project proj;
        std::string error;
        JAGE_CHECK(proj.open(project, error));
        j::Object cl;
        cl.emplace_back("terrain_layers", j::Value("terrain_cfg/layers.json"));
        j::Object st;
        st.emplace_back("client", j::Value(std::move(cl)));
        proj.settings().set("streaming", j::Value(std::move(st)));
        JAGE_CHECK(proj.save(error));
        jage::build::testing::list_sources(project);
    }

    const std::string runtime = runtime_at(p::join(dir, "runtime"));
    const std::string out1 = p::join(dir, "out1");
    (void)build(project, runtime, out1, false);

    const auto refused = [&](const char* name, const char* message) {
        b::BuildOptions opts;
        opts.project = project;
        opts.platform = b::host_platform();
        opts.out = p::join(dir, name);
        opts.runtime = runtime;
        b::BuildResult result;
        std::string why;
        const bool ok = b::build_project(opts, result, why);
        if (ok || why.find(message) == std::string::npos) std::printf("    %s: %s\n", name, why.c_str());
        return !ok && why.find(message) != std::string::npos;
    };
    const std::string mat = p::join(assets_dir, "terrain_hook.material.json");
    JAGE_CHECK(p::write_text(p::join(dir, "outside.material.json"), make_mat_json("terrain_hook.shadergraph.json")));
    JAGE_CHECK(p::write_text(layers_path, make_layers_json("../../outside.material.json")));
    JAGE_CHECK(refused("outside-material", "terrain surface material ../../outside.material.json"));
    JAGE_CHECK(p::write_text(layers_path, make_layers_json("terrain_hook.material.json")));
    JAGE_CHECK(p::write_text(p::join(dir, "outside.shadergraph.json"), graph_json));
    JAGE_CHECK(p::write_text(mat, make_mat_json("../../outside.shadergraph.json")));
    JAGE_CHECK(refused("outside-graph", "terrain surface graph ../../outside.shadergraph.json"));
    JAGE_CHECK(p::write_text(mat, make_mat_json("terrain_hook.shadergraph.json")));

    // Verify shipped terrain.layers.json carries surface_material, and client packs ship mat + graph + .hlsl + derived JAGETEX3.
    {
        b::Content c;
        std::string error;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(c.open(out1, b::trusted_manifest_key(), error));
        JAGE_CHECK(c.read("streaming/world/terrain.layers.json", bytes, error));
        j::Value tl;
        j::ParseError pe;
        JAGE_CHECK(j::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), tl, pe));
        const j::Value* sm = tl.find("surface_material");
        JAGE_CHECK(sm != nullptr && sm->as_string() == "terrain_hook.material.json");
        JAGE_CHECK(c.read("assets/terrain_hook.material.json", bytes, error) && !bytes.empty());
        JAGE_CHECK(c.read("assets/terrain_hook.shadergraph.json", bytes, error) && !bytes.empty());
        JAGE_CHECK(c.read("assets/terrain_helper.hlsl", bytes, error) && !bytes.empty());
        JAGE_CHECK(c.read(std::string(jage::assets::kTextureTablePath), bytes, error) && !bytes.empty());
        jage::assets::TextureTable ttable;
        JAGE_CHECK(jage::assets::parse_texture_table(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), ttable, error));
        const auto det_it = ttable.textures.find("detail.png");
        JAGE_CHECK(det_it != ttable.textures.end() && !det_it->second.keys.empty());
        if (det_it != ttable.textures.end() && !det_it->second.keys.empty()) {
            const jage::assets::DerivationCache rel_cache("cache/derived");
            const std::string blob_path = rel_cache.path_of(det_it->second.keys.front());
            std::vector<std::uint8_t> blob;
            JAGE_CHECK(c.read(blob_path, blob, error) && blob.size() > 8u && std::memcmp(blob.data(), "JAGETEX3", 8) == 0);
        }
    }

    // Removing the referenced CustomFunction .hlsl file fails the build cleanly naming it.
    JAGE_CHECK(p::remove_file(hlsl_path));
    {
        b::BuildOptions o;
        o.project = project;
        o.platform = b::host_platform();
        o.out = p::join(dir, "out-missing-hlsl");
        o.runtime = runtime;
        b::BuildResult br;
        std::string err;
        JAGE_CHECK(!b::build_project(o, br, err) && err.find("terrain_helper.hlsl") != std::string::npos);
    }
    JAGE_CHECK(p::write_text(hlsl_path, "void TerrainHelper_float(float3 Albedo, float4 Tint, out float3 Out) { Out = Albedo * Tint.rgb; }\n"));

    // When the host player runtime draws (runtime.json "shaders": "precompiled" and "graphics" != "none"), run real shader census and verify TerrainGraph/Holes + census.key invalidation.
    const std::string host_rt = JAGE_PLAYER_RUNTIME_DIR;
    std::string runtime_graphics;
    const bool runtime_has_census = runtime_has_shader_census(host_rt, runtime_graphics);
    if (jage::shaders::compiler_available() && runtime_has_census &&
        jage::test::require_graphics_device(b::detail::graphics_device_present(), "the client build's shader census of the terrain surface material")) {
        const std::string host_plat = b::host_platform();
        auto run_cli_build = [&](const std::string& out_dir, std::string& out_census_key, std::string& state_text) {
            p::ProcessResult res;
            const std::string_view args[] = {"build", project, "--platform", host_plat, "--out", out_dir, "--runtime", host_rt};
            const bool ok = jage::test::run_process(JAGE_CLI_BINARY, args, res, 0);
            if (!ok) std::printf("    cli build failed: %s\n%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
            JAGE_CHECK(ok);
            JAGE_CHECK(p::read_text(p::join(project, "cache/build/state-" + host_plat + ".json"), state_text));
            j::Value sv;
            j::ParseError pe;
            JAGE_CHECK(j::parse(state_text, sv, pe));
            const j::Value* cs = sv.find("census");
            const j::Value* ck = cs != nullptr ? cs->find("key") : nullptr;
            JAGE_CHECK(ck != nullptr && ck->type() == j::Type::String && !ck->as_string().empty());
            out_census_key = ck != nullptr ? ck->as_string() : std::string();
        };
        std::string key1, state1, key2, state2, key3, state3;
        run_cli_build(p::join(dir, "census1"), key1, state1);
        JAGE_CHECK(state1.find("fsTerrain") != std::string::npos && state1.find("fsTerrainHoles") != std::string::npos);
        // Edit surface_material in layers.json -> census.key must change.
        JAGE_CHECK(p::write_text(layers_path, make_layers_json("terrain_hook_alt.material.json")));
        run_cli_build(p::join(dir, "census2"), key2, state2);
        JAGE_CHECK(!key1.empty() && !key2.empty() && key2 != key1);
        // Set streaming.client.terrain_surface_material override in project.json -> census.key must change again.
        {
            sc::Project proj;
            std::string error;
            JAGE_CHECK(proj.open(project, error));
            j::Value* st = proj.settings().find("streaming");
            j::Value* cl = st != nullptr ? st->find("client") : nullptr;
            JAGE_CHECK(cl != nullptr);
            if (cl != nullptr) cl->set("terrain_surface_material", j::Value("terrain_hook.material.json"));
            JAGE_CHECK(proj.save(error));
        }
        // a graph's functions in a file named by its id, in one a sub-graph of another folder names from the graph's folder, and in one without a shader's ending
        const std::string graphs = p::join(assets_dir, "graphs"), effects = p::join(assets_dir, "effects");
        JAGE_CHECK(p::create_directories(p::join(graphs, "parts")) && p::create_directories(effects));
        JAGE_CHECK(p::write_text(p::join(effects, "tide.hlsl"), "void Tide_float(float3 In, out float3 Out) { Out = In * 0.5; }\n"));
        JAGE_CHECK(p::write_text(p::join(graphs, "foam.hlsl"), "void Foam_float(out float3 Out) { Out = float3(0.25, 0.25, 0.25); }\n"));
        JAGE_CHECK(p::write_text(p::join(graphs, "grain.cginc"), "void Grain_float(float3 In, out float3 Out) { Out = saturate(In); }\n"));
        const auto listed_id = [&project](const char* path) {
            jage::assets::Database db(project);
            JAGE_CHECK(db.open());
            db.scan();
            const auto record = db.find_path(path);
            JAGE_CHECK(record != nullptr && db.save());
            return record != nullptr ? record->id.str() : std::string();
        };
        const std::string tide = listed_id("effects/tide.hlsl");
        const auto function = [](const std::string& id, const std::string& file, const char* name, const char* inputs) {
            return R"({"id": ")" + id + R"(", "kind": "CustomFunction", "settings": {"source_type": "file", "file": ")" + file + R"(", "function": ")" + name + R"(", "inputs": [)" + inputs +
                   R"(], "outputs": [{"id": 1, "name": "Out", "type": "vector3"}]}})";
        };
        constexpr const char* kIn = R"({"id": 0, "name": "In", "type": "vector3"})";
        const std::string head = R"({"format": "jage-shadergraph", "version": 1, "name": "functions", "properties": [], "kind": ")";
        JAGE_CHECK(p::write_text(p::join(graphs, "parts/foam.shadersubgraph.json"),
                                 head + R"(subgraph", "nodes": [)" + function("own", "foam.hlsl", "Foam", "") +
                                     R"(, {"id": "out", "kind": "SubGraphOutput", "settings": {"outputs": [{"id": 1, "name": "Out", "type": "vector3"}]}}], "edges": [{"from": ["own", 1], "to": ["out", 1]}]})"));
        JAGE_CHECK(p::write_text(p::join(graphs, "functions.shadergraph.json"),
                                 head + R"(shader", "target": {"material": "unlit", "surface": "opaque"}, "nodes": [{"id": "colour", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.BaseColor"}}, )" +
                                     R"({"id": "foam", "kind": "SubGraph", "settings": {"subgraph": "parts/foam.shadersubgraph.json", "interface": {"inputs": [], "outputs": [{"id": 1, "name": "Out", "type": "vector3"}]}}}, )" +
                                     function("tide", "guid:" + tide, "Tide", kIn) + ", " + function("grain", "grain.cginc", "Grain", kIn) +
                                     R"(], "edges": [{"from": ["foam", 1], "to": ["tide", 0]}, {"from": ["tide", 1], "to": ["grain", 0]}, {"from": ["grain", 1], "to": ["colour", 0]}], "fragment_blocks": ["colour"]})"));
        JAGE_CHECK(p::write_text(p::join(assets_dir, "functions.material.json"), R"({"shader": "ShaderGraph", "graph": "graphs/functions.shadergraph.json", "properties": {}})"));
        JAGE_CHECK(!listed_id("functions.material.json").empty());
        // the build plays its player, which fails for a shader the pack lacks
        run_cli_build(p::join(dir, "census3"), key3, state3);
        JAGE_CHECK(!key3.empty() && key3 != key2);
        b::Content functions;
        std::string error;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(functions.open(p::join(dir, "census3"), b::trusted_manifest_key(), error));
        for (const std::string file : {"assets/effects/tide.hlsl", "assets/graphs/foam.hlsl"}) {
            const bool recorded = !functions.read(file, bytes, error) && functions.read(file + ".jagefn", bytes, error) && !bytes.empty();
            if (!recorded) std::printf("    %s has no record: %s\n", file.c_str(), error.c_str());
            JAGE_CHECK(recorded);
        }
        JAGE_CHECK(functions.read("assets/graphs/grain.cginc", bytes, error) && !bytes.empty());
    } else if (runtime_graphics == "none") {
        const std::string host_plat = b::host_platform();
        const std::string out_dir = p::join(dir, "no-census");
        p::ProcessResult res;
        const std::string_view args[] = {"build", project, "--platform", host_plat, "--out", out_dir, "--runtime", host_rt};
        const bool ok = jage::test::run_process(JAGE_CLI_BINARY, args, res, 0);
        if (!ok) std::printf("    cli build failed: %s\n%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
        JAGE_CHECK(ok);
        JAGE_CHECK(res.stdout_text.find("shaders: none, this platform's player draws nothing") != std::string::npos);
        JAGE_CHECK(!p::exists(p::join(out_dir, "packs/jage.shaders.jagepack")));
        std::printf("    skipped shader census: host player runtime has graphics=none (no shader census)\n");
    }

    (void)p::remove_directory(dir);
}

// A surface_material Texture2D imported with non-default settings (srgb: false) derives as linear BC7Unorm, strips the source
// PNG, and renders its linear colour (never PackMissing 1x1 white) in the built streaming player with zero warnings or errors.
JAGE_TEST(streaming, surface_material_non_default_import_texture_renders_in_built_game) {
    const jage::test::TempDir dir_tmp_6("build-streaming-surface-import", false);
    const std::string& dir = dir_tmp_6.path();
    sc::WorldReport report;
    const std::string project = world_project(p::join(dir, "project"), report);

    auto write_solid_png = [](const std::string& path, std::uint32_t side, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
        jage::assets::Image img;
        img.width = img.height = side;
        img.format = jage::assets::PixelFormat::RGBA8;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4u);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4u) {
            img.pixels[i + 0] = r; img.pixels[i + 1] = g; img.pixels[i + 2] = b; img.pixels[i + 3] = a;
        }
        return p::write_file(path, jage::assets::encode_png(img));
    };

    const std::string assets_dir = p::join(project, "assets");
    const std::string cfg_dir = p::join(assets_dir, "terrain_layers");
    JAGE_CHECK(p::create_directories(cfg_dir) && p::create_directories(assets_dir));
    JAGE_CHECK(write_solid_png(p::join(cfg_dir, "l0_albedo.png"), 32, 255, 255, 255, 255));
    JAGE_CHECK(write_solid_png(p::join(cfg_dir, "l0_normal.png"), 32, 128, 128, 255, 255));
    JAGE_CHECK(p::write_text(p::join(cfg_dir, "layers.json"),
        R"({"surface_material": "macro_hook.material.json", "layers": [{"index": 0, "albedo": "l0_albedo.png", "normal": "l0_normal.png", "tile_size": 16.0}]})"));

    // Solid dark-blue linear mask; if PackMissing substitutes 1x1 white, R jumps from ~80 to 255.
    JAGE_CHECK(write_solid_png(p::join(assets_dir, "macro_mask.png"), 32, 20, 40, 200, 255));
    const std::string graph_json = R"({
  "format": "jage-shadergraph",
  "version": 1,
  "name": "terrain-linear-mask",
  "kind": "shader",
  "target": {"material": "unlit", "surface": "opaque"},
  "properties": [
    {"id": "p0", "name": "MacroMask", "reference": "_MacroMask", "type": "texture2d", "default": "white", "exposed": true}
  ],
  "nodes": [
    {"id": "b_vpos", "kind": "Block", "settings": {"descriptor": "VertexDescription.Position"}},
    {"id": "b_vnrm", "kind": "Block", "settings": {"descriptor": "VertexDescription.Normal"}},
    {"id": "b_vtgn", "kind": "Block", "settings": {"descriptor": "VertexDescription.Tangent"}},
    {"id": "b_col", "kind": "Block", "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
    {"id": "n_ts", "kind": "TerrainSurface", "settings": {}},
    {"id": "n_ptex", "kind": "Property", "settings": {"property": "p0"}},
    {"id": "n_smp", "kind": "SampleTexture2D", "settings": {"type": "default"}}
  ],
  "edges": [
    {"from": ["n_ptex", 0], "to": ["n_smp", 1]},
    {"from": ["n_ts", 7], "to": ["n_smp", 2]},
    {"from": ["n_smp", 0], "to": ["b_col", 0]}
  ],
  "vertex_blocks": ["b_vpos", "b_vnrm", "b_vtgn"],
  "fragment_blocks": ["b_col"]
})";
    JAGE_CHECK(p::write_text(p::join(assets_dir, "macro_hook.shadergraph.json"), graph_json));
    JAGE_CHECK(p::write_text(p::join(assets_dir, "macro_hook.material.json"),
        R"({"shader": "ShaderGraph", "graph": "macro_hook.shadergraph.json", "properties": {}, "textures": {"_MacroMask": "macro_mask.png"}})"));

    // Mark macro_mask.png with non-default import setting srgb: false in assets.manifest.json.
    {
        jage::assets::Database db(project);
        JAGE_CHECK(db.open());
        (void)db.scan();
        const auto rec = db.find_path("macro_mask.png");
        JAGE_CHECK(rec != nullptr);
        if (rec != nullptr) {
            j::Object settings;
            settings.emplace_back("srgb", j::Value(false));
            JAGE_CHECK(db.set_entry_settings(rec->id, j::Value(std::move(settings))) && db.save_manifest());
        }
    }

    // Boot scene with downward camera and StreamingSource over the 2x2 terrain grid (0..128).
    {
        sc::Project proj;
        std::string error;
        JAGE_CHECK(proj.open(project, error));
        sc::Document main_doc;
        main_doc.set_name("main");
        {
            j::Object tr;
            tr.emplace_back("position", j::Value(j::Array{j::Value(64.0), j::Value(80.0), j::Value(64.0)}));
            tr.emplace_back("rotation", j::Value(j::Array{j::Value(-0.70710678), j::Value(0.0), j::Value(0.0), j::Value(0.70710678)}));
            j::Object cam;
            cam.emplace_back("main", j::Value(true));
            cam.emplace_back("fov", j::Value(50.0));
            cam.emplace_back("near", j::Value(0.5));
            cam.emplace_back("far", j::Value(500.0));
            j::Object ss;
            ss.emplace_back("activate_radius", j::Value(static_cast<std::int64_t>(2)));
            ss.emplace_back("load_radius", j::Value(static_cast<std::int64_t>(2)));
            auto& o = main_doc.create("camera", sc::LocalId{});
            o.components["Transform"] = j::Value(std::move(tr));
            o.components["Camera"] = j::Value(std::move(cam));
            o.components["StreamingSource"] = j::Value(std::move(ss));
        }
        std::vector<sc::Issue> issues;
        JAGE_CHECK(main_doc.save(scene_dir(proj, "main"), issues));
        JAGE_CHECK(proj.add_document("main", "scene", true, false, &error));
        j::Object cl;
        cl.emplace_back("world", j::Value("world"));
        cl.emplace_back("terrain_layers", j::Value("assets/terrain_layers/layers.json"));
        j::Object st;
        st.emplace_back("client", j::Value(std::move(cl)));
        proj.settings().set("streaming", j::Value(std::move(st)));
        JAGE_CHECK(proj.save(error));
        jage::build::testing::list_sources(project);
    }

    const std::string host_rt = JAGE_PLAYER_RUNTIME_DIR;
    if (!jage::shaders::compiler_available() || !p::exists(p::join(host_rt, "runtime.json"))) {
        (void)p::remove_directory(dir);
        return;
    }
    // without a device the packs are still checked: the client builds without its shaders and the draw below is left out
    std::string host_graphics;
    const bool drawn = !runtime_has_shader_census(host_rt, host_graphics) ||
                       jage::test::require_graphics_device(b::detail::graphics_device_present(), "the built game's draw of the derived surface texture");
    const std::string runtime = drawn ? host_rt : b::testing::undrawn_runtime(host_rt, p::join(dir, "undrawn-runtime"));

    const std::string host_plat = b::host_platform();
    const std::string out_dir = p::join(dir, "built");
    p::ProcessResult bres;
    const std::string_view bargs[] = {"build", project, "--platform", host_plat, "--out", out_dir, "--runtime", runtime, "--development", "--json"};
    const bool bok = jage::test::run_process(JAGE_CLI_BINARY, bargs, bres, 0);
    if (!bok) std::printf("    cli build failed: %s\n%s\n", bres.stdout_text.c_str(), bres.stderr_text.c_str());
    JAGE_CHECK(bok);
    j::Value bj;
    j::ParseError pe;
    JAGE_CHECK(j::parse(bres.stdout_text, bj, pe));
    const j::Value* exe_v = bj.find("executable");
    JAGE_CHECK(exe_v != nullptr && exe_v->type() == j::Type::String && !exe_v->as_string().empty());
    if (exe_v == nullptr || exe_v->type() != j::Type::String) { (void)p::remove_directory(dir); return; }

    // Confirm source macro_mask.png was stripped from packs and derived as linear (not sRGB) JAGETEX3.
    {
        b::Content c;
        std::string error;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(c.open(out_dir, b::trusted_manifest_key(), error));
        JAGE_CHECK(!c.read("assets/macro_mask.png", bytes, error));
        JAGE_CHECK(c.read(std::string(jage::assets::kTextureTablePath), bytes, error) && !bytes.empty());
        jage::assets::TextureTable ttable;
        JAGE_CHECK(jage::assets::parse_texture_table(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), ttable, error));
        const auto it = ttable.textures.find("macro_mask.png");
        JAGE_CHECK(it != ttable.textures.end() && !it->second.keys.empty());
        if (it != ttable.textures.end() && !it->second.keys.empty()) {
            const jage::assets::DerivationCache rel_cache("cache/derived");
            std::vector<std::uint8_t> blob_bytes;
            jage::assets::TextureBlob blob;
            JAGE_CHECK(c.read(rel_cache.path_of(it->second.keys.front()), blob_bytes, error));
            JAGE_CHECK(jage::assets::deserialize_texture(blob_bytes, blob));
            std::printf("    derived macro_mask format=%u srgb=%d\n", static_cast<unsigned>(blob.format), blob.srgb ? 1 : 0);
            JAGE_CHECK(!blob.srgb && blob.format != jage::rhi::Format::BC7Srgb && blob.format != jage::rhi::Format::BC1Srgb && blob.format != jage::rhi::Format::RGBA8Srgb);
        }
    }

    // Run the built player offscreen when the host runtime ships a shader pack (not Linux's graphics="none") and verify the terrain surface hook reads the shipped linear BC7Unorm blob (not 1x1 white).
    std::string runtime_graphics;
    if (!runtime_has_shader_census(runtime, runtime_graphics)) {
        std::printf("    skipped built-player offscreen draw: host player runtime has graphics=%s (no shader pack)\n",
                    runtime_graphics.empty() ? "unknown" : runtime_graphics.c_str());
    } else {
        const std::string shot = p::join(dir, "shot.png");
        p::ProcessResult pres;
        const std::string_view pargs[] = {"--offscreen", "--no-splash", "--fixed-hz", "60", "--frames", "12", "--size", "64x64", "--screenshot", shot};
        const bool pok = jage::test::run_process(exe_v->as_string(), pargs, pres, 0);
        const std::string combined = pres.stdout_text + "\n" + pres.stderr_text;
        if (!pok) std::printf("    built player failed:\n%s\n", combined.c_str());
        JAGE_CHECK(pok);
        JAGE_CHECK(combined.find("derived it in no form") == std::string::npos);
        JAGE_CHECK(combined.find("did not load") == std::string::npos);
        std::vector<std::uint8_t> png_bytes;
        jage::assets::Image img;
        std::string derr;
        JAGE_CHECK(p::read_file(shot, png_bytes) && jage::assets::decode_image(png_bytes, img, derr) && img.width == 64u && img.height == 64u);
        if (img.width == 64u && img.height == 64u) {
            const std::size_t off = (32u * 64u + 32u) * 4u;
            const std::uint8_t r = img.pixels[off + 0], g = img.pixels[off + 1], bl = img.pixels[off + 2];
            std::printf("    built linear mask pixel=(%u,%u,%u)\n", r, g, bl);
            // Linear (20, 40, 200)/255 through present sRGB encode lands near (80, 110, 228); 1x1 white fallback reads (~255, ~255, ~255).
            JAGE_CHECK(r < 120u && g < 150u && bl > 180u);
        }
    }
    (void)p::remove_directory(dir);
}

#if JAGE_BUILD_TERRAIN
JAGE_TEST(streaming, a_profile_without_mask_maps_strips_layer_mask_pngs_and_omits_mask_blobs) {
    const jage::test::TempDir dir_tmp("streaming-no-masks", false);
    const std::string& dir = dir_tmp.path();
    (void)p::remove_directory(dir);
    const std::string project = p::join(dir, "project");
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{4, 4, 4, 4, 13};
    spec.colliders = sc::Distribution{2, 2, 2, 2, 7};
    spec.terrain = 129;
    spec.paint = 2;
    sc::WorldReport report;
    std::string error;
    JAGE_CHECK(sc::generate_synthetic_world(project, spec, report, error));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/terrain_layers")));
    auto make_png = [](std::uint32_t side, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
        jage::assets::Image img;
        img.width = img.height = side;
        img.format = jage::assets::PixelFormat::RGBA8;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4u);
        for (std::size_t i = 0; i < img.pixels.size(); i += 4u) {
            img.pixels[i + 0] = r; img.pixels[i + 1] = g; img.pixels[i + 2] = b; img.pixels[i + 3] = a;
        }
        return jage::assets::encode_png(img);
    };
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/a0.png"), make_png(32, 128, 128, 128, 255)));
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/a1.png"), make_png(32, 180, 160, 140, 255)));
    JAGE_CHECK(p::write_file(p::join(project, "assets/terrain_layers/m0.png"), make_png(32, 0, 200, 180, 100)));
    const std::string layers_rel = "assets/terrain_layers/layers.json";
    JAGE_CHECK(p::write_text(p::join(project, layers_rel),
                             R"({"height_blend":0.25,"compression":"none","layers":[{"index":0,"albedo":"a0.png","mask":"m0.png"},{"index":1,"albedo":"a1.png"}]})"));
    {
        sc::Project proj;
        JAGE_CHECK(proj.open(project, error));
        JAGE_CHECK(b::set_app_setting(proj.settings(), "bundle_identifier", j::Value("de.silentfuture.jage-test.no-masks"), error));
        j::Object client_o;
        client_o.emplace_back("terrain_layers", j::Value(layers_rel));
        j::Object stream_o;
        stream_o.emplace_back("client", j::Value(std::move(client_o)));
        proj.settings().as_object().emplace_back("streaming", j::Value(std::move(stream_o)));
        j::Object renderer_o;
        renderer_o.emplace_back("terrain_mask_maps", j::Value(false));
        proj.settings().as_object().emplace_back("renderer", j::Value(std::move(renderer_o)));
        JAGE_CHECK(proj.save(error));
    }
    jage::assets::Database db(project);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());

    const std::string runtime = runtime_at(p::join(dir, "runtime"));
    const std::string out = p::join(dir, "out");
    (void)build(project, runtime, out, false);
    const j::Value m = manifest_of(out);
    JAGE_CHECK(listed(m, layers_rel));
    JAGE_CHECK(!listed(m, "assets/terrain_layers/a0.png"));
    JAGE_CHECK(!listed(m, "assets/terrain_layers/a1.png"));
    JAGE_CHECK(!listed(m, "assets/terrain_layers/m0.png"));

    b::Content c;
    JAGE_CHECK(c.open(out, b::trusted_manifest_key(), error));
    std::vector<std::uint8_t> desc_bytes;
    JAGE_CHECK(c.read("streaming/world/" + std::string(jage::terrain::kTerrainLayersFile), desc_bytes, error));
    const std::string desc_text(reinterpret_cast<const char*>(desc_bytes.data()), desc_bytes.size());
    JAGE_CHECK(desc_text.find("mask_key") == std::string::npos);
    (void)p::remove_directory(dir);
}
#endif
