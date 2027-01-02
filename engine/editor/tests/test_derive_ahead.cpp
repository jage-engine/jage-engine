// editor.derive_ahead (manual 10, "Deriving ahead"): the command's cache against what the editor and play derive themselves.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "package_fixture.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/derive_ahead.hpp"
#include "jage/player/start_shaders.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace pl = jage::player;
namespace sc = jage::scene;

namespace {

std::vector<std::uint8_t> noise_png(std::uint32_t side, std::uint32_t salt) {
    a::Image img;
    img.width = img.height = side;
    img.format = a::PixelFormat::RGBA8;
    for (std::uint32_t i = 0; i < side * side; ++i) {
        const std::uint32_t v = (i * 2654435761u) ^ salt;
        img.pixels.insert(img.pixels.end(), {static_cast<std::uint8_t>(v >> 24), static_cast<std::uint8_t>(v >> 16), static_cast<std::uint8_t>(v >> 8), 255});
    }
    return a::encode_png(img);
}

// Two cells of terrain with models, materials and textures of their own, a layer table and a sound.
void make_project(const std::string& dir, const std::string& sources) {
    jage::physics::link_physics_components();
    a::MeshPrimitive quad;
    quad.name = "Quad";
    quad.positions = {{-1, 0, 0}, {1, 0, 0}, {1, 2, 0}, {-1, 2, 0}};
    quad.normals.assign(4, a::Vec3{0, 0, 1});
    quad.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    quad.indices = {0, 1, 2, 0, 2, 3};
    quad.bounds_min = {-1, 0, 0};
    quad.bounds_max = {1, 2, 0};
    a::generate_tangents(quad);
    a::Model model;
    model.meshes.push_back(a::MeshData{quad.name, {quad}});
    a::MaterialData m;
    m.name = "Grey";
    model.materials = {m};
    std::string error;
    JAGE_CHECK(p::create_directories(sources) && p::write_file(p::join(sources, "quad.glb"), a::save_glb(model)) && p::write_file(p::join(sources, "noise.png"), noise_png(64, 7)));
    sc::WorldSpec spec;
    spec.count_x = 2;
    spec.count_z = 1;
    spec.cell = 64;
    spec.entities = sc::Distribution{1, 15, 15, 15, 16};
    spec.colliders = sc::Distribution{1, 3, 3, 3, 4};
    spec.terrain = 65;
    spec.paint = 4;
    spec.render = {p::join(sources, "quad.glb"), p::join(sources, "noise.png")};
    spec.render_copies = 2;
    sc::WorldReport made;
    JAGE_CHECK(sc::generate_synthetic_world(dir, spec, made, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/terrain_layers")) && p::write_file(p::join(dir, "assets/terrain_layers/flat.png"), noise_png(32, 11)));
    JAGE_CHECK(p::write_text(p::join(dir, "assets/terrain_layers/layers.json"),
                             R"({"layers":[{"index":0,"albedo":"flat.png","tile_size":8},{"index":1,"albedo":"flat.png","tile_size":8},{"index":2,"albedo":"flat.png","tile_size":8},{"index":3,"albedo":"flat.png","tile_size":8}]})"));
    a::AudioClip tone;
    tone.channels = 1;
    tone.sample_rate = 48000;
    for (int i = 0; i < 4800; ++i) tone.samples.push_back(static_cast<float>(i % 96) / 96.0f - 0.5f);
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/audio")) && p::write_file(p::join(dir, "assets/audio/tone.wav"), a::encode_wav(tone)));
    sc::Project project;
    JAGE_CHECK(project.open(dir, error));
    j::Value settings, client;
    j::ParseError pe;
    JAGE_CHECK(j::parse(R"({"client":{"world":"world","terrain_layers":"assets/terrain_layers/layers.json"}})", client, pe));
    if (project.settings().type() != j::Type::Object) project.settings() = j::Value(j::Object{});
    project.settings().set("streaming", client);
    JAGE_CHECK(project.save(error));
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
}

// Every derivation of a project's cache by its key, with the digest of its bytes.
std::map<std::string, std::string> derivations(const std::string& dir) {
    std::map<std::string, std::string> out;
    const std::string cache = p::join(dir, "cache/derived");
    std::vector<p::FileInfo> folders, files;
    if (!p::list_directory(cache, folders)) return out;
    for (const p::FileInfo& f : folders) {
        files.clear();
        if (!f.directory || f.name.size() != 2 || !p::list_directory(p::join(cache, f.name), files)) continue;
        for (const p::FileInfo& e : files) {
            std::vector<std::uint8_t> bytes;
            if (e.name.size() == 64 && p::read_file(p::join(p::join(cache, f.name), e.name), bytes)) out[e.name] = jage::core::sha256(bytes).hex();
        }
    }
    return out;
}

void open_and_play(const std::string& dir, const std::function<void(ed::Session&)>& look = {}) {
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(dir, error));
    const ed::CommandResult open = s.run("world.open", j::Value(j::Object{{"world", j::Value("world")}, {"x", j::Value(64.0)}, {"y", j::Value(20.0)}, {"z", j::Value(32.0)}, {"activate", j::Value(2.0)}, {"load", j::Value(2.0)}}));
    if (!open.ok) std::printf("    %s\n", open.error.c_str());
    JAGE_CHECK(open.ok);
    ed::SceneView& v = ed::scene_view(s);
    v.set_size(160, 90);
    const jage::test::HangDeadline deadline(120.0);
    do JAGE_CHECK(v.render_now(error)); while (v.stale() && deadline.open());
    JAGE_CHECK(!v.stale() && s.play(error));
    for (int i = 0; i < 60; ++i) s.tick(1.0f / 60.0f);
    if (look) look(s);
    s.stop();
    s.shutdown();
}

pl::DeriveAheadResult derive(const std::string& dir, jage::core::Work* work = nullptr) {
    pl::DeriveAheadResult r;
    std::string error;
    const bool ok = pl::derive_ahead({.project = dir, .world = "world", .platform = {}, .work = work}, r, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    for (const pl::DeriveFailure& f : r.failures) std::printf("    failed %s: %s\n", f.asset.c_str(), f.reason.c_str());
    JAGE_CHECK(ok);
    return r;
}

// What was compared and what failed, by kind; the shaders' cache is this user's, so a second project finds them there.
std::string counts(const j::Value& v) {
    const j::Value* kinds = v.find("kinds");
    if (kinds == nullptr) return {};
    j::Value out = *kinds;
    for (auto& [name, c] : out.as_object())
        if (name == "shader") c = j::Value(j::Object{{"all", j::Value(c.find("derived")->as_int() + c.find("present")->as_int())}, {"failed", *c.find("failed")}});
    return j::write(out);
}

std::set<std::string> files_below(const std::string& dir) {
    std::set<std::string> out;
    std::vector<p::FileInfo> list;
    if (!p::list_directory(dir, list)) return out;
    for (const p::FileInfo& f : list) {
        if (!f.directory) { out.insert(p::join(dir, f.name)); continue; }
        out.merge(files_below(p::join(dir, f.name)));
    }
    return out;
}

// Every file below `dir` with its size and time and every folder by its name alone: NTFS lists a folder's time late.
std::map<std::string, std::pair<std::uint64_t, std::int64_t>> state_below(const std::string& dir) {
    std::map<std::string, std::pair<std::uint64_t, std::int64_t>> out;
    std::vector<p::FileInfo> list;
    if (!p::list_directory(dir, list)) return out;
    for (const p::FileInfo& f : list) {
        if (!f.directory) { out[p::join(dir, f.name)] = {f.size, f.modified_ns}; continue; }
        out[p::join(dir, f.name)] = {};
        out.merge(state_below(p::join(dir, f.name)));
    }
    return out;
}

// An empty cache of its own; the stages compiled into it go to the usual one, so the tests after it do not compile them again.
struct OwnShaderCache {
    explicit OwnShaderCache(const std::string& own) : dir(own), before(jage::shaders::cache_directory()) { jage::shaders::set_cache_directory(dir); }
    ~OwnShaderCache() {
        jage::shaders::set_cache_directory(before);
        std::size_t given = 0;
        for (const std::string& f : files_below(dir)) {
            const std::string to = p::join(before, f.substr(dir.size() + 1)), part = to + ".derive-ahead";
            if (!p::exists(to) && p::create_directories(p::parent_path(to)) && p::copy_file(f, part) && p::rename(part, to)) ++given;
        }
        std::printf("    %zu files given to the usual shader cache\n", given);
    }
    OwnShaderCache(const OwnShaderCache&) = delete;
    OwnShaderCache& operator=(const OwnShaderCache&) = delete;
    std::string dir, before;
};

// This engine's shader library with a line more in every source: neither a store nor the set the engine brings has a program of it.
void make_changed_library(const std::string& to) {
    const std::string from = jage::shaders::engine_library_path();
    const std::set<std::string> sources = files_below(from);
    JAGE_CHECK(!sources.empty());
    for (const std::string& f : sources) {
        const std::string copy = p::join(to, f.substr(from.size() + 1));
        std::string text;
        JAGE_CHECK(p::read_text(f, text) && p::create_directories(p::parent_path(copy)) && p::write_text(copy, text + "\n// the next engine's library\n"));
    }
}

// A cache file's key is the first field of the compiler's request log.
std::string late_program(const std::string& file, const std::string& log) {
    std::istringstream lines(log);
    for (std::string line; std::getline(lines, line);) {
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos || line.substr(0, tab) + ".bin" != p::file_name(file)) continue;
        const std::size_t status = line.find('\t', tab + 1);
        jage::shaders::CompileRequest q;
        if (status == std::string::npos || !jage::shaders::parse_request_line(std::string_view(line).substr(status + 1), q)) return line;
        std::string name = q.entry;
        for (const std::string& define : q.defines) name += " " + define;
        return name + " (" + std::string(p::file_name(file)) + ")";
    }
    return file;
}

}  // namespace

JAGE_TEST(derive_ahead, a_world_derived_ahead_opens_and_plays_without_a_derivation) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("derive-ahead-open", false);
    const std::string dir = tmp.child("project");
    make_project(dir, tmp.child("sources"));
    const OwnShaderCache cache(tmp.child("shaders"));
    const pl::DeriveAheadResult r = derive(dir);
    for (std::size_t k = 0; k < r.counts.size(); ++k) std::printf("    %s: %u derived, %u there\n", std::string(pl::derive_kind_name(static_cast<pl::DeriveKind>(k))).c_str(), r.counts[k].derived, r.counts[k].present);
    std::printf("    %.1f s\n", r.seconds);
    for (const pl::DeriveKind k : {pl::DeriveKind::World, pl::DeriveKind::Texture, pl::DeriveKind::Mesh, pl::DeriveKind::Shader}) JAGE_CHECK(r.counts[static_cast<std::size_t>(k)].derived > 0);
    JAGE_CHECK(r.failures.empty());
    const auto before = derivations(dir);
    const std::set<std::string> stages = files_below(tmp.child("shaders"));
    const std::uint64_t clips = jage::animation::clip_compressions(), sounds = jage::audio::clips_derived_at_load();
    const std::string log = tmp.child("requests.txt");
    jage::shaders::set_request_log(log);
    open_and_play(dir);
    jage::shaders::set_request_log({});
    std::string requests;
    JAGE_CHECK(p::read_text(log, requests));
    const auto after = derivations(dir);
    std::printf("    %zu derivations ahead, %zu after opening and playing\n", before.size(), after.size());
    JAGE_CHECK(!before.empty() && before == after);
    std::size_t late = 0;
    for (const std::string& f : files_below(tmp.child("shaders"))) if (!stages.contains(f)) { ++late; std::printf("    compiled late: %s\n", late_program(f, requests).c_str()); }
    JAGE_CHECK(!stages.empty() && late == 0);
    JAGE_CHECK(jage::animation::clip_compressions() == clips && jage::audio::clips_derived_at_load() == sounds);
}

