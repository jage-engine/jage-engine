#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/motion_matching.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/parts.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/impulse_response.hpp"
#include "jage/assets/packages.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/effect_chain.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/project_update.hpp"
#include "jage/editor/session.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/tiles.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/sequencer/document.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/test/test.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/credits.hpp"
#include "jage/vegetation/vegetation.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/vfx/vfx.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace c = jage::core;
namespace j = jage::core::json;
namespace sc = jage::scene;

std::string read(const std::string& file) { std::string t; (void)p::read_text(file, t); return t; }
std::string joined(const std::vector<std::string>& lines) { std::string t; for (const std::string& l : lines) t += l + "\n"; return t; }
std::string joined(const std::vector<sc::Issue>& issues) { std::string t; for (const sc::Issue& i : issues) t += i.text() + "\n"; return t; }

// The file's first `"version": n` raised past every engine's; what the file held before is returned.
std::string make_newer(const std::string& file) {
    const std::string was = read(file);
    std::string text = was;
    const std::size_t at = text.find("\"version\": ");
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return was;
    text.replace(at + 11, text.find_first_of(",\n}", at) - at - 11, "99");
    // no write function of the engine makes one: the file goes and comes back
    JAGE_CHECK(p::remove_file(file) && p::write_text(file, text));
    return was;
}
}  // namespace

