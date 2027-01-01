// Development-only scenes: byte-identical shipping output, player scene lookup/load, boot validation, pack layout and shader census (manual 28).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "listed_build.hpp"
#include "shader_census.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/build.hpp"
#include "jage/build/engine_mark.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/packs.hpp"
#include "jage/build/patch.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/shader_globals.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {

namespace b = jage::build;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace s = jage::scene;
using b::testing::listed_build;
using b::testing::listed_collect;

bool has(std::string_view text, std::string_view needle) { return text.find(needle) != std::string_view::npos; }

std::string make_runtime(const std::string& root) {
    JAGE_CHECK(p::create_directories(root));
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"),
                             "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + b::engine_commit_name() +
                                 "\", \"version\": \"" + b::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_text(p::join(root, "jage-player"), "stand-in player"));
    JAGE_CHECK(p::write_text(p::join(root, "jage-player.exe"), "stand-in player"));
    return root;
}

void write_png(const std::string& path, std::uint8_t r, std::uint8_t g, std::uint8_t bl) {
    jage::assets::Image img;
    img.width = 4;
    img.height = 4;
    img.format = jage::assets::PixelFormat::RGBA8;
    img.pixels.resize(4u * 4u * 4u);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) {
        img.pixels[i] = r;
        img.pixels[i + 1] = g;
        img.pixels[i + 2] = bl;
        img.pixels[i + 3] = 255;
    }
    const std::vector<std::uint8_t> encoded = jage::assets::encode_png(img);
    JAGE_CHECK(!encoded.empty());
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(path))));
    JAGE_CHECK(p::write_file(path, encoded));
}

std::string asset_id_of(const std::string& root, std::string_view rel_path) {
    b::testing::list_sources(root);
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    const auto rec = db.find_path(rel_path);
    JAGE_CHECK(rec != nullptr);
    return rec != nullptr ? rec->id.str() : std::string();
}

void collect_tree_bytes(const std::string& base, const std::string& rel, std::map<std::string, std::vector<std::uint8_t>>& out) {
    const std::string dir = rel.empty() ? base : p::join(base, rel);
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(dir, entries));
    std::sort(entries.begin(), entries.end(), [](const p::FileInfo& a, const p::FileInfo& b) { return a.name < b.name; });
    for (const p::FileInfo& e : entries) {
        const std::string child_rel = rel.empty() ? e.name : rel + "/" + e.name;
        const std::string child_full = p::join(base, child_rel);
        if (e.directory) {
            collect_tree_bytes(base, child_rel, out);
        } else {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(child_full, bytes));
            out.emplace(child_rel, std::move(bytes));
        }
    }
}

void write_scene_doc(const s::Project& proj, std::string_view name, std::string_view entity_name,
                     std::string_view material_id, std::string_view extra_material_id = {}, bool sprite_mask = false) {
    s::Document doc;
    doc.set_name(name);
    s::Entity& e = doc.create(entity_name, s::LocalId{});
    e.components["Transform"] = j::Value(j::Object{});
    if (!material_id.empty()) {
        j::Object mr;
        mr.emplace_back("material", j::Value(std::string(material_id)));
        e.components["MeshRenderer"] = j::Value(std::move(mr));
    }
    if (sprite_mask) {
        e.components["SpriteMask"] = j::Value(j::Object{});
    }
    if (!extra_material_id.empty()) {
        s::Entity& shared = doc.create("SharedRef", s::LocalId{});
        shared.components["Transform"] = j::Value(j::Object{});
        j::Object mr;
        mr.emplace_back("material", j::Value(std::string(extra_material_id)));
        shared.components["MeshRenderer"] = j::Value(std::move(mr));
    }
    std::vector<s::Issue> issues;
    std::string error;
    JAGE_CHECK(proj.save_document(name, doc, issues, error) && issues.empty());
}

void build_base_fixture(const std::string& root) {
    std::string error;
    JAGE_CHECK(s::Project::create(root, "Harbour", error));
    write_png(p::join(root, "assets/shared/albedo.png"), 180, 120, 90);
    JAGE_CHECK(p::write_text(p::join(root, "assets/shared/prop.material.json"),
                             R"({"shader": "Lit", "textures": {"_BaseMap": "shared/albedo.png"}})" "\n"));
    // Dynamically loaded asset referenced by no scene JSON: must keep shipping in both builds.
    write_png(p::join(root, "assets/dynamic/icon.png"), 40, 200, 160);
    const std::string shared_mat_id = asset_id_of(root, "shared/prop.material.json");
    s::Project proj;
    JAGE_CHECK(proj.open(root, error));
    write_scene_doc(proj, "main", "MainRoot", shared_mat_id);
}

void add_two_dev_scenes(const std::string& root) {
    std::string error;
    // Exclusive dev assets referenced only by greybox and art_gym.
    write_png(p::join(root, "assets/dev/grey.png"), 110, 110, 110);
    JAGE_CHECK(p::write_text(p::join(root, "assets/dev/grey.material.json"),
                             R"({"shader": "Lit", "textures": {"_BaseMap": "dev/grey.png"}})" "\n"));
    write_png(p::join(root, "assets/dev/gym.png"), 220, 60, 40);
    JAGE_CHECK(p::write_text(p::join(root, "assets/dev/gym.material.json"),
                             R"({"shader": "Lit", "textures": {"_BaseMap": "dev/gym.png"}})" "\n"));
    const std::string shared_mat_id = asset_id_of(root, "shared/prop.material.json");
    const std::string grey_mat_id = asset_id_of(root, "dev/grey.material.json");
    const std::string gym_mat_id = asset_id_of(root, "dev/gym.material.json");

    s::Project proj;
    JAGE_CHECK(proj.open(root, error));
    JAGE_CHECK(proj.add_document("greybox", "scene", false, false, &error));
    JAGE_CHECK(proj.add_document("art_gym", "scene", false, false, &error));
    for (s::DocumentEntry& d : proj.documents()) {
        if (d.name == "greybox" || d.name == "art_gym") {
            d.ship = false;
            d.ship_development = true;
        }
    }
    JAGE_CHECK(proj.save(error));
    // greybox references both an exclusive dev material and the shared material, plus a SpriteMask.
    write_scene_doc(proj, "greybox", "GreyboxRoot", grey_mat_id, shared_mat_id, true);
    write_scene_doc(proj, "art_gym", "ArtGymRoot", gym_mat_id, {}, false);
}