// The sun is in the boot scene. A view of the world alone draws the same materials without its shadow.
JAGE_TEST(derive_ahead, the_engines_start_set_covers_the_world_before_its_sun_loads) {
    if (!jage::test::require_native_backend("shader compilation")) return;
    namespace sh = jage::shaders;
    namespace r = jage::rhi;
    const jage::test::TempDir tmp("derive-ahead-start", false);
    const std::string dir = tmp.child("project");
    make_project(dir, tmp.child("sources"));
    (void)derive(dir);  // the world's index names its terrain
    const OwnShaderCache cache(tmp.child("shaders"));
    const sh::TargetInfo* target = sh::target_for_graphics(r::backend_name(r::native_backend()));
    pl::StartShadersDesc desc;
    std::string error;
    JAGE_CHECK(target != nullptr && r::engine_device_tables(target->code, desc.devices, error) && !desc.devices.empty());
    if (desc.devices.empty()) return;
    desc.devices.resize(1);
    desc.projects.push_back(dir);
    std::vector<pl::StartProgram> programs;
    JAGE_CHECK(pl::compile_start_programs(desc, programs, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    std::set<std::string> sun, lean;
    bool lit = false, terrain = false;
    for (const pl::StartProgram& program : programs) {
        if (!program.request.contains("JAGE_PLAIN_LIGHTS=1")) continue;
        sh::CompileRequest q;
        JAGE_CHECK(sh::parse_request_line(program.request, q));
        lit = lit || q.entry.starts_with("fsLit<");
        terrain = terrain || q.entry == "fsTerrain";
        q.site.clear();
        const bool without = std::erase(q.defines, "JAGE_NO_SUN_SHADOW=1") != 0;
        (without ? lean : sun).insert(sh::request_line(q));
    }
    std::printf("    start set: %zu forms with the sun's shadow, %zu without\n", sun.size(), lean.size());
    JAGE_CHECK(lit && terrain && !sun.empty() && sun == lean);
}

JAGE_TEST(derive_ahead, its_entries_are_the_editors_byte_for_byte) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("derive-ahead-bytes", false);
    const std::string ahead = tmp.child("ahead"), opened = tmp.child("opened");
    std::string error;
    make_project(ahead, tmp.child("sources"));
    JAGE_CHECK(jage::test::copy_project(ahead, opened, error));
    (void)derive(ahead);
    open_and_play(opened);
    const auto mine = derivations(ahead), theirs = derivations(opened);
    std::size_t same = 0;
    for (const auto& [key, digest] : theirs) {
        const auto it = mine.find(key);
        same += it != mine.end() && it->second == digest ? 1 : 0;
    }
    std::printf("    %zu of the editor's %zu entries are equal\n", same, theirs.size());
    JAGE_CHECK(!theirs.empty() && same == theirs.size());
}

JAGE_TEST(derive_ahead, a_second_run_finds_every_item_there) {
    if (!jage::test::require_native_backend("shader compilation")) return;
    const jage::test::TempDir tmp("derive-ahead-twice", false);
    const std::string dir = tmp.child("project");
    make_project(dir, tmp.child("sources"));
    const pl::DeriveCount first = derive(dir).total(), second = derive(dir).total();
    std::printf("    first %u derived, %u there; second %u derived, %u there\n", first.derived, first.present, second.derived, second.present);
    JAGE_CHECK(first.derived > 0 && second.derived == 0 && second.failed == 0 && second.present > 0);
}

JAGE_TEST(derive_ahead, a_broken_source_is_named_and_the_others_are_derived) {
    if (!jage::test::require_native_backend("shader compilation")) return;
    const jage::test::TempDir tmp("derive-ahead-broken", false);
    const std::string dir = tmp.child("project");
    make_project(dir, tmp.child("sources"));
    JAGE_CHECK(p::write_text(p::join(dir, "assets/broken.png"), "no picture"));
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    p::ProcessResult res;
    const std::string_view args[] = {"assets", "derive", dir, "--json"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, res) && res.exit_code == 1);
    j::Value v;
    j::ParseError pe;
    JAGE_CHECK(j::parse(res.stdout_text, v, pe));
    const j::Value* failures = v.find("failures");
    JAGE_CHECK(failures != nullptr && failures->as_array().size() == 1 && failures->as_array()[0].find("asset")->as_string() == "broken.png" && !failures->as_array()[0].find("reason")->as_string().empty());
    JAGE_CHECK(v.find("derived") != nullptr && v.find("derived")->as_int() > 0);
}