JAGE_TEST(newer_files, every_document_reader_refuses_a_newer_version_and_says_what_to_do) {
    c::note_project_engine({});
    using Read = std::function<bool(const j::Value&, const std::string&, std::string&)>;
    const std::map<std::string, Read> readers = {
        {"jage-material", [](const j::Value& v, const std::string&, std::string& e) { jage::renderer::MaterialAsset a; return a.from_json(v, e); }},
        {"jage-volume-profile", [](const j::Value& v, const std::string&, std::string& e) { jage::renderer::VolumeProfile a; return a.from_json(v, e); }},
        {"jage-diffusion-profile", [](const j::Value& v, const std::string&, std::string& e) { jage::renderer::DiffusionProfile a; return a.from_json(v, e); }},
        {"jage-shadergraph", [](const j::Value& v, const std::string&, std::string& e) { jage::shadergraph::Graph a; return a.from_json(v, e); }},
        {"jage-vfxgraph", [](const j::Value& v, const std::string&, std::string& e) { jage::vfx::graph::Graph a; return a.from_json(v, e); }},
        {"jage-particles", [](const j::Value& v, const std::string&, std::string& e) { jage::vfx::ParticleAsset a; std::vector<std::string> i; const bool ok = jage::vfx::asset_from_json(v, a, i); e = joined(i); return ok; }},
        {"jage-anim-graph", [](const j::Value& v, const std::string&, std::string& e) { jage::animation::Graph a; std::vector<std::string> i; const bool ok = jage::animation::graph_from_json(v, a, i); e = joined(i); return ok; }},
        {"jage-avatar", [](const j::Value& v, const std::string&, std::string& e) { jage::animation::Avatar a; return jage::animation::avatar_from_json(v, a, e); }},
        {"jage-avatar-mask", [](const j::Value& v, const std::string&, std::string& e) { jage::animation::AvatarMask a; return jage::animation::mask_from_json(v, a, e); }},
        {"jage-skeleton-profile", [](const j::Value& v, const std::string&, std::string& e) { jage::animation::Profile a; return jage::animation::profile_from_json(v, a, e); }},
        {"jage-clip", [](const j::Value& v, const std::string&, std::string& e) { jage::animation::ClipSource a; return jage::animation::clip_from_json(v, a, e); }},
        {"jage-pose-db", [](const j::Value& v, const std::string&, std::string& e) { jage::animation::PoseDbDocument a; return jage::animation::pose_database_from_json(v, a, e); }},
        {"jage-part-catalog", [](const j::Value& v, const std::string&, std::string& e) { jage::animation::PartCatalog a; return jage::animation::catalog_from_json(v, a, e); }},
        {"jage-move-modifier", [](const j::Value& v, const std::string&, std::string& e) { jage::animation::MoveModifier a; std::vector<std::string> i; const bool ok = jage::animation::modifier_from_json(v, a, i); if (!i.empty()) e = i.front(); return ok; }},
        {"jage-physics-material", [](const j::Value&, const std::string& t, std::string& e) { jage::physics::MaterialValues a; std::string s; return jage::physics::parse_physics_material(t, a, s, e); }},
        {"jage-tileset", [](const j::Value&, const std::string& t, std::string& e) { jage::physics::TileSetData a; return jage::physics::parse_tileset(t, a, e); }},
        {"jage-sound-group", [](const j::Value& v, const std::string&, std::string& e) { jage::audio::SoundGroupDesc a; return jage::audio::group_from_json(v, "", {}, a, e); }},
        {"jage-music-track", [](const j::Value& v, const std::string&, std::string& e) { jage::audio::MusicTrackDesc a; return jage::audio::track_from_json(v, "", {}, a, e); }},
        {"jage-audio-mixer", [](const j::Value& v, const std::string&, std::string& e) { return jage::audio::engine().load_mixer(v, e); }},
        {"jage-audio-effects", [](const j::Value& v, const std::string&, std::string& e) { jage::audio::EffectChainDesc a; return jage::audio::chain_from_json(v, a, e); }},
        {"jage-audio-surfaces", [](const j::Value& v, const std::string&, std::string& e) { jage::audio::SurfaceTable a; return jage::audio::surface_table_from_json(v, a, e); }},
        {"jage-localization", [](const j::Value& v, const std::string&, std::string& e) { jage::text::LocalizationSource a; return a.from_json(v, e); }},
        {"jage-language", [](const j::Value& v, const std::string&, std::string& e) { jage::text::LanguageTable a; return a.from_json(v, e); }},
        {"jage-room-description", [](const j::Value& v, const std::string&, std::string& e) { jage::assets::RoomDescription a; return jage::assets::room_description_from_json(v, a, e); }},
        {"jage-credits", [](const j::Value&, const std::string& t, std::string& e) { jage::ui::CreditsFile a; return jage::ui::read_credits(t, a, e); }},
        {"jage-sequence", [](const j::Value&, const std::string& t, std::string& e) { jage::sequencer::Document a; return jage::sequencer::load_document(t, "x.sequence.json", a, e); }},
        {"jage-package-lock", [](const j::Value&, const std::string& t, std::string& e) { jage::assets::PackageLock a; return jage::assets::parse_package_lock(t, a, e); }},
    };
    for (const auto& [tag, reader] : readers) {
        const std::string text = "{\"format\": \"" + tag + "\", \"version\": 99, \"id\": \"x\", \"name\": \"x\"}";
        j::Value v;
        j::ParseError pe;
        std::string error;
        JAGE_CHECK(j::parse(text, v, pe));
        const bool ok = reader(v, text, error);
        const bool told = error.find("written by a newer engine") != std::string::npos && error.find("version 99") != std::string::npos && error.find("open the project with that newer engine") != std::string::npos;
        if (ok || !told) std::printf("    %s: %s, \"%s\"\n", tag.c_str(), ok ? "read" : "refused", error.c_str());
        JAGE_CHECK(!ok && told);
    }
}