JAGE_TEST(development_scenes, graph_lookup_matches_the_pack_with_and_without_include_shaders) {
    namespace sg = jage::shadergraph;
    jage::renderer::link_renderer_components();
    const jage::test::TempDir tmp("graph-pack", false);
    b::BuildOptions o;
    o.project = tmp.child("project");
    o.platform = b::host_platform();
    o.runtime = make_runtime(tmp.child("runtime"));
    build_base_fixture(o.project);
    std::string error;
    const auto graph = [&](std::string_view file, std::string_view name) {
        auto g = sg::new_graph(name, sg::TargetMaterial::Lit);
        g.path = "Surfaces";
        JAGE_CHECK(sg::save_graph(p::join(o.project, file), g, error));
    };
    JAGE_CHECK(p::create_directories(p::join(o.project, "assets/library/tiles")));
    graph("assets/library/tiles/pink.shadergraph.json", "Clay");
    graph("assets/code.shadergraph.json", "Frost");
    graph("assets/disused.shadergraph.json", "Sand");
    graph("assets/used.shadergraph.json", "Rock");
    JAGE_CHECK(p::write_text(p::join(o.project, "assets/rock.material.json"),
                           R"({"format":"jage-material","version":2,"name":"Rock","shader":"ShaderGraph","graph":"used.shadergraph.json","properties":{}})"));
    const auto rules = [&](std::string_view json) {
        s::Project project;
        j::Value build;
        j::ParseError pe;
        JAGE_CHECK(project.open(o.project, error) && j::parse(json, build, pe));
        project.settings().set("build", std::move(build));
        JAGE_CHECK(project.save(error));
    };
    const auto pack = [&](const char* folder, bool legacy) {
        o.out = tmp.child(folder);
        b::BuildResult result;
        const bool ok = listed_build(o, result, error);
        JAGE_CHECK(ok);
        if (!ok) return;
        const auto notices = std::count_if(result.warnings.begin(), result.warnings.end(), [](const auto& line) {
            return has(line, "3 unreferenced") && has(line, "build.include_shaders");
        });
        JAGE_CHECK(notices == (legacy ? 1 : 0));
        {
            jage::assets::Database db(o.project);
            JAGE_CHECK(db.open());
            s::LeftOutFiles excluded;
            for (const auto& asset : result.excluded_assets) excluded.paths.push_back("assets/" + asset);
            const auto census = b::read_project_shaders(*db.manifest_snapshot(), *db.resolved_root(), &excluded);
            JAGE_CHECK((census->find("Surfaces/Sand") != nullptr) == legacy);
            JAGE_CHECK(census->find("Surfaces/Clay") && census->find("Surfaces/Frost") && census->find("Surfaces/Rock"));
            const auto play = b::read_project_shaders(*db.manifest_snapshot(), *db.resolved_root());
            const auto* sand = play->find("Surfaces/Sand");
            const auto* rock = play->find("Surfaces/Rock");
            JAGE_CHECK(sand && sand->included == legacy && rock && rock->included);
        }
        b::Content content;
        JAGE_CHECK(content.open(o.out, b::trusted_manifest_key(), error));
        const std::string mount = tmp.child("player");
        content.mount(mount);
        {
            jage::assets::Database db(mount);
            JAGE_CHECK(db.open());
            const auto names = jage::build::read_project_shaders(*db.manifest_snapshot(), *db.resolved_root());
            const auto* clay = names->find("Surfaces/Clay");
            JAGE_CHECK(clay && clay->reference == "library/tiles/pink.shadergraph.json");
            JAGE_CHECK(names->find("Surfaces/Frost") && names->find("Surfaces/Rock"));
            JAGE_CHECK((names->find("Surfaces/Sand") != nullptr) == legacy);
            JAGE_CHECK(p::exists(p::join(mount, "assets/disused.shadergraph.json")) == legacy);
            if (!legacy) {
                const auto message = names->warning("Surfaces/Sand");
                JAGE_CHECK(has(message, "disused.shadergraph.json") && has(message, "build.include_shaders"));
            }
        }
        p::unmount(mount);
    };
    pack("legacy", true);
    rules(R"({"include_shaders":["code.shadergraph.json","library/**"]})");
    pack("selected", false);
    rules(R"({"include_shaders":[]})");
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    JAGE_CHECK(listed_collect(o.project, items, warnings, error));
    JAGE_CHECK(std::count_if(items.begin(), items.end(), [](const auto& it) { return it.key.ends_with(".shadergraph.json"); }) == 1);
    rules(R"({"include_shaders":["absent/**"]})");
    JAGE_CHECK(!listed_collect(o.project, items, warnings, error) && has(error, "absent/**") && has(error, "include_shaders"));
}

JAGE_TEST(development_scenes, a_build_clears_the_shader_check_of_a_killed_build_even_without_a_new_check) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir tmp("check-interrupted");
    b::BuildOptions options;
    options.project = p::join(tmp.path(), "project");
    options.platform = b::host_platform();
    options.runtime = make_runtime(p::join(tmp.path(), "runtime"));
    options.out = p::join(tmp.path(), "out");
    build_base_fixture(options.project);

    // Keep other processes' temp sweeps out of the measurement.
    const std::string root = p::join(tmp.path(), "temp");
    JAGE_CHECK(p::create_directories(root));
    struct Variable {
        std::string name, value;
        bool had;
        Variable(const char* key, const std::string& setting) : name(key), had(p::get_env(name, value)) { JAGE_CHECK(p::set_env(name, setting)); }
        ~Variable() { if (had) (void)p::set_env(name, value); else (void)p::unset_env(name); }
    };
    const Variable dir("TMPDIR", root), temp("TEMP", root), win("TMP", root), keep("JAGE_KEEP_TEST_TEMP", "0");
    const p::ScopedTempDir live("live-check");
    JAGE_CHECK(p::write_text(p::join(options.project, "hold"), "1"));
    const std::string_view args[] = {"check-build", options.project};
    p::Process build;
    JAGE_CHECK(build.start(p::ProgramClass::Engine, p::executable_path(), args));
    std::string pid, sample;
    for (const jage::test::HangDeadline wait; !p::read_text(p::join(options.project, "player"), pid) && wait.open() && build.running();) p::sleep_ns(10'000'000);
    const auto player = static_cast<std::uint32_t>(std::strtoul(pid.c_str(), nullptr, 10));
    JAGE_CHECK(player != 0 && p::process_alive(player));
    JAGE_CHECK(p::read_text(p::join(options.project, "sample-0"), sample) && sample.starts_with("1\n"));
    build.kill();
    for (const jage::test::HangDeadline wait; (build.running() || (player != 0 && p::process_alive(player))) && wait.open();) p::sleep_ns(20'000'000);
    JAGE_CHECK(!build.running() && player != 0 && !p::process_alive(player));
    if (sample.size() < 3) return;
    const std::string scratch = sample.substr(2);
    JAGE_CHECK(p::exists(p::join(scratch, "0/home/pages")));
    b::BuildResult result;
    std::string error;
    JAGE_CHECK(listed_build(options, result, error));
    JAGE_CHECK(!p::exists(scratch) && p::is_directory(live.path()));
}

JAGE_TEST(development_scenes, normal_build_is_byte_identical_and_only_dev_player_loads_extra_scenes) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir tmp("dev-scenes-e2e", false);
    const std::string runtime = make_runtime(p::join(tmp.path(), "runtime"));
    const std::string project = p::join(tmp.path(), "project");
    const std::string out_orig = p::join(tmp.path(), "out-orig");
    const std::string out_ship = p::join(tmp.path(), "out-ship");
    const std::string out_dev = p::join(tmp.path(), "out-dev");

    build_base_fixture(project);

    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.runtime = runtime;
    o.out = out_orig;
    b::BuildResult r_orig;
    std::string error;
    JAGE_CHECK(listed_build(o, r_orig, error));
    JAGE_CHECK(!r_orig.build_id.empty());

    std::map<std::string, std::vector<std::uint8_t>> orig_bytes;
    collect_tree_bytes(out_orig, "", orig_bytes);
    JAGE_CHECK(!orig_bytes.empty());

    // Add two development-only scenes (greybox, art_gym) with exclusive materials/textures, a shared ref and a SpriteMask.
    add_two_dev_scenes(project);

    // Normal shipping build of the extended project must match the original shipping output byte for byte.
    o.out = out_ship;
    o.development = false;
    b::BuildResult r_ship;
    JAGE_CHECK(listed_build(o, r_ship, error));
    JAGE_CHECK(r_ship.build_id == r_orig.build_id);

    std::map<std::string, std::vector<std::uint8_t>> ship_bytes;
    collect_tree_bytes(out_ship, "", ship_bytes);
    JAGE_CHECK(ship_bytes.size() == orig_bytes.size());
    for (const auto& [rel, expected] : orig_bytes) {
        const auto it = ship_bytes.find(rel);
        JAGE_CHECK(it != ship_bytes.end() && it->second == expected);
    }
    b::ChunkIndex idx_orig, idx_ship;
    b::PatchReport pr;
    JAGE_CHECK(b::index_build(out_ship, 0, idx_ship, error) && b::index_build(out_orig, idx_ship.chunk, idx_orig, error));
    JAGE_CHECK(b::estimate_patch(idx_orig, idx_ship, out_ship, b::Store::steam(), pr, error) && pr.download == 0 && pr.changed_packages.empty());

    // Development build ships both extra scenes, their exclusive assets and the stencil flag.
    o.out = out_dev;
    o.development = true;
    b::BuildResult r_dev;
    JAGE_CHECK(listed_build(o, r_dev, error));
    JAGE_CHECK(r_dev.build_id != r_ship.build_id);

    // Mount both builds through Content + scene::Project + SceneManager and verify scene lookup and loading.
    b::Content c_ship, c_dev;
    JAGE_CHECK(c_ship.open(out_ship, b::trusted_manifest_key(), error));
    JAGE_CHECK(c_dev.open(out_dev, b::trusted_manifest_key(), error));
    JAGE_CHECK(!c_ship.development_build() && c_dev.development_build());
    const j::Value* ship_player = c_ship.manifest().find("player");
    const j::Value* dev_player = c_dev.manifest().find("player");
    JAGE_CHECK(ship_player != nullptr && ship_player->find("stencil") == nullptr);
    JAGE_CHECK(dev_player != nullptr && dev_player->find("stencil") != nullptr && dev_player->find("stencil")->as_bool());

    const std::string mount_ship = p::join(tmp.path(), "mount-ship");
    const std::string mount_dev = p::join(tmp.path(), "mount-dev");
    c_ship.mount(mount_ship);
    c_dev.mount(mount_dev);
    struct UnmountGuard {
        std::string a, b;
        ~UnmountGuard() {
            p::unmount(a);
            p::unmount(b);
        }
    } const unmount_guard{mount_ship, mount_dev};

    // Shipping player: main, shared material and dynamic asset present; greybox, art_gym and exclusive dev assets unreachable.
    {
        s::Project shipped_proj;
        JAGE_CHECK(shipped_proj.open(mount_ship, error) && shipped_proj.unknown_keys().empty());
        JAGE_CHECK(shipped_proj.document("main") != nullptr && shipped_proj.loadable("main"));
        JAGE_CHECK(shipped_proj.document("greybox") == nullptr && !shipped_proj.loadable("greybox"));
        JAGE_CHECK(shipped_proj.document("art_gym") == nullptr && !shipped_proj.loadable("art_gym"));
        JAGE_CHECK(p::exists(p::join(mount_ship, "assets/shared/prop.material.json")));
        JAGE_CHECK(p::exists(p::join(mount_ship, "assets/dynamic/icon.png")));
        JAGE_CHECK(!p::exists(p::join(mount_ship, "assets/dev/grey.material.json")));
        JAGE_CHECK(!p::exists(p::join(mount_ship, "assets/dev/grey.png")));
        JAGE_CHECK(!p::exists(p::join(mount_ship, "assets/dev/gym.material.json")));
        JAGE_CHECK(!p::exists(p::join(mount_ship, "assets/dev/gym.png")));
        std::string ship_manifest_text;
        JAGE_CHECK(p::read_text(p::join(mount_ship, "assets.manifest.json"), ship_manifest_text));
        JAGE_CHECK(!has(ship_manifest_text, "dev/grey") && !has(ship_manifest_text, "dev/gym"));

        jage::ecs::World world;
        s::SceneManager mgr(world, std::move(shipped_proj));
        std::vector<s::Issue> issues;
        JAGE_CHECK(mgr.boot(issues) && issues.empty());
        JAGE_CHECK(!mgr.load("greybox", s::LoadMode::Additive, issues).valid());
        issues.clear();
        JAGE_CHECK(!mgr.load("art_gym", s::LoadMode::Additive, issues).valid());
    }

    // Development player: finds and loads main, greybox, art_gym and their exclusive assets.
    {
        s::Project dev_proj;
        JAGE_CHECK(dev_proj.open(mount_dev, error) && dev_proj.unknown_keys().empty());
        JAGE_CHECK(dev_proj.document("main") != nullptr && dev_proj.loadable("main"));
        JAGE_CHECK(dev_proj.document("greybox") != nullptr && dev_proj.loadable("greybox"));
        JAGE_CHECK(dev_proj.document("art_gym") != nullptr && dev_proj.loadable("art_gym"));
        JAGE_CHECK(p::exists(p::join(mount_dev, "assets/dev/grey.material.json")));
        JAGE_CHECK(p::exists(p::join(mount_dev, "assets/dev/gym.material.json")));
        std::string dev_manifest_text;
        JAGE_CHECK(p::read_text(p::join(mount_dev, "assets.manifest.json"), dev_manifest_text));
        JAGE_CHECK(has(dev_manifest_text, "dev/grey.material.json") && has(dev_manifest_text, "dev/gym.material.json"));

        jage::ecs::World world;
        s::SceneManager mgr(world, std::move(dev_proj));
        std::vector<s::Issue> issues;
        JAGE_CHECK(mgr.boot(issues) && issues.empty());
        JAGE_CHECK(mgr.load("greybox", s::LoadMode::Additive, issues).valid() && issues.empty());
        JAGE_CHECK(mgr.load("art_gym", s::LoadMode::Additive, issues).valid() && issues.empty());
    }
}

JAGE_TEST(development_scenes, boot_validation_pack_layout_and_shader_census) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir tmp("dev-scenes-rules", false);
    const std::string runtime = make_runtime(p::join(tmp.path(), "runtime"));
    const std::string project = p::join(tmp.path(), "project");
    build_base_fixture(project);

    // Measure original shipping layout hash before adding development-only scenes.
    std::vector<b::PackItem> orig_items;
    std::vector<std::string> warnings, issues;
    std::string error;
    JAGE_CHECK(listed_collect(project, orig_items, warnings, error));
    const std::string packs_base = R"({
        "format": "jage-packs",
        "version": 1,
        "packs": [
            {"name": "base", "include": [{"type": ["project", "scene", "prefab"]}], "exclude": [{"region": ["greybox", "art_gym"]}]},
            {"name": "content", "include": [{"folder": ["shared", "dynamic"]}]},
            {"name": "dev_tools", "development": true, "include": [{"region": ["greybox", "art_gym"]}, {"folder": "dev"}], "exclude": [{"folder": ["shared", "dynamic"]}]}
        ]
    })";
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), packs_base));
    b::PacksDocument doc;
    JAGE_CHECK(b::load_packs(project, orig_items, doc, issues));
    const b::Assignment orig_assign = b::assign_packs(doc, orig_items, b::host_platform(), false);
    JAGE_CHECK(orig_assign.issues.empty() && !orig_assign.layout_hash.empty());

    // Freeze the shipping layout at the original hash, then add the two dev-only scenes and their exclusive assets.
    const std::string packs_frozen =
        std::string(R"({"format": "jage-packs", "version": 1, "platforms": {")") + b::host_platform() +
        R"(": {"frozen_layout": ")" + orig_assign.layout_hash + R"("}}, "packs": [)" +
        R"({"name": "base", "include": [{"type": ["project", "scene", "prefab"]}], "exclude": [{"region": ["greybox", "art_gym"]}]}, )" +
        R"({"name": "content", "include": [{"folder": ["shared", "dynamic"]}]}, )" +
        R"({"name": "dev_tools", "development": true, "include": [{"region": ["greybox", "art_gym"]}, {"folder": "dev"}], "exclude": [{"folder": ["shared", "dynamic"]}]}]})";
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), packs_frozen));
    add_two_dev_scenes(project);

    // Shipping layout keeps the exact frozen hash and excludes dev_tools; development layout includes dev_tools.
    std::vector<b::PackItem> ship_items, dev_items;
    b::DerivedSources ship_derived, dev_derived;
    b::testing::list_sources(project);
    JAGE_CHECK(b::collect_items(project, ship_items, warnings, error, nullptr, &ship_derived, false));
    JAGE_CHECK(b::collect_items(project, dev_items, warnings, error, nullptr, &dev_derived, true));
    JAGE_CHECK(b::load_packs(project, ship_items, doc, issues));
    const b::Assignment ship_assign = b::assign_packs(doc, ship_items, b::host_platform(), false);
    JAGE_CHECK(ship_assign.issues.empty() && ship_assign.layout_hash == orig_assign.layout_hash);
    const b::Assignment dev_assign = b::assign_packs(doc, dev_items, b::host_platform(), true);
    JAGE_CHECK(dev_assign.issues.empty() && dev_assign.layout_hash != orig_assign.layout_hash);

    // Normal build with frozen_layout succeeds and writes no dev_tools pack; development build ships dev_tools.jagepack.
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.runtime = runtime;
    o.out = p::join(tmp.path(), "out-frozen-ship");
    o.development = false;
    b::BuildResult r;
    JAGE_CHECK(listed_build(o, r, error));
    JAGE_CHECK(std::ranges::none_of(r.packs, [](const b::PackReport& pk) { return pk.name == "dev_tools"; }));

    o.out = p::join(tmp.path(), "out-frozen-dev");
    o.development = true;
    JAGE_CHECK(listed_build(o, r, error));
    JAGE_CHECK(std::ranges::any_of(r.packs, [](const b::PackReport& pk) { return pk.name == "dev_tools"; }));

    // Shader census: other_scenes excludes dev-only scenes in shipping and includes both in development.
    {
        s::Project proj;
        JAGE_CHECK(proj.open(project, error));
        const std::vector<std::string> ship_scenes = b::detail::census_other_scenes(proj, false);
        const std::vector<std::string> dev_scenes = b::detail::census_other_scenes(proj, true);
        std::vector<b::detail::CensusRun> ship_runs, dev_runs;
        std::vector<std::vector<std::string>> kw;
        JAGE_CHECK(b::detail::census_runs(nullptr, project, ship_scenes, {"high"}, ship_runs, kw, error));
        JAGE_CHECK(b::detail::census_runs(nullptr, project, dev_scenes, {"high"}, dev_runs, kw, error));
        JAGE_CHECK(ship_runs.size() == 1 && ship_runs[0].scene.empty());
        JAGE_CHECK(dev_runs.size() == 3 && dev_runs[1].scene == "greybox" && dev_runs[2].scene == "art_gym");
    }

    // Explicit build.shader_census.runs naming a development-only scene is refused in shipping builds and accepted in development builds.
    {
        s::Project proj;
        JAGE_CHECK(proj.open(project, error));
        j::Value spec;
        j::ParseError pe;
        JAGE_CHECK(j::parse(R"({"shader_census": {"runs": [{"scene": "greybox"}]}})", spec, pe));
        proj.settings().set("build", std::move(spec));
        JAGE_CHECK(proj.save(error));

        o.out = p::join(tmp.path(), "out-census-ship");
        o.development = false;
        JAGE_CHECK(!listed_build(o, r, error) && has(error, "greybox") && has(error, "does not ship"));

        o.out = p::join(tmp.path(), "out-census-dev");
        o.development = true;
        JAGE_CHECK(listed_build(o, r, error));

        for (const char* field : {"skip_scenes", "runs"}) {
            const std::string setting = std::string(field) == "runs" ? R"({"runs":[{"scene":"missing-room"}]})" : R"({"skip_scenes":["missing-room"]})";
            JAGE_CHECK(j::parse(setting, spec, pe));
            proj.settings().find("build")->set("shader_census", std::move(spec));
            JAGE_CHECK(proj.save(error));
            JAGE_CHECK(!listed_build(o, r, error) && has(error, "missing-room"));
        }

        proj.settings().erase("build");
        JAGE_CHECK(proj.save(error));
    }

    // Boot and hand-edited project.json validation.
    const std::string proj_file = p::join(project, "project.json");
    std::string valid_proj_text;
    JAGE_CHECK(p::read_text(proj_file, valid_proj_text));

    // Hand-edited ship_development without explicit "ship": false still stays out of shipping builds.
    {
        j::Value pj;
        j::ParseError pe;
        JAGE_CHECK(j::parse(valid_proj_text, pj, pe));
        for (j::Value& d : pj.find("documents")->as_array()) {
            if (d.find("name")->as_string() == "greybox") d.erase("ship");
        }
        JAGE_CHECK(p::write_text(proj_file, j::write(pj) + "\n"));
        s::Project opened;
        JAGE_CHECK(opened.open(project, error));
        const s::DocumentEntry* gb = opened.document("greybox");
        JAGE_CHECK(gb != nullptr && !gb->ship && gb->ship_development);
        JAGE_CHECK(b::collect_items(project, ship_items, warnings, error, nullptr, nullptr, false));
        JAGE_CHECK(std::ranges::none_of(ship_items, [](const b::PackItem& it) { return it.key == "document:greybox"; }));
    }

    // Hand-edited boot scene with ship_development: true is refused.
    {
        j::Value pj;
        j::ParseError pe;
        JAGE_CHECK(j::parse(valid_proj_text, pj, pe));
        for (j::Value& d : pj.find("documents")->as_array()) {
            if (d.find("name")->as_string() == "main") d.set("ship_development", j::Value(true));
        }
        JAGE_CHECK(p::write_text(proj_file, j::write(pj) + "\n"));
        JAGE_CHECK(!b::collect_items(project, ship_items, warnings, error, nullptr, nullptr, false) && has(error, "boot scene main"));
    }

    // Hand-edited persistent scene with ship_development: true is refused.
    {
        j::Value pj;
        j::ParseError pe;
        JAGE_CHECK(j::parse(valid_proj_text, pj, pe));
        for (j::Value& d : pj.find("documents")->as_array()) {
            if (d.find("name")->as_string() == "greybox") d.set("persistent", j::Value(true));
        }
        JAGE_CHECK(p::write_text(proj_file, j::write(pj) + "\n"));
        JAGE_CHECK(!b::collect_items(project, ship_items, warnings, error, nullptr, nullptr, false) && has(error, "persistent scene greybox"));
    }

    // Hand-edited scene setting both ship: true and ship_development: true is refused.
    {
        j::Value pj;
        j::ParseError pe;
        JAGE_CHECK(j::parse(valid_proj_text, pj, pe));
        for (j::Value& d : pj.find("documents")->as_array()) {
            if (d.find("name")->as_string() == "greybox") d.set("ship", j::Value(true));
        }
        JAGE_CHECK(p::write_text(proj_file, j::write(pj) + "\n"));
        JAGE_CHECK(!b::collect_items(project, ship_items, warnings, error, nullptr, nullptr, false) && has(error, "both ship and ship_development"));
    }

    JAGE_CHECK(p::write_text(proj_file, valid_proj_text));
}

}  // namespace

JAGE_TEST(development_scenes, plain_unshipped_keep_assets_report_fonts_and_shader_includes) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir tmp("dev-scenes-keep-and-report", false);
    const std::string project = p::join(tmp.path(), "project");
    const std::string runtime = make_runtime(p::join(tmp.path(), "runtime"));
    build_base_fixture(project);
    add_two_dev_scenes(project);

    std::string error;
    // 1) Plain "ship": false scene (not ship_development): its assets keep shipping so existing games loading by path are never broken.
    write_png(p::join(project, "assets/plain/code_loaded.png"), 12, 180, 90);
    JAGE_CHECK(p::write_text(p::join(project, "assets/plain/code_loaded.material.json"),
                             R"({"shader": "Lit", "textures": {"_BaseMap": "plain/code_loaded.png"}})" "\n"));
    const std::string plain_mat_id = asset_id_of(project, "plain/code_loaded.material.json");
    {
        s::Project proj;
        JAGE_CHECK(proj.open(project, error));
        JAGE_CHECK(proj.add_document("legacy_unshipped", "scene", false, false, &error));
        for (s::DocumentEntry& d : proj.documents()) {
            if (d.name == "legacy_unshipped") { d.ship = false; d.ship_development = false; }
        }
        JAGE_CHECK(proj.save(error));
        write_scene_doc(proj, "legacy_unshipped", "PlainRoot", plain_mat_id);
    }

    // 2) Asset referenced by both a ship_development scene and game code via settings.build.keep_assets keeps shipping (with its texture).
    write_png(p::join(project, "assets/dev/code_shared.png"), 90, 90, 220);
    JAGE_CHECK(p::write_text(p::join(project, "assets/dev/code_shared.material.json"),
                             R"({"shader": "Lit", "textures": {"_BaseMap": "dev/code_shared.png"}})" "\n"));
    const std::string code_shared_id = asset_id_of(project, "dev/code_shared.material.json");
    {
        s::Project proj;
        JAGE_CHECK(proj.open(project, error));
        write_scene_doc(proj, "greybox", "GreyboxRoot", asset_id_of(project, "dev/grey.material.json"), code_shared_id);
        j::Value bset;
        j::ParseError pe;
        JAGE_CHECK(j::parse(R"({"keep_assets": ["dev/code_shared.material.json"]})", bset, pe));
        proj.settings().set("build", std::move(bset));
        JAGE_CHECK(proj.save(error));
    }

    // 3) Fonts only a development scene names stay shipped, named by a shipped stylesheet or by nothing: text falls back to every font of the project.
    const std::string src_font = p::join(JAGE_BUILD_FIXTURES, "../../../../ui/tests/fixtures/fonts/NotoSansHebrew.ttf");
    JAGE_CHECK(p::exists(src_font));
    if (p::exists(src_font)) {
        JAGE_CHECK(p::create_directories(p::join(project, "assets/fonts")));
        JAGE_CHECK(p::copy_file(src_font, p::join(project, "assets/fonts/NotoSansHebrew.ttf")));
        JAGE_CHECK(p::create_directories(p::join(project, "assets/ui")));
        JAGE_CHECK(p::write_text(p::join(project, "assets/ui/hud.uss"), ".hud { font-family: \"Noto Sans Hebrew\"; font-size: 16px; }\n"));
        JAGE_CHECK(p::copy_file(p::join(JAGE_BUILD_FIXTURES, "../../../../ui/tests/fixtures/fonts/NotoNaskhArabic.ttf"), p::join(project, "assets/fonts/NotoNaskhArabic.ttf")));
        const std::string font_id = asset_id_of(project, "fonts/NotoSansHebrew.ttf"), silent_id = asset_id_of(project, "fonts/NotoNaskhArabic.ttf");
        const std::string gb_path = p::join(project, "scenes/greybox/scene.json");
        std::string gb_text;
        JAGE_CHECK(p::read_text(gb_path, gb_text));
        const std::size_t pos = gb_text.rfind('}');
        JAGE_CHECK(pos != std::string::npos);
        gb_text.insert(pos, ", \"dev_font_ref\": \"" + font_id + "\", \"dev_font_fallback\": \"" + silent_id + "\"");
        JAGE_CHECK(p::write_text(gb_path, gb_text));
    }

    // 4) A shader file a shipped one includes stays shipped, though a development scene names it; one nothing shipped includes goes.
    JAGE_CHECK(p::create_directories(p::join(project, "assets/fx/lib")));
    JAGE_CHECK(p::write_text(p::join(project, "assets/fx/glow.slang"), "#include \"lib/noise.slang\"\nfloat glow(float x) { return noise(x); }\n"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/fx/lib/noise.slang"), "#include \"fx/hash.slang\"\nfloat noise(float x) { return hash(x); }\n"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/fx/hash.slang"), "float hash(float x) { return x; }\n"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/fx/unused.slang"), "float unused(float x) { return x; }\n"));
    {
        std::string refs;
        for (const char* file : {"fx/lib/noise.slang", "fx/hash.slang", "fx/unused.slang"}) refs += std::string(refs.empty() ? "" : ", ") + "\"" + asset_id_of(project, file) + "\"";
        const std::string gb_path = p::join(project, "scenes/greybox/scene.json");
        std::string gb_text;
        JAGE_CHECK(p::read_text(gb_path, gb_text) && gb_text.rfind('}') != std::string::npos);
        gb_text.insert(gb_text.rfind('}'), ", \"dev_shader_refs\": [" + refs + "]");
        JAGE_CHECK(p::write_text(gb_path, gb_text));
    }

    b::testing::list_sources(project);
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.runtime = runtime;
    o.out = p::join(tmp.path(), "out-ship");
    o.development = false;
    b::BuildResult r;
    JAGE_CHECK(b::testing::listed_build(o, r, error));

    const auto is_excluded = [&](std::string_view pth) {
        return std::find(r.excluded_assets.begin(), r.excluded_assets.end(), pth) != r.excluded_assets.end();
    };
    JAGE_CHECK(is_excluded("dev/grey.material.json") && is_excluded("dev/grey.png"));
    JAGE_CHECK(is_excluded("dev/gym.material.json") && is_excluded("dev/gym.png"));
    JAGE_CHECK(!is_excluded("plain/code_loaded.material.json") && !is_excluded("plain/code_loaded.png"));
    JAGE_CHECK(!is_excluded("dev/code_shared.material.json") && !is_excluded("dev/code_shared.png"));
    if (p::exists(src_font)) JAGE_CHECK(!is_excluded("fonts/NotoSansHebrew.ttf") && !is_excluded("fonts/NotoNaskhArabic.ttf"));
    JAGE_CHECK(!is_excluded("fx/lib/noise.slang") && !is_excluded("fx/hash.slang") && is_excluded("fx/unused.slang"));

    bool saw_line = false;
    for (const std::string& line : r.report_lines) {
        if (has(line, "excluded development assets") && has(line, "dev/grey.material.json") && has(line, "dev/gym.png")) {
            saw_line = true;
            break;
        }
    }
    JAGE_CHECK(saw_line);
    bool saw_json_ex = false;
    for (const auto& [k, v] : r.report) {
        if (k == "excluded_assets" && v.type() == j::Type::Array) {
            const std::string jt = j::write(v);
            saw_json_ex = has(jt, "dev/grey.material.json") && has(jt, "dev/gym.png") && !has(jt, "dev/code_shared.material.json");
        }
    }
    JAGE_CHECK(saw_json_ex);

    b::Content content;
    JAGE_CHECK(content.open(o.out, b::trusted_manifest_key(), error));
    const std::string mount = p::join(tmp.path(), "mount-keep");
    content.mount(mount);
    struct UnmountOne { std::string m; ~UnmountOne() { p::unmount(m); } } const unmount_one{mount};
    s::Project mounted_proj;
    JAGE_CHECK(mounted_proj.open(mount, error) && mounted_proj.unknown_keys().empty());
    JAGE_CHECK(p::exists(p::join(mount, "assets/plain/code_loaded.material.json")));
    JAGE_CHECK(p::exists(p::join(mount, "assets/plain/code_loaded.png")));
    JAGE_CHECK(p::exists(p::join(mount, "assets/dev/code_shared.material.json")));
    JAGE_CHECK(p::exists(p::join(mount, "assets/dev/code_shared.png")));
    if (p::exists(src_font)) JAGE_CHECK(p::exists(p::join(mount, "assets/fonts/NotoSansHebrew.ttf")) && p::exists(p::join(mount, "assets/fonts/NotoNaskhArabic.ttf")));
    JAGE_CHECK(!p::exists(p::join(mount, "assets/dev/grey.material.json")));
}

// The shader globals' texture, the stencil flag of a plain unshipped scene and a material no shipped scene uses, each beside a development scene.
JAGE_TEST(development_scenes, globals_textures_stencil_and_unknown_shaders_beside_a_development_scene) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir tmp("dev-scenes-beside", false);
    const std::string project = p::join(tmp.path(), "project");
    build_base_fixture(project);
    std::string error;
    write_png(p::join(project, "assets/fx/noise.png"), 30, 60, 90);
    JAGE_CHECK(p::write_text(p::join(project, jage::renderer::kShaderGlobalsFile),
                             std::string("{\"format\": \"") + jage::renderer::kShaderGlobalsFormat + "\", \"version\": 1, \"globals\": {\"_Noise\": {\"texture\": \"" + asset_id_of(project, "fx/noise.png") + "\"}}}\n"));
    const std::string shared_id = asset_id_of(project, "shared/prop.material.json");
    const auto add_scene = [&](const char* name, bool development, std::string_view material, std::string_view second, bool mask) {
        s::Project proj;
        JAGE_CHECK(proj.open(project, error));
        JAGE_CHECK(proj.add_document(name, "scene", false, false, &error));
        for (s::DocumentEntry& d : proj.documents())
            if (d.name == name) { d.ship = false; d.ship_development = development; }
        JAGE_CHECK(proj.save(error));
        write_scene_doc(proj, name, "Root", material, second, mask);
    };
    add_scene("sketch", false, shared_id, {}, true);

    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.runtime = make_runtime(p::join(tmp.path(), "runtime"));
    o.out = p::join(tmp.path(), "out-before");
    b::BuildResult before, after;
    JAGE_CHECK(listed_build(o, before, error));

    JAGE_CHECK(p::create_directories(p::join(project, "assets/dev")));
    JAGE_CHECK(p::write_text(p::join(project, "assets/dev/noise.material.json"), R"({"shader": "Lit", "textures": {"_BaseMap": "fx/noise.png"}})" "\n"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/dev/odd.material.json"), R"({"format": "jage-material", "version": 1, "shader": "No/Such"})" "\n"));
    const std::string noise_id = asset_id_of(project, "dev/noise.material.json"), odd_id = asset_id_of(project, "dev/odd.material.json");
    add_scene("greybox", true, noise_id, odd_id, false);

    o.out = p::join(tmp.path(), "out-after");
    JAGE_CHECK(listed_build(o, after, error));
    JAGE_CHECK(after.excluded_assets == (std::vector<std::string>{"dev/noise.material.json", "dev/odd.material.json"}));
    JAGE_CHECK(std::ranges::none_of(after.warnings, [](const std::string& w) { return has(w, "unknown material shader"); }));
    b::Content content;
    JAGE_CHECK(content.open(o.out, b::trusted_manifest_key(), error));
    const j::Value* player = content.manifest().find("player");
    JAGE_CHECK(player != nullptr && player->find("stencil") != nullptr && player->find("stencil")->as_bool());
    std::map<std::string, std::vector<std::uint8_t>> before_bytes, after_bytes;
    collect_tree_bytes(p::join(tmp.path(), "out-before"), "", before_bytes);
    collect_tree_bytes(o.out, "", after_bytes);
    JAGE_CHECK(!before_bytes.empty() && before_bytes == after_bytes);

    o.out = p::join(tmp.path(), "out-development");
    o.development = true;
    JAGE_CHECK(!listed_build(o, after, error) && has(error, "assets/dev/odd.material.json") && has(error, "unknown material shader"));
}

// The files of a module this engine lacks stay out of a build, which says so in one line and goes on.
JAGE_TEST(development_scenes, files_of_a_missing_tool_module_stay_out_of_the_build) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir tmp("dev-scenes-tools", false);
    const std::string project = p::join(tmp.path(), "project");
    build_base_fixture(project);
    std::string error, text;
    j::Value doc, rows;
    j::ParseError pe;
    JAGE_CHECK(j::parse(R"([{"name":"tailor","path":"../tailor"}])", rows, pe) && p::read_text(p::join(project, "project.json"), text) && j::parse(text, doc, pe));
    jage::assets::PackageLock lock;
    jage::assets::LockedPackage row;
    row.name = "tailor"; row.version = "1.0.0"; row.source = "path"; row.path = "../tailor"; row.tool_files = {{".pattern.json", "Sewing pattern"}};
    lock.roots = jage::assets::package_roots_hash(rows); lock.order = {"tailor"}; lock.packages = {row};
    doc.set("dependencies", std::move(rows));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), j::write(doc)) && p::write_text(p::join(project, "packages.lock.json"), jage::assets::write_package_lock(lock)) &&
               p::create_directories(p::join(project, "assets/wear")) && p::write_text(p::join(project, "assets/wear/coat.pattern.json"), "{}\n") &&
               p::write_text(p::join(project, "assets/wear/coat.json"), "{}\n"));
    b::testing::list_sources(project);
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.runtime = make_runtime(p::join(tmp.path(), "runtime"));
    o.out = p::join(tmp.path(), "out");
    b::BuildResult r;
    const bool built = listed_build(o, r, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built && std::ranges::count_if(r.warnings, [](const std::string& w) { return has(w, "module tailor 1.0.0 is not in this engine: 1 file waits for its tools"); }) == 1);
    JAGE_CHECK(std::ranges::find(r.excluded_assets, "wear/coat.pattern.json") != r.excluded_assets.end() && std::ranges::find(r.excluded_assets, "wear/coat.json") == r.excluded_assets.end());
}

// Bug: a shipped dev/arena lost its mask to the development scene dev above it, and a shipped main took the files of main/greybox below it along.
JAGE_TEST(development_scenes, scene_names_below_each_other_ship_by_their_own_flag) {
    jage::renderer::link_renderer_components();
    const jage::test::TempDir tmp("dev-scenes-below", false);
    const std::string project = p::join(tmp.path(), "project");
    build_base_fixture(project);
    std::string error;
    const std::string shared_id = asset_id_of(project, "shared/prop.material.json");
    const auto add_scene = [&](const char* name, bool development, bool mask) {
        s::Project proj;
        JAGE_CHECK(proj.open(project, error) && proj.add_document(name, "scene", false, false, &error));
        for (s::DocumentEntry& d : proj.documents())
            if (d.name == name) { d.ship = !development; d.ship_development = development; }
        JAGE_CHECK(proj.save(error));
        write_scene_doc(proj, name, "Root", shared_id, {}, mask);
    };
    add_scene("dev/arena", false, true);
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.runtime = make_runtime(p::join(tmp.path(), "runtime"));
    o.out = p::join(tmp.path(), "out-before");
    b::BuildResult r;
    JAGE_CHECK(listed_build(o, r, error));
    add_scene("dev", true, false);
    add_scene("main/greybox", true, false);
    o.out = p::join(tmp.path(), "out-after");
    JAGE_CHECK(listed_build(o, r, error));
    b::Content content;
    JAGE_CHECK(content.open(o.out, b::trusted_manifest_key(), error));
    const j::Value* player = content.manifest().find("player");
    JAGE_CHECK(player != nullptr && player->find("stencil") != nullptr && player->find("stencil")->as_bool());
    std::map<std::string, std::vector<std::uint8_t>> before, after;
    collect_tree_bytes(p::join(tmp.path(), "out-before"), "", before);
    collect_tree_bytes(o.out, "", after);
    JAGE_CHECK(!before.empty() && before == after);
}