JAGE_TEST(derive_ahead, the_command_line_and_the_editor_command_count_the_same) {
    if (!jage::test::require_native_backend("shader compilation")) return;
    const jage::test::TempDir tmp("derive-ahead-twins", false);
    const std::string one = tmp.child("one"), two = tmp.child("two");
    std::string error;
    make_project(one, tmp.child("sources"));
    JAGE_CHECK(jage::test::copy_project(one, two, error));
    p::ProcessResult res;
    const std::string_view args[] = {"assets", "derive", one, "--world", "world", "--json"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, res) && res.exit_code == 0);
    j::Value cli;
    j::ParseError pe;
    JAGE_CHECK(j::parse(res.stdout_text, cli, pe));
    ed::Session s;
    s.autosave_enabled = false;
    s.jage_program = JAGE_CLI_BINARY;
    JAGE_CHECK(s.open_project(two, error));
    JAGE_CHECK(!s.run("asset.derive", j::Value(j::Object{{"world", j::Value("--json")}})).ok && !s.run("asset.derive", j::Value(j::Object{{"platform", j::Value("../../elsewhere")}})).ok);
    const ed::CommandResult r = s.run("asset.derive", j::Value(j::Object{{"world", j::Value("world")}, {"wait", j::Value(true)}}));
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    const j::Value* result = r.value.find("result");
    JAGE_CHECK(r.ok && result != nullptr);
    if (result == nullptr) return;
    std::printf("    cli %s\n    editor %s\n", counts(cli).c_str(), counts(*result).c_str());
    JAGE_CHECK(!counts(cli).empty() && counts(cli) == counts(*result));
}