JAGE_TEST(newer_files, a_newer_terrain_or_vegetation_file_is_refused_with_the_same_words) {
    const auto newer = [](const char* magic) {
        std::vector<std::uint8_t> b(256, 0);
        std::memcpy(b.data(), magic, 8);
        b[8] = 9;
        return b;
    };
    std::string error;
    const auto told = [&] { const bool ok = error.find("written by a newer engine") != std::string::npos && error.find("version 9") != std::string::npos; if (!ok) std::printf("    \"%s\"\n", error.c_str()); error.clear(); return ok; };
    sc::HeightsHead head;
    std::vector<std::uint8_t> bytes = newer("JAGEHGHT");
    std::memcpy(&head, bytes.data(), sizeof head);
    JAGE_CHECK(!sc::check_heights_head(head, error) && told());
    std::span<const std::uint8_t> indices;
    JAGE_CHECK(!sc::check_paint(newer("JAGEPANT"), 8, 1, indices, error) && told());
    std::vector<std::uint8_t> cut;
    std::uint32_t count = 0;
    JAGE_CHECK(!sc::check_holes(newer("JAGEHOLE"), 8, cut, count, error) && told());
    std::uint32_t quads = 0;
    JAGE_CHECK(!jage::vegetation::check_cells_head(newer("JAGEVEGC"), quads, indices, error) && told());
}

// Every write function of the engine meets the same file: its bytes stay, whatever the caller meant to put there.
JAGE_TEST(newer_files, no_write_function_replaces_a_file_of_a_newer_engine) {
    const jage::test::TempDir dir("newer-writes");
    std::string heights(64, '\0');
    std::memcpy(heights.data(), "JAGEHGHT", 8);
    heights[8] = 2;
    std::string blend = heights, ground(64, '\0');  // the ground of corridors has its version behind four letters
    std::memcpy(blend.data(), "JAGEBLND", 8);
    std::memcpy(ground.data(), "SFCG", 4);
    ground[4] = 5;
    const std::map<std::string, std::string> files = {
        {"a.material.json", R"({"format": "jage-material", "version": 4})"},
        {"b.shadergraph.json", "{\n  \"version\": 2,\n  \"format\": \"jage-shadergraph\"\n}"},
        {"assets.manifest.json", R"({"version": 2, "entries": []})"},
        {"terrain.layers.json", R"({"format": 2, "layer_size": 4})"},
        {"terrain.heights", heights},
        {"terrain.blend", blend},
        {"corridors.base", ground},
    };
    const std::string text = "{\"format\": \"jage-material\", \"version\": 3}";
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    for (const auto& [name, held] : files) {
        const std::string file = dir.child(name), other = dir.child("other");
        JAGE_CHECK(p::write_text(file, held));
        std::string error;
        JAGE_CHECK(!p::write_text(file, text) && read(file) == held);
        JAGE_CHECK(!p::write_file(file, bytes) && read(file) == held);
        JAGE_CHECK(!p::write_file_below(dir.path(), name, bytes, error) && error.find("newer engine") != std::string::npos && read(file) == held);
        JAGE_CHECK(p::write_text(other, text) && !p::replace_file(other, file) && read(file) == held);
        JAGE_CHECK(p::write_text(other, text) && !p::rename(other, file, &error) && read(file) == held);
        JAGE_CHECK(p::write_text(other, text) && !p::replace_flushed_file(other, file) && !p::exists(other) && read(file) == held);
        // the two that copy need a free name, and say that the name is taken
        bool there = false;
        JAGE_CHECK(p::write_text(other, text) && !p::copy_file(other, file) && read(file) == held);
        p::HeldFolder folder;
        JAGE_CHECK(folder.open(dir.path(), error));
        JAGE_CHECK(!folder.write_below(name, bytes, error) && error.find("newer engine") != std::string::npos && read(file) == held);
        JAGE_CHECK(!folder.copy_below(other, name, there, nullptr, error) && there && read(file) == held);
        p::OutputFile out;
        JAGE_CHECK(!out.open(file) && read(file) == held);
        ed::FileTransactionHost host;
        host.root = std::make_shared<const p::ResolvedRoot>(dir.path());
        host.kept = dir.child("kept");
        ed::FilePlan plan("Edit");
        plan.write(name, text, c::content_hash(held));
        ed::FileResult result;
        (void)ed::FileTransaction::apply(host, plan, result);
        JAGE_CHECK(!result.ok && result.text().find("newer engine") != std::string::npos && read(file) == held);
    }
    // the engine's own version and another program's file are written as ever
    const std::string own = dir.child("c.material.json");
    JAGE_CHECK(p::write_text(own, text) && p::write_text(own, text + "\n") && read(own) == text + "\n");
    JAGE_CHECK(p::write_text(dir.child("package.json"), R"({"version": 99})") && p::write_text(dir.child("package.json"), "{}"));
}

// A scene whose scene.json, or one component of one object, is newer: not loaded, and no save by any way touches a file of it.
JAGE_TEST(newer_files, a_newer_scene_or_component_is_neither_loaded_nor_saved_over) {
    const jage::test::TempDir dir("newer-scene");
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "Newer", error));
    const std::string scene = dir.child("scenes/main"), scene_file = p::join(scene, "scene.json");
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.run("scene.open", j::Value(j::Object{{"name", j::Value("main")}})).ok);
    JAGE_CHECK(s.run("entity.create", j::Value(j::Object{{"name", j::Value("Mine")}})).ok && s.run("scene.save", j::Value(j::Object{})).ok);
    std::vector<p::FileInfo> objects;
    JAGE_CHECK(p::list_directory(p::join(scene, "objects"), objects) && !objects.empty());
    if (objects.empty()) return;
    JAGE_CHECK(s.run("entity.create", j::Value(j::Object{{"name", j::Value("Unsaved")}})).ok);
    // the colleague's newer editor saved the scene meanwhile
    const std::string was = make_newer(scene_file);
    const std::string held = read(scene_file);
    for (const char* command : {"scene.save", "scene.save-all"}) {
        const ed::CommandResult r = s.run(command, j::Value(j::Object{{"overwrite", j::Value(true)}}));
        if (r.ok || r.error.find("newer engine") == std::string::npos) std::printf("    %s: %s\n", command, r.error.c_str());
        JAGE_CHECK(!r.ok && r.error.find("newer engine") != std::string::npos && read(scene_file) == held);
    }
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(!d.load(scene, issues) && joined(issues).find("jage-scene version 99") != std::string::npos && joined(issues).find(scene_file) != std::string::npos);
    JAGE_CHECK(p::remove_file(scene_file) && p::write_text(scene_file, was));

    const std::string object = p::join(scene, "objects/" + objects.front().name), text = read(object);
    std::string newer = text;
    const std::size_t none = newer.find("\"components\": {}");
    JAGE_CHECK(none != std::string::npos);
    if (none == std::string::npos) return;
    newer.replace(none, 16, "\"components\": {\"Transform\": {\"$v\": 77}}");
    JAGE_CHECK(p::write_text(object, newer));
    issues.clear();
    sc::Document again;
    JAGE_CHECK(!again.load(scene, issues) && joined(issues).find("version 77") != std::string::npos && joined(issues).find(objects.front().name) != std::string::npos);
    issues.clear();
    sc::Document replacing;
    (void)replacing.create("Replacing", {});
    JAGE_CHECK(!replacing.save(scene, issues) && read(object) == newer && read(scene_file) == was);
    std::vector<p::FileInfo> after;
    JAGE_CHECK(p::list_directory(p::join(scene, "objects"), after) && after.size() == objects.size());
}