JAGE_TEST(derive_ahead, a_cancelled_run_keeps_what_it_made_and_the_next_one_goes_on) {
    if (!jage::test::require_native_backend("shader compilation")) return;
    const jage::test::TempDir tmp("derive-ahead-cancel", false);
    const std::string whole = tmp.child("whole"), cut = tmp.child("cut");
    std::string error;
    make_project(whole, tmp.child("sources"));
    JAGE_CHECK(jage::test::copy_project(whole, cut, error));
    (void)derive(whole);
    pl::DeriveAheadResult first;
    {
        jage::core::Work work("derive", true);
        std::atomic<bool> ended{false};
        std::thread person([&] {
            while (!ended.load())
                for (const jage::core::WorkState& w : jage::core::running_work())
                    if (w.title == "derive" && (w.step.starts_with("Meshes") || w.step.starts_with("Glyph pages") || w.step.starts_with("Shaders"))) { (void)jage::core::cancel_work(w.id); return; }
        });
        first = derive(cut, &work);
        ended.store(true);
        person.join();
    }
    const auto kept = derivations(cut);
    JAGE_CHECK(first.cancelled && !kept.empty());
    const pl::DeriveAheadResult second = derive(cut);
    const auto all = derivations(cut);
    std::printf("    %zu kept, %zu after the second run\n", kept.size(), all.size());
    JAGE_CHECK(!second.cancelled && all == derivations(whole));
    for (const auto& [key, digest] : kept) JAGE_CHECK(all.contains(key) && all.at(key) == digest);
}