// A singleton of the scene file a newer engine wrote: the scene does not load, and a settings command of this engine does not put its own version over it.
JAGE_TEST(newer_files, a_newer_singleton_refuses_its_scene_on_load_and_on_save) {
    const jage::test::TempDir dir("newer-singleton");
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "Newer", error));
    const std::string scene = dir.child("scenes/main"), scene_file = p::join(scene, "scene.json");
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.run("scene.open", j::Value(j::Object{{"name", j::Value("main")}})).ok);
    std::string held = read(scene_file);
    const std::size_t none = held.find("\"singletons\": {}");
    JAGE_CHECK(none != std::string::npos);
    if (none == std::string::npos) return;
    held.replace(none, 16, "\"singletons\": {\"NavSettings\": {\"$v\": 77, \"later\": true}}");
    JAGE_CHECK(p::write_text(scene_file, held));
    // the open document gets this engine's settings, as the navigation commands set them
    JAGE_CHECK(s.apply(sc::cmd_set_singleton("NavSettings", j::Value(j::Object{}))).ok);
    JAGE_CHECK(s.run("entity.create", j::Value(j::Object{{"name", j::Value("Mine")}})).ok && s.active()->dirty);
    for (const char* command : {"scene.save", "scene.save-all"}) {
        const ed::CommandResult r = s.run(command, j::Value(j::Object{{"overwrite", j::Value(true)}}));
        if (r.ok || r.error.find("newer engine") == std::string::npos) std::printf("    %s: %s\n", command, r.error.c_str());
        JAGE_CHECK(!r.ok && r.error.find("component NavSettings version 77") != std::string::npos && read(scene_file) == held);
    }
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(!d.load(scene, issues) && joined(issues).find("component NavSettings version 77") != std::string::npos && joined(issues).find(scene_file) != std::string::npos);
    JAGE_CHECK(std::any_of(issues.begin(), issues.end(), [](const sc::Issue& i) { return i.newer; }));
}

// A version that stands behind a nested member, or behind the first 4 KB: the file is known all the same, and nothing replaces it.
JAGE_TEST(newer_files, a_version_behind_a_nested_member_or_the_first_bytes_is_still_seen) {
    const jage::test::TempDir dir("newer-behind");
    const std::string own = "{\"format\": \"jage-material\", \"version\": 3}";
    const std::string texts[] = {
        "{\"textures\": {\"version\": 1, \"list\": [\"}\", {\"a\": \"\\\"\"}]}, \"version\": 99, \"format\": \"jage-material\"}",
        "{\"note\": \"" + std::string(2 * c::kFormatHead, 'x') + "\", \"format\": \"jage-material\", \"version\": 99}",
        "{\"rows\": [" + std::string(c::kFormatHead, ' ') + "{\"version\": 1}], \"version\": 99, \"format\": \"jage-material\"}",
    };
    for (const std::string& text : texts) {
        const std::string file = dir.child("a.material.json");
        std::string why;
        bool cut = false;
        JAGE_CHECK(c::newer_file(file, text, why, &cut) && !cut && why.find("jage-material version 99") != std::string::npos);
        JAGE_CHECK((p::remove_file(file) || !p::exists(file)) && p::write_text(file, text));
        JAGE_CHECK(p::newer_engine_file(file, why) && !p::write_text(file, own) && read(file) == text);
        JAGE_CHECK(p::remove_file(file));
    }
    // a nested version alone is no version of the file, and the head says when it does not hold the answer
    std::string why;
    bool cut = false;
    JAGE_CHECK(!c::newer_file("a.material.json", "{\"format\": \"jage-material\", \"inner\": {\"version\": 99}, \"version\": 3}", why, &cut) && !cut);
    JAGE_CHECK(!c::newer_file("a.material.json", std::string_view(texts[1]).substr(0, c::kFormatHead), why, &cut) && cut);
    JAGE_CHECK(!c::newer_file("package.json", "{\"version\": 99, \"dependencies\": {}}", why, &cut) && !cut);
}