// Bug: one component of the game's own code on an always-loaded object failed the world
struct DeriveAheadTestGate { float value = 0; };
JAGE_TEST(derive_ahead, a_component_of_the_games_code_is_a_note_and_play_finds_its_values) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("derive-ahead-game-code", false);
    const std::string dir = tmp.child("project");
    make_project(dir, tmp.child("sources"));
    sc::Project project;
    std::string error, world_dir;
    JAGE_CHECK(project.open(dir, error) && project.scene_path("world", "", world_dir, error));
    std::vector<sc::LocalId> gates;
    {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(world_dir, issues));
        for (int i = 0; i < 3; ++i) {
            sc::Entity& e = doc.create("Gate " + std::to_string(i), {});
            e.components["Transform"] = j::Value(j::Object{});
            e.components["DeriveAheadTestGate"] = j::Value(j::Object{{"value", j::Value(1.5 + i)}});
            gates.push_back(e.id);
        }
        JAGE_CHECK(doc.save(world_dir, issues, false));
    }
    p::ProcessResult res;
    const std::string_view args[] = {"assets", "derive", dir, "--world", "world", "--json"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, res) && res.exit_code == 0);
    j::Value v;
    j::ParseError pe;
    JAGE_CHECK(j::parse(res.stdout_text, v, pe));
    const j::Value *failures = v.find("failures"), *notes = v.find("notes");
    JAGE_CHECK(failures != nullptr && failures->as_array().empty() && notes != nullptr && notes->as_array().size() == 1);
    if (notes == nullptr || notes->as_array().size() != 1) return;
    const std::string said = notes->as_array()[0].find("reason")->as_string();
    std::printf("    %s\n", said.c_str());
    JAGE_CHECK(said.find("DeriveAheadTestGate on this and 2 more objects") != std::string::npos);
    jage::schema::register_declared<DeriveAheadTestGate>("DeriveAheadTestGate", 1, true, [](jage::schema::Builder<DeriveAheadTestGate>& t) { t.field("value", &DeriveAheadTestGate::value); });
    open_and_play(dir, [&](ed::Session& s) {
        for (std::size_t i = 0; i < gates.size(); ++i) {
            const auto* g = static_cast<const DeriveAheadTestGate*>(s.world()->get_read(s.play_entity(gates[i]), jage::schema::find_type("DeriveAheadTestGate")->hash));
            JAGE_CHECK(g != nullptr && g->value == 1.5f + static_cast<float>(i));
        }
    });
    JAGE_CHECK(derive(dir).notes.empty());
}

JAGE_TEST(derive_ahead, the_shaders_alone_are_those_of_the_whole_run_and_leave_the_project_as_it_is) {
    if (!jage::test::require_native_backend("shader compilation")) return;
    const jage::test::TempDir tmp("derive-ahead-shaders", false);
    const std::string dir = tmp.child("project");
    make_project(dir, tmp.child("sources"));
    const std::string usual = jage::shaders::cache_directory(), next = tmp.child("shaders"), library = tmp.child("library");
    make_changed_library(library);
    // each run is a process: this one remembers the programs of the tests before; every store but the usual one is the next engine's
    const auto derive_command = [&](std::initializer_list<std::string_view> options, const std::string& store) {
        std::vector<std::string_view> args{"assets", "derive", dir, "--json"};
        args.insert(args.end(), options);
        std::vector<std::pair<std::string, std::string>> environment;
        environment.emplace_back("JAGE_SHADER_CACHE", store);
        if (store != usual) environment.emplace_back("JAGE_SHADER_LIBRARY", library);
        p::ProcessResult res;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, res, {}, environment));
        j::Value v;
        j::ParseError pe;
        if (!j::parse(res.stdout_text, v, pe)) std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str());
        return std::pair(res.exit_code, std::move(v));
    };
    const auto shaders = [](const j::Value& v, std::string_view count) -> std::int64_t {
        const j::Value *kinds = v.find("kinds"), *of = kinds != nullptr ? kinds->find("shader") : nullptr, *n = of != nullptr ? of->find(count) : nullptr;
        return n != nullptr ? n->as_int() : -1;
    };
    // this engine's run: the imports and the world's index are there, and the next engine finds none of its own programs
    JAGE_CHECK(derive_command({"--world", "world"}, usual).first == 0);
    const auto before = state_below(dir);
    JAGE_CHECK(derive_command({"--shaders", "--world", "world"}, next).first == 2 && derive_command({"--shaders", "--threads", "0"}, next).first == 2);
    JAGE_CHECK(derive_command({"--shaders", "--threads", "1", "--max-seconds", "1"}, next).first == 3);
    const std::size_t kept = files_below(next).size();
    const auto made = derive_command({"--shaders", "--threads", "4"}, next), again = derive_command({"--shaders", "--threads", "4"}, next);
    std::printf("    %zu files kept by the ended run; then %d made, %d there; then %d made\n", kept, static_cast<int>(shaders(made.second, "derived")), static_cast<int>(shaders(made.second, "present")),
                static_cast<int>(shaders(again.second, "derived")));
    JAGE_CHECK(made.first == 0 && shaders(made.second, "derived") > 0 && (kept == 0 || shaders(made.second, "present") > 0));
    JAGE_CHECK(again.first == 0 && shaders(again.second, "derived") == 0 && shaders(again.second, "present") > 0);
    const auto after = state_below(dir);
    for (const auto& [path, is] : after) if (const auto it = before.find(path); it == before.end() || it->second != is) std::printf("    written: %s\n", path.c_str());
    JAGE_CHECK(!before.empty() && before == after);
    const auto whole = derive_command({}, next);
    JAGE_CHECK(whole.first == 0 && shaders(whole.second, "derived") == 0 && shaders(whole.second, "present") > 0);
    // Bug: a store that did not take a program, as on a full disk, ended with "done" and exit code 0; a folder at an entry's name takes no file
    std::string entry;
    for (const std::string& f : files_below(next)) if (f.ends_with(".bin")) { entry = f; break; }
    JAGE_CHECK(!entry.empty() && p::remove_file(entry) && p::create_directories(p::join(entry, "in the way")));
    const auto lost = derive_command({"--shaders", "--threads", "4"}, next);
    std::string reason;
    if (const j::Value* failures = lost.second.find("failures"); failures != nullptr && failures->type() == j::Type::Array)
        for (const j::Value& f : failures->as_array()) if (f.find("asset")->as_string() == "store") reason = f.find("reason")->as_string();
    std::printf("    exit code %d, %s\n", lost.first, reason.c_str());
    JAGE_CHECK(lost.first == 1 && shaders(lost.second, "failed") == 1);
    JAGE_CHECK(reason.starts_with("1 program could not be stored in ") && reason.find(p::file_name(next)) != std::string::npos && reason.find("free on its disk") != std::string::npos);
    JAGE_CHECK(p::remove_directory(entry));
    // Bug: a run whose time was over said 3, "the next one goes on", over a store that takes nothing, so a script that repeats it never ended
    JAGE_CHECK(p::write_text(tmp.child("full"), "no folder"));
    // a machine with much else to do compiles nothing in a second, and such a run goes on: longer ones until a program was lost
    std::int64_t not_stored = 0;
    for (int seconds = 1; not_stored <= 0 && seconds <= 256; seconds *= 2) {
        const auto over = derive_command({"--shaders", "--threads", "1", "--max-seconds", std::to_string(seconds)}, tmp.child("full") + "/shaders");
        not_stored = shaders(over.second, "failed");
        std::printf("    %d s on a store that takes nothing: exit code %d, %d programs not stored\n", seconds, over.first, static_cast<int>(not_stored));
        JAGE_CHECK(over.first == (not_stored > 0 ? 1 : 3));
    }
    JAGE_CHECK(not_stored > 0);
}