// The five the list lacked: each reader says the one sentence, and none of them tells anybody to delete the file.
JAGE_TEST(newer_files, the_formats_listed_later_are_refused_by_their_readers_and_kept_by_the_writers) {
    c::note_project_engine({});
    const jage::test::TempDir dir("newer-later");
    for (const char* tag : {"jage-shader-globals", "jage-package-links", "jage-annotation", "jage-settings", "jage-hlod-index"}) {
        const std::string text = "{\"format\": \"" + std::string(tag) + "\", \"version\": 99, \"globals\": {}, \"links\": [], \"settings\": []}";
        const std::string file = dir.child(std::string(tag) + ".json");
        std::string why;
        JAGE_CHECK(p::write_text(file, text) && p::newer_engine_file(file, why) && why.find(std::string(tag) + " version 99") != std::string::npos);
        JAGE_CHECK(!p::write_text(file, "{}") && read(file) == text);
    }
    const std::string project = dir.child("links");
    const std::string links = "{\"format\": \"jage-package-links\", \"version\": 99, \"links\": []}";
    std::vector<jage::assets::PackageLink> rows;
    std::string error;
    JAGE_CHECK(p::create_directories(p::join(project, "cache/packages")) && p::write_text(p::join(project, jage::assets::kPackageLinksFile), links));
    JAGE_CHECK(!jage::assets::read_package_links(project, rows, error) && error.find("written by a newer engine") != std::string::npos && error.find("delete") == std::string::npos);
    JAGE_CHECK(read(p::join(project, jage::assets::kPackageLinksFile)) == links);
}

JAGE_TEST(newer_files, a_newer_project_or_manifest_does_not_open_and_stays) {
    const jage::test::TempDir dir("newer-project");
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "Newer", error));
    const std::string file = dir.child("project.json");
    sc::Project open;
    JAGE_CHECK(open.open(dir.path(), error));
    const std::string was = make_newer(file), held = read(file);
    JAGE_CHECK(!open.save(error) && read(file) == held);
    sc::Project other;
    JAGE_CHECK(!other.open(dir.path(), error) && error.find("jage-project version 99") != std::string::npos && error.find("project.json") != std::string::npos);
    ed::Session s;
    JAGE_CHECK(!s.open_project(dir.path(), error) && error.find("newer engine") != std::string::npos && read(file) == held);
    JAGE_CHECK(p::remove_file(file) && p::write_text(file, was));

    // the engine a newer project.json names is read and told, there and in every other file's refusal
    const std::string pinned = R"({"format": "jage-project", "version": 99, "name": 7, "documents": {}, "engine": {"version": "9.8.0-dev", "commit": "9f8e7d6c5b4a", "revision": 99999}})";
    const std::string install = "the project names JAGE 9.8.0-dev (9f8e7d6c5b4a): open it with that engine, jage engine install --commit 9f8e7d6c5b4a installs it";
    JAGE_CHECK(p::remove_file(file) && p::write_text(file, pinned));
    JAGE_CHECK(!other.open(dir.path(), error) && error.find("jage-project version 99") != std::string::npos && error.find(install) != std::string::npos);
    c::EnginePin pin;
    JAGE_CHECK(p::read_project_engine_pin(dir.path(), pin, error) && pin.present && pin.commit == "9f8e7d6c5b4a" && pin.revision == 99999);
    ed::ProjectStatusReport status;
    JAGE_CHECK(ed::project_status(dir.path(), status, error) && status.text().find("9f8e7d6c5b4a") != std::string::npos);
    JAGE_CHECK(c::newer_format_text("jage-scene", 99, 4).ends_with(install) && read(file) == pinned);
    JAGE_CHECK(p::remove_file(file) && p::write_text(file, was));
    JAGE_CHECK(other.open(dir.path(), error) && c::newer_format_text("jage-scene", 99, 4).find("9f8e7d6c5b4a") == std::string::npos);

    const std::string manifest = dir.child("assets.manifest.json"), rows = R"({"version": 2, "default_licence": "proprietary", "entries": [], "shelves": []})";
    (void)p::remove_file(manifest);
    JAGE_CHECK(p::write_text(manifest, rows));
    jage::assets::Manifest m;
    JAGE_CHECK(!m.load(manifest));
    (void)m.save();
    JAGE_CHECK(read(manifest) == rows);
}