// Bug: the driver made every pipeline the project's materials can draw with, for minutes in a run that had no program left to make.
JAGE_TEST(derive_ahead, a_run_makes_the_pipelines_of_the_materials_until_a_play_saved_its_list) {
    if (!jage::test::require_native_backend("shader compilation")) return;
    const jage::test::TempDir tmp("derive-ahead-pipelines", false);
    const std::string dir = tmp.child("project");
    make_project(dir, tmp.child("sources"));
    // the list goes into a user folder of the test's own; programs and pipelines stay in the usual stores
    jage::shaders::set_cache_directory(jage::shaders::cache_directory());
    const package_fixture::EnvVar archives("JAGE_PIPELINE_CACHE", jage::rhi::pipeline_cache_root()), user("JAGE_USER_CACHE_DIR", tmp.child("cache"));
    (void)derive(dir);  // the imports, the world's index and the programs
    struct Made { std::size_t of_materials = 0, replayed = 0; };
    const auto run = [&](const char* what) {
        pl::DeriveAheadResult r;
        std::string error;
        (void)jage::rhi::take_noted_objects();
        jage::rhi::note_objects(true);
        const bool ok = pl::derive_ahead({.project = dir, .world = {}, .platform = {}, .shaders_only = true}, r, error);
        jage::rhi::note_objects(false);
        Made made;
        const std::vector<jage::rhi::NotedObject> noted = jage::rhi::take_noted_objects();
        for (const jage::rhi::NotedObject& o : noted) {
            if (o.kind == "pipeline" && o.cause.starts_with("material ")) ++made.of_materials;
            if ((o.kind == "pipeline" || o.kind == "compute pipeline") && o.name == "listed") ++made.replayed;
        }
        const pl::DeriveCount& programs = r.counts[static_cast<std::size_t>(pl::DeriveKind::Shader)];
        std::printf("    %s: %u programs derived, %u there, %zu pipelines of materials made, %zu of the list, %zu objects noted\n", what, programs.derived, programs.present, made.of_materials, made.replayed, noted.size());
        JAGE_CHECK(ok && r.failures.empty() && programs.derived == 0 && programs.present > 0 && noted.size() < jage::rhi::kMaxNotedObjects);
        return made;
    };
    jage::rhi::record_pipelines(true);
    const Made without = run("without a list");
    // the renderer's own pipelines of that run stand for what a Play drew
    const std::vector<std::uint8_t> list = jage::rhi::recorded_pipelines_without(jage::rhi::recorded_pipeline_groups());
    jage::rhi::record_pipelines(false);
    JAGE_CHECK(without.of_materials > 0 && without.replayed == 0 && jage::rhi::pipeline_list_size(list) > 0);
    {
        jage::rhi::DeviceDesc dd;
        dd.name = "derive-ahead-list";
        const std::unique_ptr<jage::rhi::Device> device = jage::rhi::create_device(dd);
        JAGE_CHECK(device != nullptr);
        if (device == nullptr) return;
        JAGE_CHECK(pl::play_pipelines(dir, *device).empty());
        pl::store_play_pipelines(dir, *device, list);
        JAGE_CHECK(pl::play_pipelines(dir, *device) == list);
        std::string file;
        for (const std::string& f : files_below(p::join(p::engine_cache_directory(), "loading"))) if (f.ends_with(".pipelines")) file = f;
        JAGE_CHECK(!file.empty() && list.size() > 8);
        if (file.empty() || list.size() <= 8) return;
        // an empty file, one cut off, one of another format and one without a pipeline count as none
        std::vector<std::uint8_t> cut = list, other = list;
        cut.pop_back();
        other[7] = static_cast<std::uint8_t>(other[7] - 1);
        const std::string_view format = jage::rhi::pipeline_list_format();
        for (const std::vector<std::uint8_t>& broken : {std::vector<std::uint8_t>{}, cut, other, std::vector<std::uint8_t>(format.begin(), format.end())}) {
            JAGE_CHECK(p::write_file(file, broken));
            JAGE_CHECK(pl::play_pipelines(dir, *device).empty());
        }
        JAGE_CHECK(p::write_file(file, list));
    }
    const Made with = run("with a Play's list");
    JAGE_CHECK(with.of_materials == 0 && with.replayed > 0);
}

// Bug: sounds and clips go through caches of their own, so a run that lost nothing but one of their entries counted it as derived and said 0.
JAGE_TEST(derive_ahead, an_entry_lost_by_a_cache_of_the_sounds_or_the_clips_fails_the_run) {
    const jage::test::TempDir tmp("derive-ahead-own-caches", false);
    const std::string dir = tmp.child("project"), alone = tmp.child("alone");
    make_project(dir, tmp.child("sources"));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/motion")) &&
               p::write_text(p::join(dir, "assets/motion/step.clip.json"), R"({"format":"jage-clip","version":1,"name":"Step","duration":1,"sample_rate":30,"bones":[{"bone":"root","t":[[[0,0],[1,1]],[[0,0]],[[0,0]]]}]})"));
    jage::animation::MotionId step;
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto record = db.find_path("motion/step.clip.json");
        JAGE_CHECK(db.save() && record != nullptr);
        if (record == nullptr) return;
        step.id = record->id.value;
    }
    // the entries of the sound and the clip, made where no run looks
    std::string error;
    a::DerivationCache sounds(tmp.child("sounds"));
    jage::core::Sha256 tone;
    JAGE_CHECK(jage::audio::derive_clip_file(p::join(dir, "assets/audio/tone.wav"), jage::audio::project_engine_desc(dir).clips, sounds, tone, error));
    JAGE_CHECK(jage::test::copy_project(dir, alone, error));
    JAGE_CHECK(jage::animation::derive_motion(alone, std::span(&step, 1), [](std::size_t, bool derived, const std::string& failure) { return derived && failure.empty(); }, error));
    const auto clip = derivations(alone);
    JAGE_CHECK(clip.size() == 1);
    if (clip.size() != 1) return;
    const auto run = [&] {
        pl::DeriveAheadResult made;
        error.clear();
        return pl::derive_ahead({.project = dir, .world = {}, .platform = {}, .work = nullptr}, made, error);
    };
    for (const std::string& key : {tone.hex(), clip.begin()->first}) {
        // a folder at the entry's name takes no file
        const std::string entry = p::join(dir, "cache/derived/" + key.substr(0, 2) + "/" + key);
        (void)p::remove_file(entry);
        JAGE_CHECK(p::create_directories(p::join(entry, "in the way")));
        JAGE_CHECK(!run() && error.starts_with("the project's derivation cache could not be written: "));
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(p::remove_directory(entry));
    }
    JAGE_CHECK(run() && derivations(dir).contains(tone.hex()) && derivations(dir).contains(clip.begin()->first));
}
