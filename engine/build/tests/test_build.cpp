#include "jage/renderer/cloth.hpp"
// Build, pack and patch: one test per acceptance line and per bug (manual 28).
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "jage/sequencer/document.hpp"
#include "jage/assets/app_icon.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/assets/impulse_response.hpp"
#include "jage/assets/font_subset.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/assets/glyph_list.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/localized_assets.hpp"
#include "glyph_stage.hpp"
#include "start_reads.hpp"
#include "load_blocks.hpp"
#include "load_heads.hpp"
#include "listed_build.hpp"
#include "undrawn_runtime.hpp"
#include "shader_census.hpp"
#include "build_talk.hpp"
#include "jage/core/work.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/glyph_sets.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_build.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/sprite_assets.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "../../renderer/src/load_heads.hpp"
#include "../../renderer/src/loader_threads.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "exporters/ios/ios_internal.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/package_archive.hpp"
#include "jage/build/package_resolve.hpp"
#include "package_fixture.hpp"
#include "player_key_fixture.hpp"
#include "jage/build/player_key.hpp"
#include "jage/build/release_key.hpp"
#include "jage/build/android.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/voice_over.hpp"
#include "jage/build/build.hpp"
#include "textures_by_path.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/build/engine_mark.hpp"
#include "jage/core/command.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/platform/platform_data.hpp"
#include "jage/platform/secret.hpp"
#include "jage/build/patch.hpp"
#include "jage/build/steam.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/third_party.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/thread.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_lock.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/physics/physics.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;
using jage::build::testing::list_sources;
using jage::build::testing::listed_build;
using jage::build::testing::listed_collect;

namespace {

constexpr const char* kModelId = "00000000000000a1";
constexpr const char* kMaterialId = "00000000000000b2";

j::Value parse(std::string_view text) {
    j::Value v;
    j::ParseError e;
    (void)j::parse(text, v, e);
    return v;
}

std::vector<std::uint8_t> noise_png(std::uint32_t seed, std::uint32_t size = 96) {
    jage::assets::Image img;
    img.width = img.height = size;
    img.format = jage::assets::PixelFormat::RGBA8;
    img.pixels.resize(size * size * 4);
    std::uint32_t x = seed * 2654435761u + 1;
    for (std::uint8_t& px : img.pixels) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; px = static_cast<std::uint8_t>(x); }
    return jage::assets::encode_png(img);
}

// A project with two textures, a material naming one, a model from the asset fixtures and a scene that places it.
std::string make_project(const std::string& root, std::string_view packs_json = {}) {
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "BuildTest", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")) && p::create_directories(p::join(root, "assets/art")));
    JAGE_CHECK(p::write_file(p::join(root, "assets/ui/a.png"), noise_png(1)) && p::write_file(p::join(root, "assets/ui/b.png"), noise_png(2)));
    JAGE_CHECK(p::write_text(p::join(root, "assets/art/crate.material.json"), R"({"shader": "Lit", "textures": {"_BaseMap": "ui/a.png"}})"));
    for (const char* f : {"scene.fbx", "ext_materials.gltf", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_BUILD_FIXTURES, f), bytes) && p::write_file(p::join(root, std::string("assets/art/") + f), bytes));
    }
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), std::string(R"({"version": 1, "default_licence": "proprietary", "entries": [)") +
        R"({"id": ")" + kModelId + R"(", "path": "art/scene.fbx", "licence": "proprietary", "settings": {}}, )" +
        R"({"id": ")" + kMaterialId + R"(", "path": "art/crate.material.json", "licence": "proprietary", "settings": {}}]})"));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
    jage::scene::Entity& e = doc.create("Crate", jage::scene::LocalId{});
    e.components["MeshRenderer"] = parse(std::string(R"({"mesh": ")") + kModelId + R"(", "material": ")" + kMaterialId + R"("})");
    JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    if (!packs_json.empty()) JAGE_CHECK(p::write_text(p::join(root, "packs.json"), packs_json));
    return root;
}

// A 16-bit mono WAV of a 440 Hz tone, `seconds` long at 48 kHz: the bytes depend on nothing but the arguments.
// Half a second of decaying noise with `channels` channels (4: LL, LR, RL, RR), an impulse response's source.
std::vector<std::uint8_t> response_wav(std::uint32_t channels) {
    jage::assets::AudioClip ir;
    ir.sample_rate = 44100;
    ir.channels = static_cast<std::uint16_t>(channels);
    ir.samples.resize(static_cast<std::size_t>(22050) * channels);
    std::uint32_t seed = 12345;
    for (std::size_t i = 0; i < ir.samples.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        const float noise = static_cast<float>(seed >> 8) / 8388608.0f - 1.0f;
        ir.samples[i] = noise * std::exp(-static_cast<float>(i / channels) / 4000.0f) * 0.5f;
    }
    return jage::assets::encode_wav(ir, 32);
}

std::vector<std::uint8_t> tone_wav(double seconds) {
    const std::uint32_t frames = static_cast<std::uint32_t>(seconds * 48000), data = frames * 2;
    std::vector<std::uint8_t> w;
    auto u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) w.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    auto u16 = [&](std::uint16_t v) { w.push_back(static_cast<std::uint8_t>(v)); w.push_back(static_cast<std::uint8_t>(v >> 8)); };
    for (char c : std::string_view("RIFF")) w.push_back(static_cast<std::uint8_t>(c));
    u32(36 + data);
    for (char c : std::string_view("WAVEfmt ")) w.push_back(static_cast<std::uint8_t>(c));
    u32(16); u16(1); u16(1); u32(48000); u32(96000); u16(2); u16(16);
    for (char c : std::string_view("data")) w.push_back(static_cast<std::uint8_t>(c));
    u32(data);
    for (std::uint32_t f = 0; f < frames; ++f) {
        const std::uint32_t phase = (f * 440u) % 48000u;
        u16(static_cast<std::uint16_t>(static_cast<std::int16_t>(phase < 24000u ? 6000 : -6000)));
    }
    return w;
}

// A stand-in engine runtime: the player, a library beside it and the C# runtime assembly.
std::string make_runtime(const std::string& root) {
    JAGE_CHECK(p::create_directories(p::join(root, "csharp")));
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    std::vector<std::uint8_t> exe(3 * b::kMiB + 123, 0x5a);
    JAGE_CHECK(p::write_file(p::join(root, "jage-player"), exe));
    JAGE_CHECK(p::write_text(p::join(root, "csharp/Jage.Runtime.dll"), "runtime assembly"));
    return root;
}

// The project's id in its project.json, empty when it has none; with `drop`, the id is taken out first.
std::string project_id(const std::string& project, bool drop = false) {
    std::string text;
    j::Value v;
    j::ParseError perr;
    if (!p::read_text(p::join(project, "project.json"), text) || !j::parse(text, v, perr)) return {};
    if (drop) {
        v.erase("id");
        JAGE_CHECK(p::write_text(p::join(project, "project.json"), j::write(v) + "\n"));
    }
    const j::Value* id = v.find("id");
    return id != nullptr ? id->as_string() : std::string();
}

std::string precompiled_runtime(const std::string& root) {
    const std::string runtime = make_runtime(root);
    const std::string settings = p::join(runtime, "runtime.json");
    std::string text;
    JAGE_CHECK(p::read_text(settings, text));
    auto rt = parse(text);
    rt.set("graphics", j::Value("none"));
    rt.set("shaders", j::Value("precompiled"));
    JAGE_CHECK(p::write_text(settings, j::write(rt)));
    return runtime;
}

// A fresh checkout of the same commit: the project's files without its local cache.
void copy_checkout(const std::string& from, const std::string& to) {
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::create_directories(to) && p::list_directory(from, entries));
    for (const p::FileInfo& e : entries) {
        if (e.name == "cache") continue;
        if (e.directory) { copy_checkout(p::join(from, e.name), p::join(to, e.name)); continue; }
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(from, e.name), bytes) && p::write_file(p::join(to, e.name), bytes));
    }
}

b::BuildResult build(const std::string& project, const std::string& runtime, const std::string& out, std::vector<std::string> assemblies = {}, bool server = false) {
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = out;
    o.runtime = runtime;
    o.assemblies = std::move(assemblies);
    o.server = server;
    b::BuildResult r;
    std::string error;
    const bool ok = listed_build(o, r, error);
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

std::vector<std::string> delta_files(const b::PatchReport& r) {
    std::vector<std::string> out;
    for (const b::FileDelta& f : r.files) if (f.download > 0) out.push_back(f.path);
    std::sort(out.begin(), out.end());
    return out;
}

// the key a player of this engine build trusts: the build signed with it (the development key here)
std::string key_of(const std::string&) { return b::trusted_manifest_key(); }

// The folder of a build's manifest: the build folder, or Contents/Resources of a macOS client's bundle in it.
std::string layout(const std::string& out) { return b::layout_directory(out); }

// A package's offset in a pack of a build, or the pack's size when it is not there.
std::uint64_t package_at(const std::string& out, const std::string& pack_file, const std::vector<std::uint8_t>& plain, std::uint64_t* stored = nullptr) {
    b::Pack pack;
    std::string error;
    JAGE_CHECK(pack.open(p::join(layout(out), pack_file), error));
    const b::PackEntry* e = pack.find(jage::core::sha256(plain));
    JAGE_CHECK(e != nullptr);
    if (stored != nullptr && e != nullptr) *stored = e->stored;
    return e != nullptr ? e->offset : pack.size();
}

// Files of a layout as the estimator names them below the build folder, sorted; a bundle's Info.plist names the build, so it goes with them.
std::vector<std::string> listed(const std::string& out, std::vector<std::string> files) {
    const std::string l = layout(out);
    if (l.size() > out.size()) {
        const std::string app = l.substr(out.size() + 1, l.size() - out.size() - 1 - std::string_view("/Contents/Resources").size());
        for (std::string& f : files) f = l.substr(out.size() + 1) + "/" + f;
        files.push_back(app + "/Contents/Info.plist");
    }
    std::sort(files.begin(), files.end());
    return files;
}

void files_of(const std::string& root, const std::string& rel, std::vector<std::string>& out) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(p::join(root, rel), entries)) return;
    for (const p::FileInfo& e : entries) {
        const std::string r = rel.empty() ? e.name : rel + "/" + e.name;
        if (e.directory) files_of(root, r, out);
        else out.push_back(r);
    }
}

// A stand-in macOS runtime, on any host: the player, a library beside it and a shader.
std::string make_macos_runtime(const std::string& root) {
    JAGE_CHECK(p::create_directories(p::join(root, "shaders")));
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"), "{\"platform\": \"macos\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_text(p::join(root, "jage-player"), "stand-in player") && p::write_text(p::join(root, "libextra.dylib"), "stand-in library") && p::write_text(p::join(root, "shaders/a.slang"), "// a\n"));
    JAGE_CHECK(p::write_text(p::join(root, "runtime-notices.json"), R"({"version":1,"platform":"macos","entries":[{"name":"Fixture","feature":"","text":"fixture licence\n"}]})"));
    return root;
}

bool has(const std::string& text, std::string_view key, std::string_view value) { return text.find("<key>" + std::string(key) + "</key>\n\t" + std::string(value) + "\n") != std::string::npos; }

}  // namespace

// Two fonts (a TrueType face of 2,048 glyphs at most, a CFF face of more: the fixtures of ui and assets) and a localisation table with characters beyond Latin-1.
void add_glyph_fixtures(const std::string& project) {
    JAGE_CHECK(p::create_directories(p::join(project, "assets/fonts")));
    for (const char* f : {"../../../../ui/tests/fixtures/fonts/NotoSansHebrew.ttf", "../font/STIXGeneral.otf"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_BUILD_FIXTURES, f), bytes) && p::write_file(p::join(project, "assets/fonts/" + std::string(p::file_name(f))), bytes));
    }
    jage::text::LocalizationSource source;
    (void)source.define("title");
    (void)source.add_language("en");
    source.table("en")->entry("title").value = "Glyph sums \xE2\x88\x91 and \xE2\x88\x9A";
    std::string error;
    JAGE_CHECK(source.save(p::join(project, "localization"), error));
}

// Acceptance: one commit built twice, the second from a fresh checkout in another folder, gives a zero chunk delta.
JAGE_TEST(determinism, two_builds_of_one_project_have_zero_delta) {
    const jage::test::TempDir dir_tmp_1("build-double", false);
    const std::string& dir = dir_tmp_1.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string first = make_project(p::join(dir, "a/project"));
    // a clip held in memory and one streamed: derived into the pack, the same bytes from a checkout with an empty cache
    JAGE_CHECK(p::create_directories(p::join(first, "assets/sounds")) && p::write_file(p::join(first, "assets/sounds/short.wav"), tone_wav(0.5)) && p::write_file(p::join(first, "assets/sounds/long.wav"), tone_wav(12)));
    // and an Ogg Vorbis source, whose decoder's tables come from the engine's trigonometry
    std::vector<std::uint8_t> ogg;
    JAGE_CHECK(p::read_file(p::join(JAGE_BUILD_FIXTURES, "../audio/tone.ogg"), ogg) && p::write_file(p::join(first, "assets/sounds/tone.ogg"), ogg));
    // and an impulse response, resampled and derived by the STRICT derive into the same blob on both copies
    JAGE_CHECK(p::write_file(p::join(first, "assets/sounds/room.ir.wav"), response_wav(2)));
    // a material whose texture the client derives, so its texture table lists one
    JAGE_CHECK(p::write_text(p::join(first, "assets/art/det.material.json"), R"({"format": "jage-material", "version": 2, "name": "Det", "shader": "Lit", "textures": {"_BaseMap": "ui/b.png"}})"));
    // two fonts and a table: their glyph page sets, the glyph table and the list go into the glyph pack
    add_glyph_fixtures(first);
    // the fresh checkout is made before anything is built: two clean copies of one commit
    const std::string second = p::join(dir, "elsewhere/b/project");
    copy_checkout(first, second);
    // a game repository that commits no project id: each checkout's first build draws its own, and none of it ships
    JAGE_CHECK(project_id(first, true).empty() && project_id(second, true).empty());
    std::string fixture_manifest;
    JAGE_CHECK(p::read_text(p::join(first, "assets.manifest.json"), fixture_manifest));
    // the fixture lists two of its sources: either copy's build refuses with the same text, names the rest and leaves the manifest as it was
    std::string refused[2];
    for (int i = 0; i < 2; ++i) {
        b::BuildOptions o;
        o.project = i == 0 ? first : second;
        o.platform = b::host_platform();
        o.out = p::join(dir, "refused");
        o.runtime = runtime;
        b::BuildResult r;
        JAGE_CHECK(!b::build_project(o, r, refused[i]));
        JAGE_CHECK(refused[i].find(jage::assets::listing_command(o.project)) != std::string::npos);
        for (std::size_t at = refused[i].find(o.project); at != std::string::npos; at = refused[i].find(o.project)) refused[i].replace(at, o.project.size(), "<root>");
        std::string kept;
        JAGE_CHECK(p::read_text(p::join(o.project, "assets.manifest.json"), kept) && kept == fixture_manifest);
    }
    JAGE_CHECK(refused[0] == refused[1] && refused[0].find("have no entry in assets.manifest.json") != std::string::npos && refused[0].find("art/crate_albedo.png") != std::string::npos);
    // the commit lists them once: one authoring scan, its manifest in both copies
    list_sources(first);
    std::string committed;
    JAGE_CHECK(p::read_text(p::join(first, "assets.manifest.json"), committed) && p::write_text(p::join(second, "assets.manifest.json"), committed));
    const auto t0 = std::chrono::steady_clock::now();
    const b::BuildResult r1 = build(first, runtime, p::join(dir, "out1"));
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    // the stage report: scan, derive, packs, write in build order, never more than the build's wall time
    std::vector<std::string> names;
    double sum = 0;
    for (const b::BuildStage& st : r1.stages) { names.push_back(st.name); JAGE_CHECK(st.seconds >= 0); sum += st.seconds; }
    JAGE_CHECK((names == std::vector<std::string>{"scan", "derive", "packs", "glyphs", "write"}));
    JAGE_CHECK(sum <= wall);
    const b::BuildResult r2 = build(second, runtime, p::join(dir, "out2"));
    JAGE_CHECK(project_id(first).size() == 32 && project_id(second).size() == 32 && project_id(first) != project_id(second));
    JAGE_CHECK(!r1.build_id.empty() && r1.build_id == r2.build_id);
    JAGE_CHECK(r1.meshes_derived > 0);
    JAGE_CHECK(r1.clips_derived == 3 && r2.clips_derived == 3);
    // the derived blobs by their bytes, for a comparison across platforms
    std::string table;
    j::Value doc;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(first, jage::audio::kClipTablePath), table) && j::parse(table, doc, pe) && doc.find("clips") != nullptr);
    for (const auto& [file, key] : doc.find("clips")->as_object()) {
        std::vector<std::uint8_t> blob;
        JAGE_CHECK(p::read_file(p::join(first, "cache/derived/" + key.as_string().substr(0, 2) + "/" + key.as_string()), blob));
        std::printf("    derived %s: %zu bytes, sha256 %s\n", file.c_str(), blob.size(), jage::core::sha256(blob).hex().c_str());
    }
    const b::PatchReport r = estimate(p::join(dir, "out1"), p::join(dir, "out2"));
    JAGE_CHECK(r.download == 0 && r.files.empty() && r.changed_packages.empty() && r.within_budget);
    // the texture table: the same bytes from both checkouts, no absolute path, the material's texture listed
    std::string textures1, textures2;
    JAGE_CHECK(p::read_text(p::join(first, jage::assets::kTextureTablePath), textures1) && p::read_text(p::join(second, jage::assets::kTextureTablePath), textures2));
    JAGE_CHECK(textures1 == textures2 && textures1.find(dir) == std::string::npos && textures1.find("\"ui/b.png\"") != std::string::npos);
    // the glyph table: the same bytes from both checkouts, no absolute path, both fonts listed; their sets by their bytes
    std::string glyphs1, glyphs2;
    JAGE_CHECK(p::read_text(p::join(first, jage::assets::kGlyphTablePath), glyphs1) && p::read_text(p::join(second, jage::assets::kGlyphTablePath), glyphs2));
    JAGE_CHECK(glyphs1 == glyphs2 && glyphs1.find(dir) == std::string::npos && r1.glyph_sets == 2 && r2.glyph_sets == 2);
    jage::assets::GlyphTable glyph_table;
    std::string glyph_error;
    JAGE_CHECK(jage::assets::parse_glyph_table(glyphs1, glyph_table, glyph_error) && glyph_table.sets.size() == 2);
    for (const jage::assets::GlyphTableEntry& e : glyph_table.sets) {
        std::vector<std::uint8_t> blob;
        JAGE_CHECK(p::read_file(p::join(first, "cache/derived/" + e.key.hex().substr(0, 2) + "/" + e.key.hex()), blob));
        std::printf("    glyph pages %s: %u glyphs, %zu bytes, sha256 %s\n", e.file.c_str(), e.glyphs, blob.size(), jage::core::sha256(blob).hex().c_str());
    }
    // bug: every source rewritten unchanged, so the glTF imports again knowing its image and names its intermediate folder anew
    std::vector<p::FileInfo> art;
    JAGE_CHECK(p::list_directory(p::join(first, "assets/art"), art));
    for (const p::FileInfo& f : art) { std::vector<std::uint8_t> bytes; JAGE_CHECK(p::read_file(p::join(first, "assets/art/" + f.name), bytes) && p::write_file(p::join(first, "assets/art/" + f.name), bytes)); }
    const b::BuildResult r3 = build(first, runtime, p::join(dir, "out3"));
    JAGE_CHECK(r3.build_id == r1.build_id && estimate(p::join(dir, "out1"), p::join(dir, "out3")).download == 0);
    // the builds wrote the same manifest into both copies
    std::string manifest1, manifest2;
    JAGE_CHECK(p::read_text(p::join(first, "assets.manifest.json"), manifest1) && p::read_text(p::join(second, "assets.manifest.json"), manifest2) && manifest1 == manifest2);
    (void)p::remove_directory(dir);
}

// Model textures (embedded GLB + external glTF maps) derive deterministically into TextureTable v2, strip embedded images, and yield zero patch delta.
JAGE_TEST(determinism, model_with_embedded_and_external_maps_has_zero_delta_and_strips_images) {
    const jage::test::TempDir dir_tmp_det("build-model-det", false);
    const std::string& dir = dir_tmp_det.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string first = make_project(p::join(dir, "a/project"));
    // Add a GLB carrying embedded PNGs alongside make_project's ext_materials.gltf + crate_albedo.png.
    jage::assets::Model model;
    jage::assets::MeshPrimitive prim;
    prim.name = "hull";
    prim.positions = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
    prim.normals.assign(4, jage::assets::Vec3{0, 0, 1});
    prim.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    prim.indices = {0, 1, 2, 0, 2, 3};
    prim.material = 0;
    prim.bounds_min = {-1, -1, 0}; prim.bounds_max = {1, 1, 0};
    jage::assets::generate_tangents(prim);
    model.meshes.push_back(jage::assets::MeshData{"hull", {prim}});
    model.nodes.push_back(jage::assets::NodeData{"hull", -1, {}, {}, {0, 0, 0, 1}, {1, 1, 1}, 0, -1});
    model.roots = {0};
    model.images = {"embedded:0", "embedded:1"};
    model.embedded_images = {noise_png(17, 64), noise_png(31, 64)};
    jage::assets::MaterialData md;
    md.name = "EmbeddedHull";
    md.base_color_texture.image = "embedded:0";
    md.normal_texture.image = "embedded:1";
    model.materials.push_back(md);
    JAGE_CHECK(p::write_file(p::join(first, "assets/art/embedded_hull.glb"), jage::assets::save_glb(model)));
    const b::BuildResult r1 = build(first, runtime, p::join(dir, "out1"));
    const std::string second = p::join(dir, "elsewhere/b/project");
    copy_checkout(first, second);
    const b::BuildResult r2 = build(second, runtime, p::join(dir, "out2"));
    JAGE_CHECK(!r1.build_id.empty() && r1.build_id == r2.build_id);
    JAGE_CHECK(r1.model_textures_derived >= 3 && r2.model_textures_derived == r1.model_textures_derived);
    JAGE_CHECK(r1.model_images_stripped_bytes > 0 && r2.model_images_stripped_bytes == r1.model_images_stripped_bytes);
    const b::PatchReport pr = estimate(p::join(dir, "out1"), p::join(dir, "out2"));
    JAGE_CHECK(pr.download == 0 && pr.files.empty() && pr.changed_packages.empty());
    std::string t1, t2;
    JAGE_CHECK(p::read_text(p::join(first, jage::assets::kTextureTablePath), t1) && p::read_text(p::join(second, jage::assets::kTextureTablePath), t2));
    JAGE_CHECK(t1 == t2 && t1.find("\"format\": 2") != std::string::npos && t1.find("art/embedded_hull.glb") != std::string::npos);
    (void)p::remove_directory(dir);
}

// TerrainLit arrays and StreamedTerrain terrain.layers.json derive deterministically across two checkouts with zero patch delta.
JAGE_TEST(determinism, terrain_lit_and_streamed_terrain_layers_have_zero_delta) {
    jage::physics::link_physics_components();
    const jage::test::TempDir dir_tmp_39("build-terrain-det", false);
    const std::string& dir = dir_tmp_39.path();
    (void)p::remove_directory(dir);
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string first = p::join(dir, "a/project");
    jage::scene::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = jage::scene::Distribution{8, 8, 8, 8, 25};
    spec.colliders = jage::scene::Distribution{4, 4, 4, 4, 13};
    spec.terrain = 129;
    spec.paint = 4;
    jage::scene::WorldReport wrep;
    std::string error;
    JAGE_CHECK(jage::scene::generate_synthetic_world(first, spec, wrep, error));
    // Add TerrainLit material (4 layers + control + holes) and streamed terrain layer table.
    JAGE_CHECK(p::create_directories(p::join(first, "assets/materials")) && p::create_directories(p::join(first, "assets/textures")) && p::create_directories(p::join(first, "assets/terrain_layers")));
    j::Array jlayers;
    for (int i = 0; i < 4; ++i) {
        JAGE_CHECK(p::write_file(p::join(first, "assets/textures/splat_" + std::to_string(i) + ".png"), noise_png(static_cast<std::uint32_t>(10 + i), 32)));
        JAGE_CHECK(p::write_file(p::join(first, "assets/textures/norm_" + std::to_string(i) + ".png"), noise_png(static_cast<std::uint32_t>(20 + i), 32)));
        JAGE_CHECK(p::write_file(p::join(first, "assets/terrain_layers/l" + std::to_string(i) + ".png"), noise_png(static_cast<std::uint32_t>(30 + i), 64)));
        j::Object lo;
        lo.emplace_back("index", j::Value(i));
        lo.emplace_back("albedo", j::Value("l" + std::to_string(i) + ".png"));
        lo.emplace_back("tile_size", j::Value(10.0));
        jlayers.emplace_back(std::move(lo));
    }
    JAGE_CHECK(p::write_file(p::join(first, "assets/textures/ctrl.png"), noise_png(40, 16)));
    JAGE_CHECK(p::write_file(p::join(first, "assets/textures/holes.png"), noise_png(41, 16)));
    {
        j::Object lr;
        lr.emplace_back("layers", j::Value(std::move(jlayers)));
        JAGE_CHECK(p::write_text(p::join(first, "assets/terrain_layers/layers.json"), j::write(j::Value(std::move(lr)))));
    }
    JAGE_CHECK(p::write_text(p::join(first, "assets/materials/ground.material.json"),
        R"({"format": "jage-material", "version": 1, "shader": "TerrainLit", "properties": {"layers": [{}, {}, {}, {}]}, "textures": {"_Splat0": "textures/splat_0.png", "_Splat1": "textures/splat_1.png", "_Splat2": "textures/splat_2.png", "_Splat3": "textures/splat_3.png", "_Normal0": "textures/norm_0.png", "_Normal1": "textures/norm_1.png", "_Normal2": "textures/norm_2.png", "_Normal3": "textures/norm_3.png", "_Control": "textures/ctrl.png", "_TerrainHolesTexture": "textures/holes.png"}})"));
    // Point streaming.client.terrain_layers at assets/terrain_layers/layers.json in project.json.
    {
        std::string ptext;
        JAGE_CHECK(p::read_text(p::join(first, "project.json"), ptext));
        j::Value pv = parse(ptext);
        j::Object client;
        client.emplace_back("terrain_layers", j::Value(std::string("assets/terrain_layers/layers.json")));
        j::Object streaming;
        streaming.emplace_back("client", j::Value(std::move(client)));
        if (j::Value* settings = pv.find("settings"); settings != nullptr && settings->type() == j::Type::Object) {
            settings->as_object().emplace_back("streaming", j::Value(std::move(streaming)));
        } else {
            j::Object settings_o;
            settings_o.emplace_back("streaming", j::Value(std::move(streaming)));
            pv.as_object().emplace_back("settings", j::Value(std::move(settings_o)));
        }
        JAGE_CHECK(p::write_text(p::join(first, "project.json"), j::write(pv)));
    }
    const b::BuildResult r1 = build(first, runtime, p::join(dir, "out1"));
    const std::string second = p::join(dir, "elsewhere/b/project");
    copy_checkout(first, second);
    const b::BuildResult r2 = build(second, runtime, p::join(dir, "out2"));
    JAGE_CHECK(!r1.build_id.empty() && r1.build_id == r2.build_id);
    JAGE_CHECK(r1.terrain_textures_derived >= 10 && r2.terrain_textures_derived == r1.terrain_textures_derived);
    const b::PatchReport pr = estimate(p::join(dir, "out1"), p::join(dir, "out2"));
    JAGE_CHECK(pr.download == 0 && pr.files.empty() && pr.changed_packages.empty());
    std::string t1, t2;
    JAGE_CHECK(p::read_text(p::join(first, jage::assets::kTextureTablePath), t1) && p::read_text(p::join(second, jage::assets::kTextureTablePath), t2));
    JAGE_CHECK(t1 == t2 && t1.find("\"terrain_arrays\"") != std::string::npos);
    // Verify streaming/world/terrain.layers.json is present and identical in both built packs.
    b::Content c1, c2;
    JAGE_CHECK(c1.open(p::join(dir, "out1"), b::SigningKey::development().public_hex(), error) &&
               c2.open(p::join(dir, "out2"), b::SigningKey::development().public_hex(), error));
    const std::string m1 = p::join(dir, "m1"), m2 = p::join(dir, "m2");
    c1.mount(m1); c2.mount(m2);
    std::string tl1, tl2;
    JAGE_CHECK(p::read_text(p::join(m1, "streaming/world/terrain.layers.json"), tl1) &&
               p::read_text(p::join(m2, "streaming/world/terrain.layers.json"), tl2));
    p::unmount(m1); p::unmount(m2);
    JAGE_CHECK(!tl1.empty() && tl1 == tl2 && tl1.find("\"layers_hash\"") != std::string::npos);
    (void)p::remove_directory(dir);
}

// Acceptance: unchanged files and packs stay, one texture rewrites its pack, the folder equals a clean build, a new chunk size rebuilds all.
// A mobile family's runtime: the build names the low keys the project leaves unset and the manifest the family the player reads.
JAGE_TEST(determinism, a_mobile_runtime_builds_with_the_low_renderer_keys) {
    const jage::test::TempDir dir_tmp_2("build-family", false);
    const std::string& dir = dir_tmp_2.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime")), project = make_project(p::join(dir, "project"));
    const auto sets = [](const b::BuildResult& r, std::string_view key) { return std::ranges::any_of(r.renderer_defaults, [&](const auto& kv) { return kv.first == key; }); };
    const b::BuildResult desktop = build(project, runtime, p::join(dir, "desktop"));
    JAGE_CHECK(desktop.family == "desktop" && desktop.quality_tier == "high" && sets(desktop, "occlusion") && sets(desktop, "anisotropic_filtering") && !sets(desktop, "shadow_filter"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"family\": \"mobile\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    const b::BuildResult mobile = build(project, runtime, p::join(dir, "mobile"));
    const auto pcf = std::find_if(mobile.renderer_defaults.begin(), mobile.renderer_defaults.end(), [](const auto& kv) { return kv.first == "shadow_filter"; });
    JAGE_CHECK(mobile.family == "mobile" && mobile.quality_tier == "low" && mobile.renderer_defaults.size() > 10 && pcf != mobile.renderer_defaults.end() && pcf->second.as_int() == 1);
    b::Content c;
    b::GameSetup setup;
    std::string error;
    JAGE_CHECK(c.begin_game(p::join(dir, "mobile"), b::trusted_manifest_key(), p::join(dir, "state"), setup, error) && setup.family == "mobile");
    (void)p::remove_directory(dir);
}

// bug: a source run read the build's clip table and played an edited clip's old derivation; its load also encoded on the calling thread
namespace {
// The manifest's entry of `path` changed by `edit`, as a converter or a checkout writes it.
void edit_manifest_entry(const std::string& manifest, std::string_view path, const std::function<void(j::Value&)>& edit) {
    std::string text;
    j::Value doc;
    j::ParseError err;
    JAGE_CHECK(p::read_text(manifest, text) && j::parse(text, doc, err));
    j::Array entries;
    for (const j::Value& e : doc.find("entries")->as_array()) {
        j::Value copy = e;
        if (e.find("path")->as_string() == path) edit(copy);
        entries.push_back(std::move(copy));
    }
    doc.set("entries", j::Value(std::move(entries)));
    JAGE_CHECK(p::write_text(manifest, j::write(doc)));
}
}  // namespace

// Bug: a build in a work folder whose index kept an id the manifest no longer names packed the model under that id, and an import there wrote one sub-asset id twice into the manifest.
JAGE_TEST(incremental, a_cold_build_warns_when_held_set_passes_bound) {
    const jage::test::TempDir dir_tmp("build-cache-cold-warn", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    const std::string out = p::join(dir, "out");
    {
        jage::scene::Project proj;
        std::string perr;
        JAGE_CHECK(proj.open(project, perr));
        jage::core::json::Object cache_obj;
        cache_obj.emplace_back("derivation_max_bytes", jage::core::json::Value(static_cast<std::int64_t>(64)));
        proj.settings().set("cache", jage::core::json::Value(std::move(cache_obj)));
        JAGE_CHECK(proj.save(perr));
    }
    JAGE_CHECK(!p::exists(p::join(project, "cache/derived")));
    const b::BuildResult cold = build(project, runtime, out);
    JAGE_CHECK(cold.texture_blobs > 0);
    std::size_t bound_warnings = 0;
    std::string warn_msg;
    for (const std::string& w : cold.warnings) {
        if (w.find("derivation cache:") != std::string::npos && w.find("derivation_max_bytes") != std::string::npos) {
            ++bound_warnings;
            warn_msg = w;
        }
    }
    JAGE_CHECK(bound_warnings == 1);
    JAGE_CHECK(warn_msg.find("64 bytes") != std::string::npos);
}

JAGE_TEST(incremental, a_warm_build_marks_packed_derivations_used_and_warns_when_held_set_passes_bound) {
    const jage::test::TempDir dir_tmp("build-cache-touch", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    const std::string out = p::join(dir, "out");
    const b::BuildResult r1 = build(project, runtime, out);
    JAGE_CHECK(r1.texture_blobs > 0);

    std::string mtext;
    jage::core::json::Value manifest;
    jage::core::json::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), mtext) && jage::core::json::parse(mtext, manifest, pe));
    const jage::core::json::Value* content = manifest.find("content");
    JAGE_CHECK(content != nullptr && content->type() == jage::core::json::Type::Array);
    if (content == nullptr || content->type() != jage::core::json::Type::Array) return;

    std::vector<std::string> packed_derived;
    std::map<std::string, std::int64_t> before_mtime;
    for (const jage::core::json::Value& ce : content->as_array()) {
        const jage::core::json::Value* pv = ce.find("path");
        if (pv == nullptr || pv->type() != jage::core::json::Type::String) continue;
        const std::string& rel = pv->as_string();
        if (!rel.starts_with("cache/derived/")) continue;
        p::FileInfo fi;
        JAGE_CHECK(p::stat(p::join(project, rel), fi));
        packed_derived.push_back(rel);
        before_mtime[rel] = fi.modified_ns;
    }
    JAGE_CHECK(!packed_derived.empty());

    const std::string derived_dir = p::join(project, "cache/derived");
    std::uint64_t cold_cache_bytes = 0;
    {
        jage::assets::DerivationCache probe(derived_dir, std::string_view{}, 0u);
        cold_cache_bytes = probe.bytes();
    }
    JAGE_CHECK(cold_cache_bytes > 0);

    // Write an unrelated entry strictly newer than the cold build so an unmarked packed blob would be evicted first.
    p::sleep_ns(30000000);
    const jage::core::Sha256 unused_key = jage::core::sha256("build-unused-entry");
    std::string unused_path;
    std::int64_t unused_mtime = 0;
    {
        jage::assets::DerivationCache writer(derived_dir, std::string_view{}, 0u);
        const std::vector<std::uint8_t> filler(static_cast<std::size_t>(cold_cache_bytes + 4096u), 0x3Cu);
        JAGE_CHECK(writer.write(unused_key, filler));
        unused_path = writer.path_of(unused_key);
        p::FileInfo ufi;
        JAGE_CHECK(p::stat(unused_path, ufi));
        unused_mtime = ufi.modified_ns;
    }
    for (const auto& [rel, mt] : before_mtime) JAGE_CHECK(unused_mtime > mt);

    auto set_bound = [&](std::uint64_t bound) {
        jage::scene::Project proj;
        std::string perr;
        JAGE_CHECK(proj.open(project, perr));
        jage::core::json::Object cache_obj;
        cache_obj.emplace_back("derivation_max_bytes", jage::core::json::Value(static_cast<std::int64_t>(bound)));
        proj.settings().set("cache", jage::core::json::Value(std::move(cache_obj)));
        JAGE_CHECK(proj.save(perr));
    };

    // Bound fits the build set cleanly but not the unused filler; warm build must touch packed blobs and evict only the filler.
    p::sleep_ns(30000000);
    set_bound(cold_cache_bytes + 2048u);
    const b::BuildResult r2 = build(project, runtime, out);
    std::size_t bound_warnings_fit = 0;
    for (const std::string& w : r2.warnings) {
        if (w.find("derivation_max_bytes") != std::string::npos) ++bound_warnings_fit;
    }
    JAGE_CHECK(bound_warnings_fit == 0);
    JAGE_CHECK(!p::exists(unused_path));
    for (const std::string& rel : packed_derived) {
        p::FileInfo fi;
        const bool present = p::stat(p::join(project, rel), fi);
        JAGE_CHECK(present && fi.modified_ns > unused_mtime);
    }

    // Bound below the build held set alone emits one warning naming the set and the bound.
    set_bound(64u);
    const b::BuildResult r3 = build(project, runtime, out);
    std::size_t bound_warnings_over = 0;
    std::string over_msg;
    for (const std::string& w : r3.warnings) {
        if (w.find("derivation cache:") != std::string::npos && w.find("derivation_max_bytes") != std::string::npos) {
            ++bound_warnings_over;
            over_msg = w;
        }
    }
    JAGE_CHECK(bound_warnings_over == 1);
    JAGE_CHECK(over_msg.find("64 bytes") != std::string::npos);
}

JAGE_TEST(incremental, a_build_over_a_stale_index_takes_the_manifest_ids_and_writes_no_duplicate_id) {
    const jage::test::TempDir dir_tmp("build-stale-index", false);
    const std::string project = p::join(dir_tmp.path(), "project"), manifest = p::join(project, "assets.manifest.json");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "StaleIndex", error));
    // one triangle under two materials that share the name Skin
    const std::string gltf = "{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"byteLength\":60,\"uri\":\"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/\"}],"
                             "\"bufferViews\":[{\"buffer\":0,\"byteLength\":36},{\"buffer\":0,\"byteOffset\":36,\"byteLength\":24}],\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\"},{\"bufferView\":1,\"componentType\":5126,\"count\":3,\"type\":\"VEC2\"}],"
                             "\"materials\":[{\"name\":\"Skin\"},{\"name\":\"Skin\"}],\"meshes\":[{\"name\":\"Tri\",\"primitives\":[{\"attributes\":{\"POSITION\":0,\"TEXCOORD_0\":1},\"material\":0},{\"attributes\":{\"POSITION\":0,\"TEXCOORD_0\":1},\"material\":1}]}],"
                             "\"nodes\":[{\"mesh\":0}],\"scenes\":[{\"nodes\":[0]}]}";
    JAGE_CHECK(p::create_directories(p::join(project, "assets/chars")) && p::write_text(p::join(project, "assets/chars/body.gltf"), gltf));
    list_sources(project);
    const jage::assets::AssetId fixed = jage::assets::AssetId::parse("0e58d611144c2e7a");
    const auto skins = [&] {
        jage::assets::Manifest m;
        JAGE_CHECK(m.load(manifest) && jage::assets::duplicate_manifest_id(m.entries()).empty());
        std::size_t entries = 0, named = 0;
        for (const jage::assets::ManifestEntry& e : m.entries()) {
            if (e.path != "chars/body.gltf") continue;
            JAGE_CHECK(e.id == fixed);
            ++entries;
            for (const jage::assets::SubAsset& sub : e.subassets) named += sub.name == "material:Skin" ? 1 : 0;
        }
        return entries == 1 ? named : 0;
    };
    const auto packs_fixed = [&](std::vector<std::string>& warnings) {
        std::vector<b::PackItem> items;
        std::string collect_error;
        JAGE_CHECK(jage::build::collect_items(project, items, warnings, collect_error));
        return std::ranges::any_of(items, [&](const b::PackItem& it) { return it.key == "asset:chars/body.gltf" && std::ranges::find(it.names, fixed.str()) != it.names.end(); });
    };
    // the checkout's manifest names the model under another id with its sub-assets once; the work folder's index is the old one
    edit_manifest_entry(manifest, "chars/body.gltf", [&](j::Value& e) {
        e.set("id", j::Value(fixed.str()));
        j::Array subs;
        for (const char* name : {"mesh:Tri", "material:Skin"}) subs.emplace_back(j::Object{{"name", j::Value(name)}, {"id", j::Value(jage::assets::AssetId::sub(fixed, name).str())}});
        e.set("subassets", j::Value(std::move(subs)));
    });
    std::vector<std::string> warnings;
    JAGE_CHECK(packs_fixed(warnings) && skins() == 1);
    // settings changed in the manifest only: the build imports under the manifest's id and lists the shared name once
    edit_manifest_entry(manifest, "chars/body.gltf", [&](j::Value& e) { e.set("settings", j::Value(j::Object{{"rig", j::Value("none")}})); });
    warnings.clear();
    JAGE_CHECK(packs_fixed(warnings) && skins() == 1);
}

JAGE_TEST(incremental, a_clip_edited_after_a_build_loads_its_new_source_derived_on_the_clip_worker) {
    const jage::test::TempDir dir_tmp_3("build-clip-edit", false);
    const std::string& dir = dir_tmp_3.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    const std::string clip = p::join(project, "assets/sounds/edited.wav");
    JAGE_CHECK(p::create_directories(p::join(project, "assets/sounds")) && p::write_file(clip, tone_wav(0.5)));
    JAGE_CHECK(build(project, runtime, p::join(dir, "out")).clips_derived == 1 && p::exists(p::join(project, jage::audio::kClipTablePath)));
    JAGE_CHECK(p::write_file(clip, tone_wav(1.5)));
    const std::uint64_t before = jage::audio::clips_derived_at_load();
    std::string error;
    jage::audio::ClipRef c = jage::audio::load_clip_file(clip, jage::audio::ClipPolicy{}, error);
    JAGE_CHECK(c != nullptr && jage::audio::wait_clip(c, error));
    if (c == nullptr) return;
    std::printf("    edited clip: %.2f s, %llu derived at the load, encoder thread %s\n", jage::audio::clip_info(*c).seconds(), static_cast<unsigned long long>(jage::audio::clips_derived_at_load() - before),
                jage::audio::clip_encoder_thread() == p::current_thread_id() ? "the loading one" : "the clip worker");
    JAGE_CHECK(jage::audio::clip_info(*c).seconds() > 1.49 && jage::audio::clip_info(*c).seconds() < 1.51);
    JAGE_CHECK(jage::audio::clips_derived_at_load() == before + 1 && jage::audio::clip_encoder_thread() != 0 && jage::audio::clip_encoder_thread() != p::current_thread_id());
    (void)p::remove_directory(dir);
}

// A clip the build cannot derive fails the build with its name: a built game would have to derive it at its load.
JAGE_TEST(incremental, a_clip_that_does_not_derive_fails_the_build) {
    const jage::test::TempDir dir_tmp_4("build-clip-broken", false);
    const std::string& dir = dir_tmp_4.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    std::vector<std::uint8_t> broken = tone_wav(0.5);
    broken.resize(40);
    JAGE_CHECK(p::create_directories(p::join(project, "assets/sounds")) && p::write_file(p::join(project, "assets/sounds/broken.wav"), broken));
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!listed_build(o, r, error));
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(error.find("assets/sounds/broken.wav") != std::string::npos);
    (void)p::remove_directory(dir);
}

// A mesh whose source or derivation fails fails the build naming the asset path and reason.
JAGE_TEST(incremental, a_mesh_that_does_not_derive_fails_the_build) {
    const jage::test::TempDir dir_tmp_5("build-mesh-broken", false);
    const std::string& dir = dir_tmp_5.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    // case 1: deliberately damaged GLB model source fails the build naming the asset and reason
    {
        const std::string project = make_project(p::join(dir, "project-bad-src"));
        const std::vector<std::uint8_t> broken = {'g', 'l', 'T', 'F', 2, 0, 0, 0, 99, 0, 0, 0};
        JAGE_CHECK(p::write_file(p::join(project, "assets/art/broken_mesh.glb"), broken));
        b::BuildOptions o;
        o.project = project;
        o.platform = b::host_platform();
        o.out = p::join(dir, "out-bad-src");
        o.runtime = runtime;
        b::BuildResult r;
        std::string error;
        JAGE_CHECK(!listed_build(o, r, error));
        std::printf("    damaged mesh source: %s\n", error.c_str());
        JAGE_CHECK(error.find("assets/art/broken_mesh.glb") != std::string::npos && error.find(':') != std::string::npos);
    }
    // case 2: imported model whose mesh derivation fails (corrupt cache entry) fails the build naming the asset and reason
    {
        const std::string project = make_project(p::join(dir, "project-bad-mesh-derive"));
        jage::assets::Database db(project);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        std::vector<jage::assets::MeshPrimitive> prims;
        jage::core::Sha256 hash;
        std::string merr;
        JAGE_CHECK(jage::assets::load_model_primitives(db, jage::assets::AssetId::parse(kModelId), prims, hash, merr) && !prims.empty());
        const std::string cached = db.derivations().path_of(jage::assets::mesh_derivation_key(hash, prims.front().name, jage::assets::MeshTarget{}));
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(cached))) && p::write_text(cached, "corrupt mesh blob"));
        b::BuildOptions o;
        o.project = project;
        o.platform = b::host_platform();
        o.out = p::join(dir, "out-bad-mesh-derive");
        o.runtime = runtime;
        b::BuildResult r;
        std::string error;
        JAGE_CHECK(!listed_build(o, r, error));
        std::printf("    damaged mesh derive: %s\n", error.c_str());
        JAGE_CHECK(error.find("assets/art/scene.fbx") != std::string::npos && error.find("corrupt cache entry") != std::string::npos);
    }
    (void)p::remove_directory(dir);
}

// Bug: a scene with an object file that is no JSON was built without the object and nothing said so
JAGE_TEST(incremental, a_scene_with_an_object_that_does_not_load_fails_the_build_and_one_that_does_not_ship_is_no_matter) {
    const jage::test::TempDir dir_tmp("build-broken-object", false);
    const std::string& dir = dir_tmp.path();
    b::BuildOptions o;
    o.project = make_project(p::join(dir, "project"));
    o.platform = b::host_platform();
    o.out = p::join(dir, "out");
    o.runtime = make_runtime(p::join(dir, "runtime"));
    const std::string main = p::join(o.project, "scenes/main");
    std::vector<jage::scene::Issue> issues;
    jage::scene::Document doc;
    JAGE_CHECK(doc.load(main, issues));
    const std::string file = "objects/" + doc.create("Crate", jage::scene::LocalId{}).id.str() + ".json";
    std::string good, error;
    JAGE_CHECK(doc.save(main, issues) && p::read_text(p::join(main, file), good) && p::write_text(p::join(main, file), "<<<<<<< HEAD\n" + good));
    {
        b::BuildResult r;
        JAGE_CHECK(!listed_build(o, r, error));
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(error.find("scene main: " + file) != std::string::npos && error.find("malformed") != std::string::npos);
    }
    // the same object in a scene that is kept out of the game
    JAGE_CHECK(p::write_text(p::join(main, file), good));
    jage::scene::Project project;
    JAGE_CHECK(project.open(o.project, error) && project.add_document("sketch", "scene", false, false, &error));
    for (jage::scene::DocumentEntry& d : project.documents()) if (d.name == "sketch") d.ship = false;
    jage::scene::Document sketch;
    sketch.set_name("sketch");
    const std::string drawn = "objects/" + sketch.create("Draft", jage::scene::LocalId{}).id.str() + ".json";
    JAGE_CHECK(project.save_document("sketch", sketch, issues, error) && project.save(error) && p::write_text(p::join(o.project, "scenes/sketch/" + drawn), "<<<<<<< HEAD\n"));
    b::BuildResult r;
    const bool built = listed_build(o, r, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built);
}

// A model clip that fails to derive fails the build naming the asset path and reason.
JAGE_TEST(incremental, a_model_clip_that_does_not_derive_fails_the_build) {
    const jage::test::TempDir dir_tmp_6("build-model-clip-broken", false);
    const std::string& dir = dir_tmp_6.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    // scan and derive once to locate the clip derivation file, then damage it
    {
        jage::assets::Database db(project);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    std::vector<std::string> clip_files;
    std::string cerr;
    JAGE_CHECK(jage::animation::derive_model_clips(project, "art/scene.fbx", clip_files, cerr) && !clip_files.empty());
    JAGE_CHECK(p::write_text(clip_files.front(), "corrupt clip blob"));
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!listed_build(o, r, error));
    std::printf("    damaged model clip: %s\n", error.c_str());
    JAGE_CHECK(error.find("assets/art/scene.fbx") != std::string::npos && error.find("unreadable") != std::string::npos);
    (void)p::remove_directory(dir);
}

// A clip document that fails to derive fails the build naming the asset path and reason.
JAGE_TEST(incremental, a_clip_document_that_does_not_derive_fails_the_build) {
    const jage::test::TempDir dir_tmp("build-clip-document-broken", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/anim")));
    JAGE_CHECK(p::write_text(p::join(project, "assets/anim/broken.clip.json"), R"({"format": "jage-clip", "bones": [{"bone": "root", "t": [7]}]})"));
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!listed_build(o, r, error));
    std::printf("    broken clip document: %s\n", error.c_str());
    JAGE_CHECK(error.find("assets/anim/broken.clip.json") != std::string::npos && error.find("malformed keys") != std::string::npos);
    (void)p::remove_directory(dir);
}

JAGE_TEST(incremental, unchanged_packs_stay_and_the_folder_equals_a_clean_build) {
    const jage::test::TempDir dir_tmp_7("build-incremental", false);
    const std::string& dir = dir_tmp_7.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    const std::string out = p::join(dir, "out");
    const b::BuildResult r1 = build(project, runtime, out);
    JAGE_CHECK(r1.files_kept == 0 && r1.files_written == r1.files.size() && !r1.packs.empty());
    for (const b::PackReport& pk : r1.packs) JAGE_CHECK(!pk.reused);
    const b::BuildResult r2 = build(project, runtime, out);
    JAGE_CHECK(r2.build_id == r1.build_id && r2.files_written == 0 && r2.files_kept == r1.files.size());
    for (const b::PackReport& pk : r2.packs) JAGE_CHECK(pk.reused);
    copy_checkout(out, p::join(dir, "base"));
    JAGE_CHECK(p::write_file(p::join(project, "assets/ui/b.png"), noise_png(3)));
    const b::BuildResult r3 = build(project, runtime, out);
    // the estimate through both manifests (jage build --base) equals the one that reads every file
    b::ChunkIndex base_read, next_read, base_listed, next_listed;
    b::PatchReport read_all, listed;
    std::string estimate_error;
    JAGE_CHECK(b::index_build(out, 0, next_read, estimate_error) && b::index_build(p::join(dir, "base"), next_read.chunk, base_read, estimate_error));
    JAGE_CHECK(b::index_builds(p::join(dir, "base"), out, base_listed, next_listed, estimate_error));
    JAGE_CHECK(b::estimate_patch(base_read, next_read, out, b::Store::steam(), read_all, estimate_error) && b::estimate_patch(base_listed, next_listed, out, b::Store::steam(), listed, estimate_error));
    JAGE_CHECK(read_all.download > 0 && listed.download == read_all.download && listed.rewrite == read_all.rewrite && listed.changed_packages == read_all.changed_packages);
    JAGE_CHECK(r3.build_id != r1.build_id && r3.files_written == 1);
    for (const b::PackReport& pk : r3.packs) JAGE_CHECK(pk.reused == (pk.name != "ui"));
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = p::join(dir, "clean");
    o.runtime = runtime;
    o.clean = true;
    b::BuildResult clean;
    std::string error;
    JAGE_CHECK(listed_build(o, clean, error) && clean.build_id == r3.build_id && clean.files_kept == 0);
    std::vector<std::string> a, c;
    const auto walk = [](const std::string& root, const std::string& rel, std::vector<std::string>& files, const auto& self) -> void {
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(p::join(root, rel), entries)) return;
        for (const p::FileInfo& e : entries) {
            const std::string r = rel.empty() ? e.name : rel + "/" + e.name;
            if (e.directory) self(root, r, files, self);
            else files.push_back(r);
        }
    };
    walk(out, "", a, walk);
    walk(o.out, "", c, walk);
    std::sort(a.begin(), a.end());
    std::sort(c.begin(), c.end());
    JAGE_CHECK(a == c && !a.empty());
    for (const std::string& f : a) {
        std::vector<std::uint8_t> x, y;
        JAGE_CHECK(p::read_file(p::join(out, f), x) && p::read_file(p::join(o.out, f), y) && x == y);
    }
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), R"({"format": "jage-packs", "version": 1, "platforms": {")" + b::host_platform() + R"(": {"chunk": 4096}},
        "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]}, {"name": "ui", "include": [{"folder": "ui"}]}, {"name": "art", "include": [{"folder": "art"}]}]})"));
    const b::BuildResult r4 = build(project, runtime, out);
    for (const b::PackReport& pk : r4.packs) JAGE_CHECK(!pk.reused);
    (void)p::remove_directory(dir);
}

// A source rewritten with equal size and modification time is hashed again and rebuilds its pack, unsettled or, by its change time, settled; an untouched one stays trusted.
JAGE_TEST(incremental, an_unsettled_source_rewritten_with_equal_size_and_stamp_rebuilds_its_pack) {
    const jage::test::TempDir dir_tmp("build-incremental-stamp", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    const std::string out = p::join(dir, "out");
    const std::string note = p::join(project, "assets/ui/note.txt");
    JAGE_CHECK(p::write_text(note, "alpha-0001"));
    // Stamp 200 ms before build 1 starts: older than build 1 start yet within the 2 s settle margin.
    const std::int64_t fresh_stamp = p::wall_ns() - 200'000'000;
    JAGE_CHECK(p::set_modified_time(note, fresh_stamp));
    p::FileInfo fi;
    JAGE_CHECK(p::stat(note, fi));
    const std::int64_t recorded_stamp = fi.modified_ns;

    const b::BuildResult r1 = build(project, runtime, out);
    JAGE_CHECK(!r1.packs.empty());

    // Rewrite with different bytes of equal size and restore the exact modification time recorded by build 1.
    JAGE_CHECK(p::write_text(note, "omega-9999") && p::set_modified_time(note, recorded_stamp));
    JAGE_CHECK(p::stat(note, fi) && fi.size == 10u && fi.modified_ns == recorded_stamp);

    const b::BuildResult r2 = build(project, runtime, out);
    JAGE_CHECK(r2.build_id != r1.build_id && r2.files_written >= 1u);
    for (const b::PackReport& pk : r2.packs) JAGE_CHECK(pk.reused == (pk.name != "ui"));

    // Move the stamp well past the settle margin: build 3 marks the source settled in state-<platform>.json, build 4 reuses everything.
    const std::int64_t old_stamp = (p::wall_ns() / 1'000'000'000 - 86400) * 1'000'000'000;
    JAGE_CHECK(p::set_modified_time(note, old_stamp));
    const b::BuildResult r3 = build(project, runtime, out);
    JAGE_CHECK(r3.build_id == r2.build_id && r3.files_written == 0u);
    std::string state_text;
    j::Value state_json;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(project, "cache/build/state-" + b::host_platform() + ".json"), state_text));
    JAGE_CHECK(j::parse(state_text, state_json, pe));
    bool found_settled = false;
    if (const j::Value* sources = state_json.find("sources"); sources != nullptr && sources->type() == j::Type::Array) {
        for (const j::Value& e : sources->as_array()) {
            if (e.type() == j::Type::Array && e.as_array().size() >= 5) {
                const std::string& sp = e.as_array()[0].as_string();
                if (sp == "assets/ui/note.txt" || sp.ends_with("/assets/ui/note.txt")) {
                    found_settled = e.as_array()[4].type() == j::Type::Bool && e.as_array()[4].as_bool();
                }
            }
        }
    }
    JAGE_CHECK(found_settled);

    const b::BuildResult r4 = build(project, runtime, out);
    JAGE_CHECK(r4.build_id == r3.build_id && r4.files_written == 0u);
    for (const b::PackReport& pk : r4.packs) JAGE_CHECK(pk.reused);

    // a settled source under its old size and time again: the change time tells
    JAGE_CHECK(p::write_text(note, "sigma-5555") && p::set_modified_time(note, old_stamp));
    const b::BuildResult r5 = build(project, runtime, out);
    JAGE_CHECK(r5.build_id != r4.build_id);
    for (const b::PackReport& pk : r5.packs) JAGE_CHECK(pk.reused == (pk.name != "ui"));
    (void)p::remove_directory(dir);
}

// Acceptance: every build ships the third-party licence texts beside the player, listed in the signed manifest.
JAGE_TEST(notices, a_build_ships_the_third_party_notices) {
    const jage::test::TempDir dir_tmp_8("build-notices", false);
    const std::string& dir = dir_tmp_8.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "roads/surveys")));
    JAGE_CHECK(p::write_text(p::join(project, "roads/surveys/base.network.json"),
        R"({"format":"jage-network","version":1,"survey":{"sources":[{"name":"widths","licence":"ODbL-1.0","credit":"Open kerb contributors","year":2014},{"name":"surveyed-kerbs","licence":"dl-de/zero-2-0","credit":"Street survey 2014","year":2014}]}})"));
    const b::BuildResult r = build(project, runtime, p::join(dir, "out"));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(layout(p::join(dir, "out")), "THIRD_PARTY_NOTICES.txt"), text));
    JAGE_CHECK(text.find("widths (ODbL-1.0) Open kerb contributors") != std::string::npos);
    JAGE_CHECK(text.find("surveyed-kerbs (dl-de/zero-2-0) Street survey 2014") != std::string::npos);
    JAGE_CHECK(text.find("Manifold 3.5.4") != std::string::npos && text.find("Boost Software License") != std::string::npos);
    JAGE_CHECK(std::any_of(r.files.begin(), r.files.end(), [](const b::BuildFile& f) { return f.path == "THIRD_PARTY_NOTICES.txt"; }));
    // the engine's own row stands first: NOTICE and the licence of LICENSE, whose first line names it
    const std::string rule(80, '=');
    JAGE_CHECK(text.starts_with("Third-party software in JAGE and in the games built with it\n\n" + rule + "\nJAGE Engine " + std::string(jage::core::version_name()) + "\nLicence: Apache-2.0\n"));
    const std::string own = text.substr(0, text.find(rule + "\n", text.find(rule + "\n\n") + 1));
    JAGE_CHECK(own.find("\nSource: https://jage.io\n") != std::string::npos && own.find("This product includes JAGE Engine, made by SilentFuture.") != std::string::npos && (own.find("SPDX-License-Identifier: ") != std::string::npos || own.find("\nLicence: Apache-2.0\n") != std::string::npos));
    JAGE_CHECK(own.find("END OF TERMS AND CONDITIONS") != std::string::npos && own.find("roprietary") == std::string::npos && own.find("rights reserved") == std::string::npos);
    // the editor's Arabic face is the engine's: `jage notices` lists it, a game's notices do not; Roboto ships with the status line
    const std::string_view engine = jage::core::third_party_notices();
    JAGE_CHECK(engine.find("Roboto 2.001047") != std::string_view::npos && engine.find("Noto Naskh Arabic 2.021") != std::string_view::npos);
    JAGE_CHECK(engine.find("HarfBuzz 15.2.0") != std::string_view::npos);
    JAGE_CHECK(text.find("Roboto 2.001047") != std::string::npos && text.find("Noto Naskh Arabic") == std::string::npos);
    JAGE_CHECK(text.find("HarfBuzz") == std::string::npos);
    // only what is in this build: no row of another platform, of the build tools, of C# this game has none of or of a font it does not ship
    for (const char* absent : {"Slang", "SPIRV-Cross", "Noto Sans Thai", "Noto Color Emoji", ".NET"}) JAGE_CHECK(engine.find(rule + "\n" + absent) != std::string_view::npos && text.find(rule + "\n" + absent) == std::string::npos);
    std::string_view rows = text;
    for (std::size_t at = 0; (at = rows.find(rule + "\n")) != std::string_view::npos; rows.remove_prefix(at + 81)) {
        const std::string_view name = rows.substr(at + 81, rows.find('\n', at + 81) - at - 81);
        JAGE_CHECK(name.find("for iOS") == std::string_view::npos && name.find("for Android") == std::string_view::npos && name.find("ARCore") == std::string_view::npos);
        JAGE_CHECK(b::host_platform() == "windows" || name.find("DirectX") == std::string_view::npos);
    }
    if (b::host_platform() == "macos") {
        std::string beside;
        JAGE_CHECK(p::read_text(p::join(dir, "out/THIRD_PARTY_NOTICES.txt"), beside) && beside == text);  // for a player who does not open the application
    }
    // the published algorithms ship with their copyright lines and licence texts
    for (const char* notice : {"Khronos PBR Neutral 180b1a7bddec\nLicence: Apache-2.0", "Copyright: 2024 The Khronos Group, Inc.", "END OF TERMS AND CONDITIONS",
                               "webgl-noise 6abed1e77ed1\nLicence: MIT", "Copyright (C) 2011 by Ashima Arts (Simplex noise)", "Copyright (C) 2011-2016 by Stefan Gustavson",
                               "Hash without Sine 4djSRW\nLicence: MIT", "Copyright (c)2014 David Hoskins.",
                               "ACES reference transforms (aces-dev) v1.3.1", "Copyright \xC2\xA9 2015 Academy of Motion Picture Arts and Sciences (A.M.P.A.S.)", "Disclaimer of Warranty",
                               "BakingLab ACES fitted curve c3868af50d72\nLicence: MIT", "Copyright (c) 2016 MJP",
                               "NVIDIA FXAA 3.11\nLicence: BSD-3-Clause", "Copyright (c) 2014-2015, NVIDIA CORPORATION. All rights reserved.",
                               "Fast Rounded Rectangle Shadows 2026-12-26\nLicence: CC0-1.0", "after the shader of Evan Wallace's page",
                               "Mesa GLU 9.0.3\nLicence: SGI-B-2.0", "Copyright (C) 1991-2000 Silicon Graphics, Inc. All Rights Reserved.",
                               "OpenEXR v3.5.5\nLicence: BSD-3-Clause", "Copyright (c) Contributors to the OpenEXR Project", "Arm optimized-routines v26.07\nLicence: MIT", "Copyright (c) 1999-2022, Arm Limited.",
                               "fdlibm 5.3\nLicence: SunPro notice", "Developed at SunSoft, a Sun Microsystems, Inc. business.", "GeographicLib v2.2 (C library)\nLicence: MIT", "Copyright (c) 2012-2025, Charles Karney",
                               "GodotOceanWaves a171446f8174\nLicence: MIT", "Copyright (c) 2024 Ethan Truong", "meshoptimizer v1.3\nLicence: MIT", "Copyright (c) 2016-2026 Arseny Kapoulkine"}) {
        if (text.find(notice) == std::string::npos) { std::printf("    missing in the build's notices: %s\n", notice); JAGE_CHECK(false); }
    }
    // the sky is JAGE's own: no notice of a foreign skybox shader ships
    JAGE_CHECK(text.find("Unity built-in shaders") == std::string::npos);
    (void)p::remove_directory(dir);
}

JAGE_TEST(notices, a_cross_build_ships_the_target_catalogue_as_one_notice_file) {
    const jage::test::TempDir dir_tmp_9("cross-build-notices", false);
    const std::string& dir = dir_tmp_9.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string target = b::host_platform() == "windows" ? "linux" : "windows";
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\":\"" + target + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime-notices.json"), "{\"version\":1,\"platform\":\"" + target + R"(","entries":[
        {"name":"Target dependency","feature":"","text":"target licence\n"},
        {"name":"Optional dependency","feature":"csharp","text":"optional licence\n"},
        {"name":"SDK runtime","feature":"csharp","file":"dotnet/","text":"hosted licence\n"},
        {"name":"Native runtime","feature":"csharp","file":"game/JageGame.dll","text":"native licence\n"}]})"));
    b::BuildOptions o;
    o.project = make_project(p::join(dir, "project"));
    o.runtime = runtime;
    o.out = p::join(dir, "out");
    o.platform = target;
    o.server = true;
    b::BuildResult result;
    std::string text, error;
    // A project file under the same prefix is no runtime.
    jage::scene::Project settings;
    JAGE_CHECK(settings.open(o.project, error) && p::create_directories(p::join(o.project, "dotnet")));
    JAGE_CHECK(p::write_text(p::join(o.project, "dotnet/readme.txt"), "project data"));
    settings.settings().set("build", parse(R"({"loose": ["dotnet"]})"));
    JAGE_CHECK(settings.save(error));
    JAGE_CHECK(listed_build(o, result, error));
    JAGE_CHECK(p::read_text(p::join(o.out, "THIRD_PARTY_NOTICES.txt"), text));
    JAGE_CHECK(text == "Third-party software in JAGE and in the games built with it\n\ntarget licence\n");
    JAGE_CHECK(!p::exists(p::join(o.out, "runtime-notices.json")));
    JAGE_CHECK(std::count_if(result.files.begin(), result.files.end(), [](const b::BuildFile& f) { return f.path == "THIRD_PARTY_NOTICES.txt" && f.cls == "meta"; }) == 1);
    // A server can carry the SDK runtime without a single assembly of the project.
    const std::string fxr = "dotnet/host/fxr/10.0.17";
    JAGE_CHECK(p::create_directories(p::join(runtime, fxr)));
    JAGE_CHECK(p::write_text(p::join(runtime, fxr + "/hostfxr.dll"), "host"));
    o.out = p::join(dir, "hosted");
    JAGE_CHECK(listed_build(o, result, error));
    JAGE_CHECK(p::read_text(p::join(o.out, "THIRD_PARTY_NOTICES.txt"), text));
    JAGE_CHECK(text == "Third-party software in JAGE and in the games built with it\n\noptional licence\nhosted licence\ntarget licence\n");
    (void)p::remove_directory(dir);
}

JAGE_TEST(notices, survey_data_credits_reach_notices_and_check_credits_json) {
    const jage::test::TempDir dir_tmp("build-survey-credits", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    jage::scene::Project proj;
    std::string error;
    JAGE_CHECK(proj.open(project, error));
    jage::scene::Document w;
    w.set_name("valley");
    w.set_kind(jage::scene::DocumentKind::World);
    jage::scene::WorldGrid g;
    g.cell = 64.0; g.count_x = 1; g.count_z = 1; g.key = "{x:03}_{z:03}";
    w.set_grid(g);
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 9; wt.base = 0.0; wt.quantum = 0.01;
    wt.survey.set = true; wt.survey.crs = 25832; wt.survey.origin_east = 500000.0; wt.survey.origin_north = 5600000.0;
    wt.survey.scale = 1.0; wt.survey.convergence = 0.5; wt.survey.credit = "Open Elevation Data CC-BY 4.0";
    w.set_terrain(wt);
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(proj.add_document("valley", "world", false, false, &error, "scenes/valley") && proj.save(error) &&
               proj.save_document("valley", w, issues, error));
    const std::string chunk_dir = p::join(p::join(project, "scenes/valley/chunks"), "000_000");
    JAGE_CHECK(p::create_directories(chunk_dir));
    jage::scene::Document empty_chunk;
    empty_chunk.set_kind(jage::scene::DocumentKind::Chunk);
    empty_chunk.set_name("000_000");
    JAGE_CHECK(p::write_text(p::join(chunk_dir, "chunk.json"), jage::core::json::write(empty_chunk.scene_json()) + "\n"));
    jage::scene::HeightsHead hh;
    hh.samples = 9;
    hh.spacing = 8.0f;
    hh.corner[0] = 0.0; hh.corner[1] = 0.0; hh.corner[2] = 0.0;
    hh.stable = (1ULL << 62) | 1ULL;
    const std::vector<float> hvals(81, 0.0f);
    JAGE_CHECK(p::write_file(p::join(chunk_dir, "terrain.heights"), jage::scene::heights_bytes(hh, hvals)));

    // Without assets/ui/credits.json: Data sources lands in THIRD_PARTY_NOTICES.txt and build warns.
    const b::BuildResult r1 = build(project, runtime, p::join(dir, "out1"));
    JAGE_CHECK(r1.data_credits.size() == 1 && r1.data_credits[0].world == "valley" && r1.data_credits[0].credit == "Open Elevation Data CC-BY 4.0");
    std::string notices;
    JAGE_CHECK(p::read_text(p::join(layout(p::join(dir, "out1")), "THIRD_PARTY_NOTICES.txt"), notices));
    JAGE_CHECK(notices.find("Data sources\n") != std::string::npos && notices.find("valley: Open Elevation Data CC-BY 4.0\n") != std::string::npos);
    JAGE_CHECK(std::any_of(r1.warnings.begin(), r1.warnings.end(), [](const std::string& s) {
        return s.find("assets/ui/credits.json") != std::string::npos && s.find("Open Elevation Data CC-BY 4.0") != std::string::npos;
    }));

    // With assets/ui/credits.json lacking the line: build still warns naming the credit line.
    JAGE_CHECK(p::create_directories(p::join(project, "assets/ui")) &&
               p::write_text(p::join(project, "assets/ui/credits.json"),
                             R"({"format":"jage-credits","version":1,"title":"Demo","sections":[{"title":"Team","names":["Studio"]}]})"));
    const b::BuildResult r2 = build(project, runtime, p::join(dir, "out2"));
    JAGE_CHECK(std::any_of(r2.warnings.begin(), r2.warnings.end(), [](const std::string& s) {
        return s.find("assets/ui/credits.json") != std::string::npos && s.find("Open Elevation Data CC-BY 4.0") != std::string::npos;
    }));

    // Once assets/ui/credits.json includes the credit line, no credits warning is emitted.
    JAGE_CHECK(p::write_text(p::join(project, "assets/ui/credits.json"),
                             R"({"format":"jage-credits","version":1,"title":"Demo","sections":[{"title":"Data","names":["Open Elevation Data CC-BY 4.0"]}]})"));
    const b::BuildResult r3 = build(project, runtime, p::join(dir, "out3"));
    JAGE_CHECK(std::none_of(r3.warnings.begin(), r3.warnings.end(), [](const std::string& s) {
        return s.find("credits.json") != std::string::npos;
    }));
    (void)p::remove_directory(dir);
}

// Acceptance: a single texture change patches as its package plus the pack's table and the manifest, nothing else.
JAGE_TEST(texture, one_changed_texture_is_its_package_the_table_and_the_manifest) {
    const jage::test::TempDir dir_tmp_10("build-texture", false);
    const std::string& dir = dir_tmp_10.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    // 4 KiB chunks so the test's small packages each fill chunks of their own
    const std::string project = make_project(p::join(dir, "project"), R"({"format": "jage-packs", "version": 1,
        "platforms": {")" + b::host_platform() + R"(": {"chunk": 4096}},
        "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]},
                  {"name": "ui", "include": [{"folder": "ui"}]}, {"name": "art", "include": [{"folder": "art"}]}]})");
    (void)build(project, runtime, p::join(dir, "v1"));
    JAGE_CHECK(p::write_file(p::join(project, "assets/ui/b.png"), noise_png(3)));
    (void)build(project, runtime, p::join(dir, "v2"));
    const b::PatchReport r = estimate(p::join(dir, "v1"), p::join(dir, "v2"));
    JAGE_CHECK(r.changed_packages == std::vector<std::string>{"assets/ui/b.png"});
    JAGE_CHECK(delta_files(r) == listed(p::join(dir, "v2"), {"manifest.json", "manifest.sig", "packs/ui.jagepack"}));
    JAGE_CHECK(r.shifted.empty() && r.runtime == 0 && r.code == 0);
    // the pack's delta: the package's own chunks plus the table's
    b::Pack pack;
    std::string error;
    JAGE_CHECK(pack.open(p::join(layout(p::join(dir, "v2")), "packs/ui.jagepack"), error));
    const jage::core::Sha256 h = jage::core::sha256(noise_png(3));
    const b::PackEntry* e = pack.find(h);
    JAGE_CHECK(e != nullptr);
    if (e != nullptr) JAGE_CHECK(r.content <= (e->stored + 4095) / 4096 * 4096 + (pack.size() - pack.table_offset() + 4095) / 4096 * 4096);
    JAGE_CHECK(r.within_budget);
    (void)p::remove_directory(dir);
}

JAGE_TEST(shader_sources, tier_programs_follow_project_and_asset_includes_with_their_pack_rules) {
    const jage::test::TempDir dir("tier-shaders", false);
    const std::string project = dir.child("project");
    std::string error;
    jage::scene::Project settings;
    JAGE_CHECK(jage::scene::Project::create(project, "Tiers", error) && settings.open(project, error));
    settings.settings().set("quality", parse(R"({"tiers":{"low":{"features":[{"type":"FullScreenPass","shader":"shaders/low.slang"}]}}})"));
    for (auto& profile : settings.profiles()) if (profile.name == "desktop")
        profile.settings.set("quality", parse(R"({"keys":{"high":{"features":[{"type":"FullScreenPass","shader":"shaders/high.slang"}]}}})"));
    JAGE_CHECK(settings.save(error));
    JAGE_CHECK(p::create_directories(dir.child("project/shaders")) && p::create_directories(dir.child("project/assets/shaders")));
    JAGE_CHECK(p::write_text(dir.child("project/shaders/low.slang"), "import post_common;\n#include \"../common.inc\"\n"));
    JAGE_CHECK(p::write_text(dir.child("project/shaders/high.slang"), "#include \"../common.inc\"\n"));
    JAGE_CHECK(p::write_text(dir.child("project/common.inc"), "#include \"assets/shaders/value.h\"\n"));
    JAGE_CHECK(p::write_text(dir.child("project/assets/shaders/value.h"), "float value;\n"));
    JAGE_CHECK(p::write_text(dir.child("project/shaders/unused.slang"), "float unused;\n"));
    b::BuildOptions o;
    o.project = project;
    o.runtime = precompiled_runtime(dir.child("runtime"));
    o.platform = b::host_platform();
    for (bool development : {true, false}) {
        o.out = dir.child(development ? "development" : "shipping");
        o.development = development;
        b::BuildResult result;
        const bool ok = listed_build(o, result, error);
        if (!ok) std::printf("    tier shader build: %s\n", error.c_str());
        JAGE_CHECK(ok);
        if (!ok) return;
        b::Content content;
        JAGE_CHECK(content.open(o.out, key_of(o.out), error));
        std::vector<std::uint8_t> bytes;
        for (const char* path : {"shaders/low.slang", "shaders/high.slang", "common.inc", "assets/shaders/value.h"}) {
            const bool packed = content.read(path, bytes, error);
            std::printf("    %s %s packed=%d\n", development ? "development" : "shipping", path, static_cast<int>(packed));
            JAGE_CHECK(packed == development);
        }
        JAGE_CHECK(!content.read("shaders/unused.slang", bytes, error));
    }
    const auto validate = [&](const std::string& rules, std::string_view expected) {
        JAGE_CHECK(p::write_text(dir.child("project/packs.json"), R"({"format":"jage-packs","version":1,"packs":[)" + rules + "]}"));
        b::BuildResult result;
        std::string why;
        const bool ok = b::build_project(o, result, why);
        std::printf("    pack check: %s\n", why.c_str());
        JAGE_CHECK(!ok && why.find(expected) != std::string::npos);
    };
    const std::string clear = R"({"name":"base","include":[{"all":true}],"exclude":[{"list":"common.inc"}]})";
    validate(clear, "file:common.inc is in no pack");
    validate(clear + R"(,{"name":"sealed","encrypted":true,"include":[{"list":"common.inc"}]})", "shader common.inc is in the encrypted pack sealed");
    validate(clear + R"(,{"name":"tools","ship":false,"include":[{"list":"common.inc"}]})", "shader common.inc is in pack tools, which does not ship");
}

JAGE_TEST(shader_sources, renderer_shaders_and_includes_stay_in_the_project) {
    const jage::test::TempDir dir("shader-roots", false);
    const std::string project = dir.child("project");
    std::string error;
    jage::scene::Project settings;
    JAGE_CHECK(jage::scene::Project::create(project, "Roots", error) && settings.open(project, error));
    JAGE_CHECK(p::write_text(dir.child("outside.slang"), "float outside;\n"));
    JAGE_CHECK(p::write_text(dir.child("project/pass.slang"), "#include \"../outside.slang\"\n"));
    list_sources(project);
    const auto refused = [&](const std::string& path) {
        settings.settings().set("renderer", parse(R"({"features":[{"type":"FullScreenPass","shader":")" + path + R"("}]})"));
        JAGE_CHECK(settings.save(error));
        std::vector<b::PackItem> items;
        std::vector<std::string> warnings;
        std::string why;
        const bool ok = b::collect_items(project, items, warnings, why);
        std::printf("    checked %s: %s\n", path.c_str(), why.c_str());
        JAGE_CHECK(!ok && why.find(path) != std::string::npos);
    };
    refused("../outside.slang");
    refused("pass.slang");
    if (p::create_symlink(dir.child("outside.slang"), dir.child("project/link.slang"))) {
        refused("link.slang");
        JAGE_CHECK(p::write_text(dir.child("project/pass.slang"), "#include \"link.slang\"\n"));
        refused("pass.slang");
    }
}

namespace {
struct PassProject {
    const jage::test::TempDir dir{"built-pass", false};
    const std::string project = dir.child("project");
    const std::vector<std::pair<std::string, std::string>> env{{"JAGE_BATCH", "1"}, {"JAGE_GAME_DATA_DIR", dir.child("data")}, {"JAGE_USER_DATA_DIR", dir.child("user")}};

    explicit PassProject(std::string_view colour) {
        jage::scene::Project settings;
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(project, "Pass", error) && settings.open(project, error));
        settings.settings().set("renderer", parse(R"({"msaa":1,"features":[{"type":"FullScreenPass","name":"fill","shader":"shaders/fill.slang","entry":"fsFill","event":"AfterRendering"}]})"));
        for (auto& profile : settings.profiles()) if (profile.name == "desktop")
            profile.settings.set("quality", parse(R"({"tiers":["low"],"default":"low"})"));
        JAGE_CHECK(settings.save(error));
        jage::scene::Document scene;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(scene.load(dir.child("project/scenes/main"), issues));
        auto& camera = scene.create("Camera", jage::scene::LocalId{});
        camera.components["Transform"] = parse(R"({"position":[0,0,-5]})");
        camera.components["Camera"] = parse(R"({"fov":60,"near_plane":0.1,"far_plane":100})");
        JAGE_CHECK(scene.save(dir.child("project/scenes/main"), issues));
        JAGE_CHECK(p::create_directories(dir.child("project/shaders")));
        JAGE_CHECK(p::write_text(dir.child("project/shaders/fill.slang"),
                                 "#include \"colour.inc\"\nstruct FsIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
                                 "[shader(\"fragment\")] float4 fsFill(FsIn i) : SV_Target { return colour(); }\n"));
        JAGE_CHECK(p::write_text(dir.child("project/shaders/colour.inc"), colour));
        list_sources(project);
    }

    p::ProcessResult build(const std::string& out, bool development) const {
        const std::string platform = b::host_platform();
        std::vector<std::string_view> args{"build", project, "--platform", platform, "--runtime", JAGE_PLAYER_RUNTIME_DIR, "--out", out, "--json"};
        if (development) {
            args.emplace_back("--development");
#if defined(JAGE_TESTGAME_ASSEMBLY)
            args.emplace_back("--coreclr");
#endif
        }
        p::ProcessResult result;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, result, {}, env));
        return result;
    }
};
}  // namespace

#if defined(__APPLE__) || defined(_WIN32)  // the systems whose desktop player a build makes
JAGE_TEST(fullscreen_pass, a_built_game_draws_its_own_pass_live_and_at_a_fixed_rate) {
    if (!jage::test::require_graphics_device(b::detail::graphics_device_present(), "built full-screen pass")) return;
    const PassProject pass("float4 colour() { return float4(0, 1, 0, 1); }\n");
    std::string error;
    for (const bool development : {true, false}) {
        const std::string kind = development ? "development" : "shipping";
        const auto built = pass.build(pass.dir.child(kind), development);
        if (built.exit_code != 0) std::printf("    %s build failed: %s\n", kind.c_str(), (built.stdout_text + built.stderr_text).c_str());
        JAGE_CHECK(built.exit_code == 0);
        if (built.exit_code != 0) continue;
        const auto report = parse(built.stdout_text);
        const auto* exe = report.find("executable");
        JAGE_CHECK(exe && !exe->as_string().empty());
        if (!exe) continue;
        for (const bool fixed : {false, true}) {
            const std::string name = kind + (fixed ? "-fixed" : "-live");
            const std::string shot = pass.dir.child(name + ".png");
            std::size_t green = 0;
            // A live frame never waits for the pass's program, so a cold start gets more frames.
            for (const std::string_view frames : {"120", "1200", "12000"}) {
                std::vector<std::string_view> args{"--no-splash", "--batch-mode", "--offscreen", "--audio-device", "none", "--low-dpi", "--size", "160x90", "--frames", frames, "--screenshot", shot};
                if (fixed) args.insert(args.end(), {"--fixed-hz", "60"});
                p::ProcessResult played;
                JAGE_CHECK(p::run_process(p::ProgramClass::Engine, exe->as_string(), args, played, {}, pass.env));
                if (played.exit_code != 0) std::printf("    %s: %s\n", name.c_str(), (played.stdout_text + played.stderr_text).c_str());
                JAGE_CHECK(played.exit_code == 0);
                std::vector<std::uint8_t> bytes;
                jage::assets::Image image;
                JAGE_CHECK(p::read_file(shot, bytes) && jage::assets::decode_image(bytes, image, error));
                JAGE_CHECK(image.width == 160 && image.height == 90);
                green = 0;
                for (std::size_t i = 0; i + 3 < image.pixels.size(); i += 4)
                    if (image.pixels[i] < 5 && image.pixels[i + 1] > 250 && image.pixels[i + 2] < 5) ++green;
                std::printf("    %s frames=%s green=%zu of %ux%u\n", name.c_str(), std::string(frames).c_str(), green, image.width, image.height);
                if (fixed || green == 160u * 90u) break;
            }
            JAGE_CHECK(green == 160u * 90u);
        }
    }
}
#endif

JAGE_TEST(fullscreen_pass, a_broken_pass_is_reported_once_and_stops_the_census) {
    if (!jage::test::require_graphics_device(b::detail::graphics_device_present(), "broken full-screen pass")) return;
    const PassProject pass("this is not a shader\n");
    const auto once = [](const std::string& output) {
        constexpr std::string_view message = "the full-screen program fsFill of ";
        const auto at = output.find(message);
        return at != std::string::npos && output.find("fill.slang", at) != std::string::npos && output.find(message, at + 1) == std::string::npos;
    };
    const auto fixed = package_fixture::cli({"play", pass.project, "--offscreen", "--audio-device", "none", "--fixed-hz", "60", "--frames", "4", "--size", "160x90"}, pass.env);
    std::printf("    fixed exit=%d, stdout: %s    stderr: %s\n", fixed.exit_code, fixed.stdout_text.c_str(), fixed.stderr_text.c_str());
    JAGE_CHECK(fixed.exit_code == 0 && once(fixed.stderr_text));
    JAGE_CHECK(fixed.stdout_text.contains("issue: error renderer: the full-screen program fsFill of "));
    const auto broken = pass.build(pass.dir.child("broken"), true);
    std::printf("    build exit=%d, stdout: %s    stderr: %s\n", broken.exit_code, broken.stdout_text.c_str(), broken.stderr_text.c_str());
    JAGE_CHECK(broken.exit_code == 1 && broken.stdout_text.contains("the shader census run of ") && once(broken.stdout_text + broken.stderr_text));
}

JAGE_TEST(shader_sources, a_loose_folder_cannot_put_shader_sources_back_in_a_client) {
    const jage::test::TempDir dir("loose-shaders", false);
    b::BuildOptions o;
    o.project = make_project(dir.child("game"));
    o.runtime = precompiled_runtime(dir.child("runtime"));
    o.out = dir.child("out");
    o.platform = b::host_platform();
    jage::scene::Project settings;
    std::string error;
    JAGE_CHECK(settings.open(o.project, error));
    settings.settings().set("build", parse(R"({"loose": ["Extras"]})"));
    JAGE_CHECK(settings.save(error));
    const std::string folder = p::join(o.project, "Extras/test");
    JAGE_CHECK(p::create_directories(folder) && p::write_text(p::join(folder, "Example.HlSl"), "void example() {}"));
    b::BuildResult result;
    JAGE_CHECK(!listed_build(o, result, error) && error.find("Extras/test/Example.HlSl") != std::string::npos);
    o.development = true;
    JAGE_CHECK(listed_build(o, result, error) && p::exists(p::join(layout(o.out), "Extras/test/Example.HlSl")));
}

JAGE_TEST(shader_sources, a_precompiled_client_without_graphics_omits_project_shader_text) {
    const jage::test::TempDir dir("no-graphics-shaders", false);
    const std::string runtime = precompiled_runtime(dir.child("runtime"));
    const std::string project = make_project(dir.child("game"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/sea.hlsl"), "void wave() {}\n"));
    const std::string out = dir.child("out");
    const auto result = build(project, runtime, out);
    JAGE_CHECK(!result.player_draws);
    b::Content content;
    std::string error;
    JAGE_CHECK(content.open(out, key_of(out), error));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(!content.read("assets/art/sea.hlsl", bytes, error));
}

// Bug: a shader graph's custom function file stayed out of the packs, so a built game drew no sea.
JAGE_TEST(shader_sources, a_custom_function_file_ships_and_game_source_does_not) {
    const jage::test::TempDir dir_tmp_11("build-shader-sources", false);
    const std::string& dir = dir_tmp_11.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/sea.hlsl"), "void TpSea_float(float3 p, out float4 c) { c = 1; }\n"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/Game.cs"), "class Game {}\n"));
    const std::string out = p::join(dir, "out");
    (void)build(project, runtime, out);
    b::Content c;
    std::string error;
    JAGE_CHECK(c.open(out, key_of(out), error));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(c.read("assets/art/sea.hlsl", bytes, error) && !c.read("assets/art/Game.cs", bytes, error));
    (void)p::remove_directory(dir);
}

// Acceptance: a one-line game code change patches as the assembly plus the manifest, far under 20 MB (a server build's IL).
JAGE_TEST(code, a_code_change_patches_the_assembly_and_the_manifest_only) {
    const jage::test::TempDir dir_tmp_12("build-code", false);
    const std::string& dir = dir_tmp_12.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    std::vector<std::uint8_t> dll(700 * 1024, 7);
    JAGE_CHECK(p::write_file(p::join(dir, "Game.dll"), dll));
    // a licence notice the game ships beside its executable (project.json build.loose)
    jage::scene::Project settings;
    std::string error;
    JAGE_CHECK(settings.open(project, error) && p::write_text(p::join(project, "NOTICES.txt"), "notices"));
    settings.settings().set("build", parse(R"({"loose": ["NOTICES.txt"]})"));
    JAGE_CHECK(settings.save(error));
    (void)build(project, runtime, p::join(dir, "v1"), {p::join(dir, "Game.dll")}, true);
    std::string notices;
    JAGE_CHECK(p::read_text(p::join(dir, "v1/NOTICES.txt"), notices) && notices == "notices");
    dll[1000] = 8;
    JAGE_CHECK(p::write_file(p::join(dir, "Game.dll"), dll));
    (void)build(project, runtime, p::join(dir, "v2"), {p::join(dir, "Game.dll")}, true);
    const b::PatchReport r = estimate(p::join(dir, "v1"), p::join(dir, "v2"));
    JAGE_CHECK((delta_files(r) == std::vector<std::string>{"csharp/Game.dll", "manifest.json", "manifest.sig"}));
    JAGE_CHECK(r.content == 0 && r.runtime == 0 && r.code > 0 && r.download < 20 * 1000 * 1000);
    JAGE_CHECK(std::any_of(r.budgets.begin(), r.budgets.end(), [](const b::Budget& x) { return x.name == "code-only" && x.applies; }) && r.within_budget);
    (void)p::remove_directory(dir);
}

namespace {
std::vector<std::string> g_build_warnings;
void keep_warning(const jage::core::Diagnostic& d, void*) {
    if (d.severity == jage::core::Severity::Warning) g_build_warnings.emplace_back(d.message);
}
}  // namespace

// A project that names its game assemblies and has no code folder to hash ships player.code "untrusted" with the build's Warning, as
// its source run sets untrusted with the reason; a server of that build compares no client's code and says so (manual 28, "player.code").
JAGE_TEST(code, named_assemblies_without_a_code_folder_ship_an_untrusted_code) {
    const jage::test::TempDir dir_tmp_13("build-named-code", false);
    const std::string& dir = dir_tmp_13.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::write_file(p::join(project, "Game.dll"), std::vector<std::uint8_t>(4096, 7)));
    jage::scene::Project settings;
    std::string error;
    JAGE_CHECK(settings.open(project, error));
    j::Value player = settings.settings().find("player") != nullptr ? *settings.settings().find("player") : parse("{}");
    player.set("assemblies", parse(R"(["Game.dll"])"));
    settings.settings().set("player", player);
    JAGE_CHECK(settings.save(error));
    g_build_warnings.clear();
    jage::core::set_diagnostic_sink(&keep_warning, nullptr);
    (void)build(project, runtime, p::join(dir, "out"), {}, true);
    jage::test::install_sink();
    std::string text;
    JAGE_CHECK(p::read_text(p::join(layout(p::join(dir, "out")), "manifest.json"), text));
    const j::Value m = parse(text);
    const j::Value* code = m.find("player") != nullptr ? m.find("player")->find("code") : nullptr;
    JAGE_CHECK(code != nullptr && code->as_string() == "untrusted");
    JAGE_CHECK(std::any_of(g_build_warnings.begin(), g_build_warnings.end(), [](const std::string& w) { return w.find("this build's game code has no sources hash (") != std::string::npos; }));
    // the game reads no code id from it: an untrusted code is no identity (manual 28, "The game's identity")
    b::Content c;
    b::GameSetup setup;
    JAGE_CHECK(c.begin_game(p::join(dir, "out"), b::trusted_manifest_key(), p::join(dir, "state"), setup, error) && c.finish_game(setup, error));
    JAGE_CHECK(setup.code == "untrusted" && setup.code_id().empty() && !setup.build.empty());
    b::GameSetup hashed;
    hashed.code = std::string(64, 'a');
    JAGE_CHECK(hashed.code_id() == hashed.code);
    hashed.code = std::string(64, 'A');
    JAGE_CHECK(hashed.code_id().empty());
    (void)p::remove_directory(dir);
}

JAGE_TEST(mount, an_absolute_model_map_found_by_its_other_name_reads_from_the_built_table) {
    namespace a = jage::assets;
    const jage::test::TempDir tmp("build-found-map", false);
    const std::string project = make_project(tmp.child("project")), out = tmp.child("out");
    const std::string model = "art/bird.fbx", file = "art/maps/plumage.png";
    const std::string recorded = "E:/studio/old-export.png";
    const std::string fbx = R"(; FBX 7.4.0 project file
Objects: {
 Geometry: 1, "Geometry::Wing", "Mesh" {
  Vertices: *9 {
   a: 0,0,0,1,0,0,0,1,0
  }
  PolygonVertexIndex: *3 {
   a: 0,1,-3
  }
 }
 Model: 2, "Model::Wing", "Mesh" {
 }
 Material: 3, "Material::Feathers", "" {
 }
 Texture: 4, "Texture::Colour", "" {
  RelativeFilename: "E:/studio/old-export.png"
  FileName: "D:/library/plumage.png"
 }
}
Connections: {
 C: "OO",1,2
 C: "OO",3,2
 C: "OP",4,3,"DiffuseColor"
}
)";
    const auto assets = p::join(project, "assets");
    JAGE_CHECK(p::create_directories(p::join(assets, "art/maps")));
    JAGE_CHECK(p::write_file(p::join(assets, file), noise_png(73, 64)) && p::write_text(p::join(assets, model), fbx));
    const auto result = build(project, make_runtime(tmp.child("runtime")), out);
    if (result.build_id.empty()) { JAGE_CHECK(false); return; }
    b::Content content;
    std::string error;
    if (!content.open(out, key_of(out), error)) { JAGE_CHECK(false); return; }
    const std::string root = p::join(layout(out), "content");
    content.mount(root);
    a::Database db(root);
    JAGE_CHECK(db.open());
    const auto table = a::project_texture_table(db.root(), db.manifest());
    if (!table.table || !table.table->model_textures.contains(model)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(table.table->model_textures.at(model).contains(a::model_texture_blob_slot(a::ModelTextureRole::Color, recorded)));
    a::Image pixels;
    JAGE_CHECK(a::load_model_texture(db, a::model_texture_reference(model, a::ModelTextureRole::Color, recorded), pixels, error));
    JAGE_CHECK(pixels.width == 64 && pixels.height == 64 && db.derivations().hits() > 0);
}

// The runtime side: the signed manifest verifies, packages are found by hash, the asset database opens over the mount, a model's mesh derivation is read from the packs;
// damage and a wrong key are refused. Bugs: the index kept absolute intermediate paths, and a derivation whose store failed was dropped.
JAGE_TEST(mount, the_player_reads_its_content_through_the_verified_mount) {
    const jage::test::TempDir dir_tmp_14("build-mount", false);
    const std::string& dir = dir_tmp_14.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"), R"({"format": "jage-packs", "version": 1, "packs": [
        {"name": "base", "include": [{"type": ["project", "scene", "prefab"]}], "compression": {"project": "deflate", "scene": "deflate"}},
        {"name": "ui", "include": [{"folder": "ui"}], "encrypted": true}, {"name": "art", "include": [{"folder": "art"}]}]})");
    // ui/b.png is a Single sprite: its record in the built index carries the key_version it imported under
    std::string manifest_text;
    JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), manifest_text) && manifest_text.ends_with("}]}"));
    manifest_text.insert(manifest_text.size() - 2, R"(, {"id": "00000000000000c3", "path": "ui/b.png", "licence": "proprietary", "settings": {"sprite_mode": "single"}})");
    manifest_text.insert(manifest_text.size() - 2, R"(, {"id": "00000000000000d4", "path": "art/open.sequence.json", "licence": "proprietary"})");
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/open.sequence.json"),
        R"({"format":"jage-sequence","version":1,"duration_ns":600,"frame_rate":30,"tracks":[]})"));
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), manifest_text));
    std::string index_text;
    const std::string out = p::join(dir, "out");
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = out;
    o.runtime = runtime;
    b::PackKey key{};
    key.fill(0x42);
    o.pack_keys["ui"] = key;
    b::BuildResult result;
    std::string error;
    JAGE_CHECK(listed_build(o, result, error));
    JAGE_CHECK(p::read_text(p::join(project, "cache/index.json"), index_text) && index_text.find("\"intermediate_dir\": \"intermediate/") != std::string::npos);
    const std::string root = p::join(layout(out), "content");
    {
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        c.set_key("ui", key);
        c.mount(root);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(root, "assets/ui/a.png"), bytes) && bytes == noise_png(1));
        JAGE_CHECK(c.read_hash(jage::core::sha256(noise_png(2)), bytes, error) && bytes == noise_png(2));
        JAGE_CHECK(p::is_directory(p::join(root, "scenes/main")) && !p::write_text(p::join(root, "x.txt"), "no"));
        jage::assets::Database db(root);
        JAGE_CHECK(db.open());
        jage::sequencer::Document opening;
        JAGE_CHECK(jage::sequencer::load_asset(db, {0xd4}, opening, error));
        JAGE_CHECK(opening.duration_ns() == 600 && opening.issues.empty());
        JAGE_CHECK(!jage::sequencer::load_asset(db, {0xc3}, opening, error));
        const auto model = db.find(jage::assets::AssetId::parse(kModelId));
        JAGE_CHECK(model != nullptr && model->imported);
        const jage::assets::AssetId sheet = jage::assets::AssetId::parse("00000000000000c3");
        const auto sprite_texture = db.find(sheet);
        jage::assets::SpriteInfo sprite;
        JAGE_CHECK(sprite_texture != nullptr && sprite_texture->key_version == jage::assets::kSpriteTableVersion && jage::assets::read_sprite(db, jage::assets::AssetId::sub(sheet, "sprite:b"), sprite) && sprite.def.name == "b");
        jage::assets::MeshPrimitive prim;
        jage::core::Sha256 hash;
        JAGE_CHECK(jage::assets::load_model_primitive(db, jage::assets::AssetId::parse(kModelId), prim, hash, error));
        jage::assets::MeshBlob blob;
        JAGE_CHECK(jage::assets::derive_mesh(db.derivations(), prim, hash, jage::assets::MeshTarget{}, blob, error) && db.derivations().hits() == 1 && !blob.lods.empty());
        // a model's own material and its derived metallic-roughness map ship: read from the packs, nothing derived
        jage::assets::ModelMaterial mm;
        jage::assets::Image mr;
        const auto ext = db.find_path("art/ext_materials.gltf");
        JAGE_CHECK(ext != nullptr && jage::assets::load_model_material(db, jage::assets::AssetId::sub(ext->id, "material:Transformed"), mm, error) && mm.model_path == "art/ext_materials.gltf" && mm.index == 0);
        JAGE_CHECK(jage::assets::load_model_texture(db, jage::assets::model_texture_reference(mm.model_path, jage::assets::ModelTextureRole::MetallicRoughness, jage::assets::metallic_roughness_source(mm.material)), mr, error) && mr.width > 0);
        JAGE_CHECK(db.derivations().hits() == 2 && db.derivations().misses() == 0);
        // the animation system reads an animated model as its rig and its clips derived: both ship, its source does not
        std::vector<std::string> clip_files;
        const auto animated = db.find_path("art/scene.fbx");
        const std::uint64_t sources = jage::animation::model_sources_read(), made = jage::animation::clip_compressions();
        JAGE_CHECK(animated != nullptr && !p::exists(p::join(root, "assets/art/scene.fbx")) && p::exists(p::join(root, jage::animation::model_rig_path(animated->id.value))));
        JAGE_CHECK(jage::animation::derive_model_clips(root, "art/scene.fbx", clip_files, error));
        JAGE_CHECK(jage::animation::model_sources_read() == sources && jage::animation::clip_compressions() == made);
        JAGE_CHECK(clip_files.size() == 1);
        for (const std::string& f : clip_files) JAGE_CHECK(p::exists(f));
    }
    JAGE_CHECK(!p::exists(p::join(root, "project.json")));  // unmounted with the content
    {
        b::Content locked;
        JAGE_CHECK(locked.open(out, key_of(out), error));
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(!locked.read("assets/ui/a.png", bytes, error) && error.find("encrypted") != std::string::npos);
        JAGE_CHECK(locked.read("project.json", bytes, error));
    }
    b::Content wrong;
    JAGE_CHECK(!wrong.open(out, b::SigningKey{}.public_hex(), error));
    // one changed byte in the manifest, then in a package
    std::vector<std::uint8_t> manifest;
    JAGE_CHECK(p::read_file(p::join(layout(out), "manifest.json"), manifest));
    manifest[manifest.size() / 2] ^= 1;
    JAGE_CHECK(p::write_file(p::join(layout(out), "manifest.json"), manifest));
    b::Content damaged;
    JAGE_CHECK(!damaged.open(out, key_of(out), error) && error.find("does not verify") != std::string::npos);
    manifest[manifest.size() / 2] ^= 1;
    JAGE_CHECK(p::write_file(p::join(layout(out), "manifest.json"), manifest));
    std::vector<std::uint8_t> bytes, pack;
    {
        b::Content whole;
        JAGE_CHECK(whole.open(out, key_of(out), error) && whole.read("assets/art/crate.material.json", bytes, error));
    }
    const std::uint64_t at = package_at(out, "packs/art.jagepack", bytes), chunk = at / b::kVerifyChunk;
    JAGE_CHECK(p::read_file(p::join(layout(out), "packs/art.jagepack"), pack) && at < pack.size());
    pack[static_cast<std::size_t>(at)] ^= 1;
    JAGE_CHECK(p::write_file(p::join(layout(out), "packs/art.jagepack"), pack));
    b::Content tampered;
    JAGE_CHECK(tampered.open(out, key_of(out), error));
    const std::string named = "packs/art.jagepack does not match the manifest: chunk " + std::to_string(chunk) + " at byte " + std::to_string(chunk * b::kVerifyChunk) + " ";
    JAGE_CHECK(!tampered.read("assets/art/crate.material.json", bytes, error) && error.find(named) != std::string::npos);
    (void)p::remove_directory(dir);
}

// A model's own file ships where something opens it by its path: a csg tree's mesh, or keep_source in its settings; the build's report names it once.
JAGE_TEST(mount, a_model_file_something_opens_by_path_ships_beside_its_rig) {
    const jage::test::TempDir dir("build-model-file");
    const std::string runtime = make_runtime(dir.child("runtime")), project = make_project(dir.child("project"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/gate.json"), R"({"gates": [{"cut": {"subtract": [{"box": [4, 4, 4]}, {"hull": {"mesh": "assets/art/scene.fbx"}}]}}]})"));
    // a game's own table of models is no tree: what it names is drawn from the import
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/rocks.json"), R"({"rocks": [{"mesh": "art/ext_materials.gltf"}]})"));
    const auto has = [&](const std::string& out, const std::string& file) {
        b::Content c;
        std::string error;
        std::vector<std::uint8_t> shipped, own;
        JAGE_CHECK(c.open(out, key_of(out), error));
        return c.read("assets/" + file, shipped, error) && p::read_file(p::join(project, "assets/" + file), own) && shipped == own;
    };
    const std::string first = dir.child("first"), second = dir.child("second");
    const b::BuildResult tree = build(project, runtime, first);
    for (const auto& m : tree.model_sources) std::printf("    assets/%s, %llu bytes: %s\n", m.path.c_str(), static_cast<unsigned long long>(m.bytes), m.reader.c_str());
    JAGE_CHECK(has(first, "art/scene.fbx") && !has(first, "art/ext_materials.gltf"));
    JAGE_CHECK(tree.model_sources.size() == 1 && tree.model_sources[0].path == "art/scene.fbx" && tree.model_sources[0].bytes > 0 && tree.model_sources[0].reader == "the csg tree assets/art/gate.json");
    // the tree gone, the project says it for the other model
    jage::assets::Manifest listed;
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/gate.json"), R"({"gates": []})") && listed.load(p::join(project, "assets.manifest.json")));
    const auto* other = listed.find_path("art/ext_materials.gltf");
    JAGE_CHECK(other != nullptr);
    if (other == nullptr) return;
    listed.find(other->id)->settings = parse(R"({"keep_source": true})");
    JAGE_CHECK(listed.save());
    const b::BuildResult said = build(project, runtime, second);
    JAGE_CHECK(!has(second, "art/scene.fbx") && has(second, "art/ext_materials.gltf") && said.model_sources.size() == 1 && said.model_sources[0].reader == "keep_source in its settings");
}

namespace {
// What a module that is linked in says of a project's files; it speaks only where the test below laid one of its own.
constexpr std::string_view kAdvised = "advised-by-a-module.txt";
void advise(const jage::assets::Database& db, std::vector<std::string>& warnings) {
    for (const jage::assets::AssetRecord& r : db.records()) if (r.path == kAdvised) warnings.push_back("assets/" + r.path + ": its module has advice");
}
const jage::core::Registration advice{jage::assets::import_checks, jage::assets::ImportCheck{"test advice", &advise}};
}  // namespace
JAGE_TEST(packs, a_build_passes_on_the_advice_of_a_module_as_the_scan_does) {
    const jage::test::TempDir tmp("build-advice");
    const std::string project = p::join(tmp.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "Advice", error));
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    JAGE_CHECK(listed_collect(project, items, warnings, error) && std::ranges::count(warnings, "assets/advised-by-a-module.txt: its module has advice") == 0);
    JAGE_CHECK(p::write_text(p::join(project, "assets/" + std::string(kAdvised)), "text"));
    warnings.clear();
    JAGE_CHECK(listed_collect(project, items, warnings, error) && std::ranges::count(warnings, "assets/advised-by-a-module.txt: its module has advice") == 1);
}

// A scene whose prefab instance climbs out of the project: the build's document derivation refuses it and names the refusal.
JAGE_TEST(packs, a_prefab_path_that_climbs_out_of_the_project_is_refused_by_the_build) {
    const jage::test::TempDir dir_tmp("build-prefab-climb", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project"));
    jage::scene::Document crate;
    crate.set_name("crate");
    crate.set_prefab(true);
    (void)crate.create("Crate", jage::scene::LocalId{});
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(crate.save(p::join(dir, "outside/crate"), issues));
    std::vector<b::PackItem> before;
    std::vector<std::string> before_warnings;
    std::string before_error;
    JAGE_CHECK(listed_collect(project, before, before_warnings, before_error));
    jage::scene::Document doc;
    JAGE_CHECK(doc.load(p::join(project, "scenes/main"), issues));
    jage::scene::Entity& e = doc.create("Climber", jage::scene::LocalId{});
    e.prefab = std::make_unique<jage::scene::PrefabInstance>();
    e.prefab->path = "../outside/crate";
    JAGE_CHECK(doc.save(p::join(project, "scenes/main"), issues));
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(listed_collect(project, items, warnings, error));
    JAGE_CHECK(std::any_of(warnings.begin(), warnings.end(), [](const std::string& w) { return w.find("prefab refused") != std::string::npos && w.find("climbs out") != std::string::npos; }));
    // nothing from outside reached the build: the same items as before the instance, no source outside
    const auto keys = [](const std::vector<b::PackItem>& v) { std::vector<std::string> k; for (const b::PackItem& i : v) k.push_back(i.key); std::sort(k.begin(), k.end()); return k; };
    JAGE_CHECK(keys(items) == keys(before));
    for (const b::PackItem& i : items) for (const std::string& f : i.sources) JAGE_CHECK(f.find("outside") == std::string::npos);
}

// Bug: a link in localization/ (or layout-extras/) to a folder outside the project shipped that folder's files, credentials included.
JAGE_TEST(packs, a_link_that_leaves_the_project_ships_nothing_and_fails_the_build) {
    const jage::test::TempDir dir_tmp_15("build-links", false);
    const std::string& dir = dir_tmp_15.path();
    const std::string runtime = make_macos_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    const std::string secrets = p::join(dir, "secrets");
    JAGE_CHECK(p::create_directories(secrets) && p::write_text(p::join(secrets, "source.json"), R"({"token": "secret"})"));
    JAGE_CHECK(p::create_directories(p::join(project, "localization")) && p::write_text(p::join(project, "localization/source.json"), R"({"terms": {}})"));
    JAGE_CHECK(p::create_directory_link(secrets, p::join(project, "localization/ext")));
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(!listed_collect(project, items, warnings, error) && error.find("localization/ext leads outside the project") != std::string::npos);
    JAGE_CHECK(std::none_of(items.begin(), items.end(), [](const b::PackItem& i) { return i.key.find("ext/") != std::string::npos; }));
    // a link that stays inside the project ships what it names
    JAGE_CHECK(p::remove_link(p::join(project, "localization/ext")) && p::create_directories(p::join(project, "terms")) && p::write_text(p::join(project, "terms/source.json"), "{}"));
    JAGE_CHECK(p::create_directory_link(p::join(project, "terms"), p::join(project, "localization/ext")));
    items.clear();
    JAGE_CHECK(listed_collect(project, items, warnings, error) && std::any_of(items.begin(), items.end(), [](const b::PackItem& i) { return i.key == "file:localization/ext/source.json"; }));
    JAGE_CHECK(p::remove_link(p::join(project, "localization/ext")));
    // a folder of the derivation cache moved out and linked back: its derived mesh leaves the project too
    std::string shard;
    for (const b::PackItem& i : items)
        if (i.key == "asset:art/scene.fbx") for (const std::string& s : i.sources) if (s.starts_with("cache/derived/")) shard = std::string(p::parent_path(s));
    JAGE_CHECK(!shard.empty());
    if (shard.empty()) return;
    JAGE_CHECK(p::rename(p::join(project, shard), p::join(dir, "moved-shard")) && p::create_directory_link(p::join(dir, "moved-shard"), p::join(project, shard)));
    items.clear();
    JAGE_CHECK(!listed_collect(project, items, warnings, error) && error.find(shard + "/") != std::string::npos);
    JAGE_CHECK(p::remove_link(p::join(project, shard)) && p::rename(p::join(dir, "moved-shard"), p::join(project, shard)));
    // the files a build puts beside the game
    JAGE_CHECK(p::create_directories(p::join(project, "layout-extras")) && p::create_directory_link(secrets, p::join(project, "layout-extras/docs")));
    b::BuildOptions o;
    o.project = project;
    o.platform = "macos";
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    b::BuildResult r;
    JAGE_CHECK(!listed_build(o, r, error) && error.find("layout-extras/docs leads outside the project") != std::string::npos && !p::exists(p::join(o.out, "docs/source.json")));
    JAGE_CHECK(p::remove_link(p::join(project, "layout-extras/docs")));
    (void)p::remove_directory(dir);
}

// player.android_drivers: the file ships as a project file; a row the parser refuses or a path outside the project fails the build (manual 08, "Driver list").
JAGE_TEST(packs, a_projects_driver_list_ships_and_a_bad_row_path_or_graphics_choice_fails_the_build) {
    const jage::test::TempDir tmp("build-drivers", false);
    const std::string project = make_project(p::join(tmp.path(), "project"));
    jage::scene::Project settings;
    std::string error;
    JAGE_CHECK(settings.open(project, error));
    const auto name = [&](std::string_view file) {
        settings.settings().set("player", parse(std::string(R"({"android_drivers": ")") + std::string(file) + "\"}"));
        return settings.save(error);
    };
    const auto collected = [&](std::vector<b::PackItem>& items) {
        std::vector<std::string> warnings;
        items.clear();
        return listed_collect(project, items, warnings, error);
    };
    std::vector<b::PackItem> items;
    JAGE_CHECK(p::write_text(p::join(project, "drivers.json"), R"({"rows": [{"model": "TB311FU", "class": "vk11", "reason": "r", "source": "TICKET-1"}]})") && name("drivers.json"));
    JAGE_CHECK(collected(items) && std::any_of(items.begin(), items.end(), [](const b::PackItem& i) { return i.key == "file:drivers.json"; }));
    JAGE_CHECK(p::write_text(p::join(project, "drivers.json"), R"({"rows": [{"model": "TB311FU", "class": "vk11"}]})"));
    JAGE_CHECK(!collected(items) && error.find("needs a reason and a source") != std::string::npos);
    JAGE_CHECK(name("../drivers.json") && !collected(items) && error.find("is not a path inside the project folder") != std::string::npos);
    // player.android_graphics takes auto, vulkan or gles
    settings.settings().set("player", parse(R"({"android_graphics": "metal"})"));
    JAGE_CHECK(settings.save(error) && !collected(items) && error.find("player.android_graphics is \"metal\": auto, vulkan or gles") != std::string::npos);
    settings.settings().set("player", parse(R"({"android_graphics": "gles"})"));
    JAGE_CHECK(settings.save(error) && collected(items));
    // the API player.android_graphics names needs its pack in player.android_graphics_classes, and the list is checked
    settings.settings().set("player", parse(R"({"android_graphics": "gles", "android_graphics_classes": ["vulkan-bounded"]})"));
    JAGE_CHECK(settings.save(error) && !collected(items) && error.find("player.android_graphics is gles and player.android_graphics_classes makes no gles pack") != std::string::npos);
    settings.settings().set("player", parse(R"({"android_graphics": "vulkan", "android_graphics_classes": ["gles"]})"));
    JAGE_CHECK(settings.save(error) && !collected(items) && error.find("player.android_graphics is vulkan and player.android_graphics_classes makes no vulkan pack") != std::string::npos);
    settings.settings().set("player", parse(R"({"android_graphics_classes": ["metal"]})"));
    JAGE_CHECK(settings.save(error) && !collected(items) && error.find("player.android_graphics_classes is [\"metal\"]") != std::string::npos);
    settings.settings().set("player", parse(R"({"android_graphics": "gles", "android_graphics_classes": ["gles"]})"));
    JAGE_CHECK(settings.save(error) && collected(items));
    settings.settings().set("player", parse(R"({"android_graphics": "gles", "android_graphics_classes": ["gles-indexed"]})"));
    JAGE_CHECK(settings.save(error) && collected(items));
}

// A client build ships one table of spoken lines per language: the track of each line as a source run derives it. A server ships none.
JAGE_TEST(packs, a_build_names_the_faults_of_the_shipped_ui_files) {
    const jage::test::TempDir dir("build-ui-faults", false);
    const std::string project = make_project(p::join(dir.path(), "project"));
    const auto faults = [&] {
        std::vector<b::PackItem> items;
        std::vector<std::string> warnings, named;
        std::string error;
        JAGE_CHECK(listed_collect(project, items, warnings, error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        for (const std::string& w : warnings) if (w.starts_with("assets/ui/")) named.push_back(w);
        for (const std::string& w : named) std::printf("    %s\n", w.c_str());
        const auto shipped = std::ranges::count_if(items, [](const b::PackItem& it) { return it.key == "asset:ui/hud.uss" || it.key == "asset:ui/hud.xml" || it.key == "asset:ui/data.xml"; });
        JAGE_CHECK(shipped == 3);
        return named;
    };
    JAGE_CHECK(p::write_text(p::join(project, "assets/ui/hud.uss"), ".box { width: 40px; }\n"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/ui/hud.xml"), "<UI><Label class=\"box\" text=\"x\"/></UI>\n"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/ui/data.xml"), "<table><row></table>\n"));
    JAGE_CHECK(faults().empty());
    JAGE_CHECK(p::write_text(p::join(project, "assets/ui/hud.uss"), ".box { width: 40px; }\n.box { text-glow: 3px; }\n"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/ui/hud.xml"), "<UI>\n<Label class=\"box\"></UI>\n"));
    const std::vector<std::string> named = faults();
    JAGE_CHECK(named.size() == 2 && std::ranges::count(named, std::string("assets/ui/hud.uss:2: unknown declaration text-glow: 3px")) == 1);
    JAGE_CHECK(std::ranges::any_of(named, [](const std::string& w) { return w.starts_with("assets/ui/hud.xml:") && w.ends_with("the document does not open"); }));
}

JAGE_TEST(packs, spoken_lines_ship_as_a_table_per_language) {
    const jage::test::TempDir dir_tmp("build-voices", false);
    const std::string project = make_project(p::join(dir_tmp.path(), "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/voice/en")) && p::write_file(p::join(project, "assets/voice/en/greet.wav"), tone_wav(0.5)));
    jage::text::LocalizationSource source;
    for (const char* code : {"en", "de"}) (void)source.add_language(code);
    for (const char* term : {"greet", "gone"}) (void)source.define(term);
    source.table("en")->entry("greet").value = "Ahoy";
    source.table("en")->entry("greet").voice = {"voice/en/greet.wav", {}};
    source.table("de")->entry("greet").value = "Moin";
    source.table("en")->entry("gone").value = "Gone";
    source.table("en")->entry("gone").voice = {"voice/en/gone.wav", {}};
    std::string error;
    JAGE_CHECK(source.save(p::join(project, "localization/story"), error));
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    JAGE_CHECK(listed_collect(project, items, warnings, error));
    const auto has = [&](std::string_view key) { return std::ranges::any_of(items, [&](const b::PackItem& i) { return i.key == key; }); };
    JAGE_CHECK(has("file:cache/speech/en.speech") && has("file:cache/speech/de.speech"));
    JAGE_CHECK(std::ranges::count_if(warnings, [](const std::string& w) { return w.find("voice/en/gone.wav") != std::string::npos; }) == 1);
    for (const auto& [code, words] : {std::pair{"en", "Ahoy"}, std::pair{"de", "Moin"}}) {
        std::vector<std::uint8_t> table;
        jage::assets::SpeechTrack shipped, derived;
        jage::assets::DerivationCache cache(p::join(project, "cache/derived"));
        JAGE_CHECK(p::read_file(p::join(project, jage::audio::speech_table_path(code)), table) && jage::assets::find_speech_track(table, "greet", shipped) && !jage::assets::find_speech_track(table, "gone", derived));
        JAGE_CHECK(jage::assets::derive_speech_file(p::join(project, "assets/voice/en/greet.wav"), {"Ahoy", "en", words, code}, cache, derived, error));
        JAGE_CHECK(shipped.cues.size() == 1 && shipped.cues[0].text == words && jage::assets::serialize_speech_track(shipped) == jage::assets::serialize_speech_track(derived));
    }
}

// A model's texture ships as the item the import found it in: the exporter's <model>.fbm/ folder as the FBX records it, or beside the model by name.
// A build ships shader-globals.json, warns about a wrong entry and stops at a file nobody can read.
JAGE_TEST(packs, a_projects_shader_globals_ship_and_a_broken_file_fails_the_build) {
    const jage::test::TempDir tmp("build-shader-globals", false);
    const std::string project = make_project(p::join(tmp.path(), "project")), file = p::join(project, "shader-globals.json");
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    std::string error;
    const auto collected = [&](std::string_view text) {
        items.clear();
        warnings.clear();
        error.clear();
        return p::write_text(file, text) && listed_collect(project, items, warnings, error);
    };
    const auto warned = [&] { return std::any_of(warnings.begin(), warnings.end(), [](const std::string& w) { return w.find("_Bad") != std::string::npos; }); };
    JAGE_CHECK(collected(R"({"format": "jage-shader-globals", "version": 1, "globals": {"_A": {"float": 1}, "_Bad": {"vector": [1]}}})") && warned());
    JAGE_CHECK(std::any_of(items.begin(), items.end(), [](const b::PackItem& i) { return i.key == "file:shader-globals.json"; }));
    JAGE_CHECK(!collected("{\"format\": ") && error.find("shader-globals.json") != std::string::npos);
    JAGE_CHECK(!collected("{}") && error.find("shader-globals.json") != std::string::npos);
}

JAGE_TEST(packs, a_models_texture_in_its_fbm_folder_is_an_item_of_the_build) {
    const jage::test::TempDir dir_tmp("build-fbm", false);
    const std::string project = make_project(p::join(dir_tmp.path(), "project"));
    const std::string beside = p::join(project, "assets/art/crate_albedo.png");
    std::vector<std::uint8_t> png;
    JAGE_CHECK(p::read_file(beside, png) && p::create_directories(p::join(project, "assets/art/scene.fbm")) && p::write_file(p::join(project, "assets/art/scene.fbm/crate_albedo.png"), png) && p::remove_file(beside));
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    std::string error;
    const bool collected = listed_collect(project, items, warnings, error);
    if (!collected) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(collected);
    const auto texture = std::find_if(items.begin(), items.end(), [](const b::PackItem& i) { return i.key == "asset:art/scene.fbm/crate_albedo.png"; });
    JAGE_CHECK(texture != items.end());
    if (texture == items.end()) return;
    JAGE_CHECK(texture->type == "texture" && std::ranges::any_of(texture->files, [](const std::string& f) { return f.starts_with("cache/derived/"); }));
}

// packs.json: every shipped item in exactly one pack, no pack over the limit, regions, frozen layouts, the default layout.
// The packed mask of a texture set ships; the maps it is made from stay at home (manual 10, "Texture sets").
JAGE_TEST(packs, the_maps_a_texture_set_alone_reads_do_not_ship) {
    const jage::test::TempDir dir_tmp("build-textureset", false);
    const std::string project = make_project(p::join(dir_tmp.path(), "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/Resources")));
    for (const char* name : {"chest_BaseColor.png", "chest_Roughness.png", "chest_Metallic.png"}) JAGE_CHECK(p::write_file(p::join(project, std::string("assets/art/") + name), noise_png(5, 16)));
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/chest.textureset.json"), R"({"format": "jage-textureset", "version": 1, "name": "chest", "tool": "", "maps": [
        {"file": "chest_BaseColor.png", "map": "color"}, {"file": "chest_Roughness.png", "map": "roughness"}, {"file": "chest_Metallic.png", "map": "metallic"}]})"));
    jage::renderer::MaterialAsset chest;
    chest.name = "chest";
    chest.textures = {{"_BaseMap", "art/chest_BaseColor.png"}, {"_MetallicGlossMap", "art/chest.textureset.json"}};
    JAGE_CHECK(p::write_text(p::join(project, "assets/Resources/chest.material.json"), j::write(chest.to_json())));
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(listed_collect(project, items, warnings, error));
    const auto ships = [&](std::string_view key) { return std::ranges::any_of(items, [&](const b::PackItem& i) { return i.key == key; }); };
    JAGE_CHECK(ships("asset:art/chest.textureset.json") && ships("asset:art/chest_BaseColor.png"));
    JAGE_CHECK(!ships("asset:art/chest_Roughness.png") && !ships("asset:art/chest_Metallic.png"));
    // a map that a material reads itself ships
    jage::renderer::MaterialAsset worn;
    worn.name = "worn";
    worn.textures = {{"_BaseMap", "art/chest_Roughness.png"}};
    JAGE_CHECK(p::write_text(p::join(project, "assets/Resources/worn.material.json"), j::write(worn.to_json())));
    items.clear();
    JAGE_CHECK(listed_collect(project, items, warnings, error) && ships("asset:art/chest_Roughness.png") && !ships("asset:art/chest_Metallic.png"));
}

JAGE_TEST(packs, validation_names_every_broken_rule) {
    const jage::test::TempDir dir_tmp_16("build-packs", false);
    const std::string& dir = dir_tmp_16.path();
    const std::string project = make_project(p::join(dir, "project"));
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings, issues;
    std::string error;
    JAGE_CHECK(listed_collect(project, items, warnings, error));
    const auto item = [&](std::string_view key) { return std::find_if(items.begin(), items.end(), [&](const b::PackItem& i) { return i.key == key; }); };
    JAGE_CHECK(item("asset:art/scene.fbx") != items.end() && item("asset:ui/a.png") != items.end() && item("document:main") != items.end());
    if (item("asset:art/scene.fbx") == items.end() || item("asset:ui/a.png") == items.end() || item("asset:ui/b.png") == items.end()) return;  // a failed collect ends here
    // the scene names the model and the material, the material names a.png: all three are in the region "main", b.png is not
    JAGE_CHECK(item("asset:ui/a.png")->regions == std::vector<std::string>{"main"} && item("asset:ui/b.png")->regions.empty());
    JAGE_CHECK(item("asset:art/scene.fbx")->files.size() >= 2);  // the intermediate and its LOD chain, never the FBX
    b::PacksDocument def;
    JAGE_CHECK(b::load_packs(project, items, def, issues) && !def.from_file && def.packs.size() == 3);
    JAGE_CHECK(b::assign_packs(def, items, "macos").issues.empty());
    b::PacksDocument doc;
    JAGE_CHECK(b::parse_packs(parse(R"({"format": "jage-packs", "version": 1, "platforms": {"android": {"limit": "16KiB", "frozen_layout": "abc"}},
        "packs": [{"name": "base", "include": [{"type": ["scene"]}]},
                  {"name": "level", "include": [{"region": "main"}], "encrypted": true, "mod_visible": true, "max_size": "2GiB"},
                  {"name": "ui", "include": [{"folder": "ui"}]}]})"), doc, issues));
    const b::Assignment a = b::assign_packs(doc, items, "macos");
    const auto has = [&](std::string_view text) { return std::any_of(a.issues.begin(), a.issues.end(), [&](const std::string& i) { return i.find(text) != std::string::npos; }); };
    JAGE_CHECK(has("asset:ui/a.png is in more than one pack on macos: level, ui"));
    JAGE_CHECK(has("asset:art/scene.fbx") == false && has("encrypted and mod-visible") && has("max_size 2147483648 is over the macos limit"));
    JAGE_CHECK(has("file:assets.manifest.json is in no pack on macos"));
    const b::Assignment sw = b::assign_packs(doc, items, "android");
    JAGE_CHECK(std::any_of(sw.issues.begin(), sw.issues.end(), [](const std::string& i) { return i.find("alone is over the android pack limit") != std::string::npos; }));
    JAGE_CHECK(std::any_of(sw.issues.begin(), sw.issues.end(), [](const std::string& i) { return i.find("layout is frozen at abc") != std::string::npos; }));
    JAGE_CHECK(!b::parse_packs(parse(R"({"packs": [{"name": "Bad Name", "include": [{"colour": "red"}]}]})"), doc, issues));
    (void)p::remove_directory(dir);
}

// Android and iOS packs align to 4 KiB, the stores patch per file; desktop keeps Steam's 1 MiB chunk; packs.json may set either.
JAGE_TEST(packs, android_and_ios_packs_align_to_4_kib_and_desktop_packs_to_steams_1_mib) {
    const b::PacksDocument def;
    for (const char* mobile : {"android", "ios"}) JAGE_CHECK(def.platform(mobile).chunk == 4096 && def.platform(mobile).align_from == b::kMiB);
    for (const char* desktop : {"macos", "windows", "linux"}) JAGE_CHECK(def.platform(desktop).chunk == b::kMiB);
    b::PacksDocument doc;
    std::vector<std::string> issues;
    JAGE_CHECK(b::parse_packs(parse(R"({"format": "jage-packs", "version": 1, "platforms": {"android": {"limit": "512MiB"}, "ios": {"chunk": "64KiB"}, "macos": {"limit": "2GiB"}},
        "packs": [{"name": "base", "include": [{"all": true}]}]})"), doc, issues) && issues.empty());
    JAGE_CHECK(doc.platform("android").chunk == 4096 && doc.platform("android").limit == 512 * b::kMiB && doc.platform("ios").chunk == 64 * 1024 && doc.platform("macos").chunk == b::kMiB);
    // a few small packages, one straddling a boundary and one of three chunks and a bit, as an Android build packs them
    std::vector<std::vector<std::uint8_t>> plain;
    for (const std::size_t n : {std::size_t{120}, std::size_t{900}, std::size_t{3000}, std::size_t{2500}, std::size_t{3 * 4096 + 17}}) {
        plain.emplace_back(n);
        for (std::size_t i = 0; i < n; ++i) plain.back()[i] = static_cast<std::uint8_t>(i * 31 + n);
    }
    std::vector<b::PackageInput> inputs;
    std::uint64_t content = 0;
    for (const auto& bytes : plain) {
        inputs.push_back(b::PackageInput{jage::core::sha256(std::span<const std::uint8_t>(bytes)), bytes});
        content += bytes.size();
    }
    for (const char* name : {"android", "ios", "macos"}) {
        const std::uint64_t chunk = def.platform(name).chunk;
        std::vector<b::PackEntry> entries;
        const std::uint64_t align_from = def.platform(name).align_from;
        const std::vector<std::uint8_t> bytes = b::write_pack(inputs, chunk, nullptr, entries, align_from);
        b::Pack pack;
        std::string error;
        JAGE_CHECK(pack.open_bytes(bytes, error) && pack.chunk() == chunk && pack.table_offset() % chunk == 0 && pack.entries().size() == inputs.size());
        for (const b::PackEntry& e : pack.entries()) {
            if (e.stored >= (align_from == 0 ? chunk : align_from)) JAGE_CHECK(e.offset % chunk == 0);
            else if (align_from == 0) JAGE_CHECK(e.offset / chunk == (e.offset + e.stored - 1) / chunk);
        }
        const std::uint64_t padding = pack.table_offset() - content;
        std::printf("    %s: chunk %llu, pack %zu bytes for %llu of content, padding %llu\n", name, static_cast<unsigned long long>(chunk), bytes.size(), static_cast<unsigned long long>(content), static_cast<unsigned long long>(padding));
        JAGE_CHECK(padding < chunk * (entries.size() + 1));
        if (chunk == 4096) JAGE_CHECK(bytes.size() < 8 * 4096);
        else JAGE_CHECK(bytes.size() > b::kMiB);
    }
}

// A voice pack of many small clips: on mobile each lies against the one before, a package of a MiB or more owns its pages, and every one reads back.
JAGE_TEST(packs, a_mobile_pack_of_many_small_packages_stores_them_back_to_back_and_reads_every_one) {
    const b::PlatformPacking mobile = b::PacksDocument{}.platform("android");
    std::vector<std::vector<std::uint8_t>> plain;
    std::uint64_t small = 0;
    for (std::size_t i = 0; i < 1000; ++i) {
        const std::size_t n = 5000 + (i * 7919) % 15001;
        plain.emplace_back(n);
        for (std::size_t k = 0; k < n; ++k) plain.back()[k] = static_cast<std::uint8_t>(k * 131 + i * 17 + (k >> 8));
        small += n;
    }
    plain.emplace_back(b::kMiB + 123);
    for (std::size_t k = 0; k < plain.back().size(); ++k) plain.back()[k] = static_cast<std::uint8_t>(k * 29 + 3);
    std::vector<b::PackageInput> inputs;
    for (const auto& bytes : plain) inputs.push_back(b::PackageInput{jage::core::sha256(std::span<const std::uint8_t>(bytes)), bytes});
    std::vector<b::PackEntry> entries;
    const std::vector<std::uint8_t> bytes = b::write_pack(inputs, mobile.chunk, nullptr, entries, mobile.align_from);
    b::Pack pack;
    std::string error;
    JAGE_CHECK(pack.open_bytes(bytes, error) && pack.entries().size() == inputs.size());
    // before the rule every one of the 1000 packages was rounded up to the page: about 2 KiB each, 2 MiB in all
    const std::uint64_t padding = pack.table_offset() - small - plain.back().size();
    std::printf("    mobile: %zu packages, %llu bytes of content, padding %llu\n", entries.size(), static_cast<unsigned long long>(small + plain.back().size()), static_cast<unsigned long long>(padding));
    JAGE_CHECK(padding < mobile.chunk * (inputs.size() / 100 + 1));
    for (const b::PackEntry& e : pack.entries()) {
        if (e.stored >= b::kMiB) JAGE_CHECK(e.offset % mobile.chunk == 0);
    }
    for (const auto& original : plain) {
        const b::PackEntry* e = pack.find(jage::core::sha256(std::span<const std::uint8_t>(original)));
        std::vector<std::uint8_t> read;
        JAGE_CHECK(e != nullptr && pack.read(*e, nullptr, read, error) && read == original);
    }
}

// Pack splitting counts deduplicated bytes (within a part and across parts) so duplicate content never triggers an early split.
JAGE_TEST(packs, a_pack_split_counts_deduplicated_bytes_at_the_budget_boundary) {
    const jage::test::TempDir dir_tmp("build-pack-dedup-split", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/dup")));
    const auto payload = [](char ch) {
        std::string s = "{\"blob\":\"";
        s.append(57344 - 11, ch);
        s += "\"}";
        return s;
    };
    const std::string a = payload('a'), b_data = payload('b'), c = payload('c'), d = payload('d');
    JAGE_CHECK(a.size() == 57344 && b_data.size() == 57344 && c.size() == 57344 && d.size() == 57344);
    JAGE_CHECK(p::write_text(p::join(project, "assets/dup/a1.json"), a) && p::write_text(p::join(project, "assets/dup/a2.json"), a) &&
               p::write_text(p::join(project, "assets/dup/a3.json"), a) && p::write_text(p::join(project, "assets/dup/b1.json"), b_data));
    const auto write_packs_json = [&](std::uint64_t max_bytes) {
        JAGE_CHECK(p::write_text(p::join(project, "packs.json"),
            R"({"format": "jage-packs", "version": 1, "platforms": {")" + b::host_platform() + R"(": {"chunk": 4096}}, "packs": [)"
            R"({"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]}, )"
            R"({"name": "ui", "include": [{"folder": "ui"}]}, )"
            R"({"name": "art", "include": [{"folder": "art"}]}, )"
            R"({"name": "dup", "include": [{"folder": "dup"}], "max_size": )" + std::to_string(max_bytes) + R"(}]})"));
    };
    const auto dup_parts = [](const b::BuildResult& r) {
        std::vector<b::PackReport> out;
        for (const b::PackReport& pk : r.packs) if (pk.name == "dup") out.push_back(pk);
        return out;
    };
    // 2 unique 56 KiB packages (114688 B) + 2*64 table entries + 2*32 chunk hashes + 64 footer = 114944 B exact.
    constexpr std::uint64_t kExactTwo = 114944;
    write_packs_json(kExactTwo);
    const std::string out_fit = p::join(dir, "out-fit");
    const b::BuildResult r_fit = build(project, runtime, out_fit);
    const auto fit_parts = dup_parts(r_fit);
    std::printf("    exact boundary (%llu B): %zu dup parts, first=%llu B (%llu pkgs)\n", static_cast<unsigned long long>(kExactTwo), fit_parts.size(),
                fit_parts.empty() ? 0ull : static_cast<unsigned long long>(fit_parts[0].size), fit_parts.empty() ? 0ull : static_cast<unsigned long long>(fit_parts[0].packages));
    JAGE_CHECK(fit_parts.size() == 1 && fit_parts[0].size == kExactTwo && fit_parts[0].packages == 2);

    // One byte below the deduplicated size splits cleanly into 2 parts of 1 unique package each.
    write_packs_json(kExactTwo - 1);
    const b::BuildResult r_tight = build(project, runtime, p::join(dir, "out-tight"));
    const auto tight_parts = dup_parts(r_tight);
    std::printf("    boundary - 1 (%llu B): %zu dup parts\n", static_cast<unsigned long long>(kExactTwo - 1), tight_parts.size());
    JAGE_CHECK(tight_parts.size() == 2 && tight_parts[0].packages == 1 && tight_parts[1].packages == 1 && tight_parts[0].size <= kExactTwo - 1 && tight_parts[1].size <= kExactTwo - 1);

    // Cross-part duplicate: c1 forces part 2, d1 duplicates a1 (already in part 1), e1 fits beside c1 in part 2 (2 parts, not 3).
    write_packs_json(kExactTwo);
    JAGE_CHECK(p::write_text(p::join(project, "assets/dup/c1.json"), c) && p::write_text(p::join(project, "assets/dup/d1.json"), a) &&
               p::write_text(p::join(project, "assets/dup/e1.json"), d));
    const std::string out_cross = p::join(dir, "out-cross");
    const b::BuildResult r_cross = build(project, runtime, out_cross);
    const auto cross_parts = dup_parts(r_cross);
    std::printf("    cross-part dup: %zu dup parts (sizes %llu, %llu; pkgs %llu, %llu)\n", cross_parts.size(),
                cross_parts.size() > 0 ? static_cast<unsigned long long>(cross_parts[0].size) : 0ull,
                cross_parts.size() > 1 ? static_cast<unsigned long long>(cross_parts[1].size) : 0ull,
                cross_parts.size() > 0 ? static_cast<unsigned long long>(cross_parts[0].packages) : 0ull,
                cross_parts.size() > 1 ? static_cast<unsigned long long>(cross_parts[1].packages) : 0ull);
    JAGE_CHECK(cross_parts.size() == 2 && cross_parts[0].size == kExactTwo && cross_parts[1].size == kExactTwo &&
               cross_parts[0].packages == 2 && cross_parts[1].packages == 2);

    // Verify build integrity, read every file back through Content, and check incremental rebuild matches byte for byte.
    std::string error;
    b::VerifyReport vr;
    JAGE_CHECK(b::verify_build(out_cross, b::SigningKey::development().public_hex(), vr, error) && vr.mismatches.empty());
    b::Content content;
    JAGE_CHECK(content.open(out_cross, b::SigningKey::development().public_hex(), error));
    for (const auto& [rel, expect] : std::vector<std::pair<std::string, const std::string*>>{
             {"assets/dup/a1.json", &a}, {"assets/dup/a2.json", &a}, {"assets/dup/a3.json", &a},
             {"assets/dup/b1.json", &b_data}, {"assets/dup/c1.json", &c}, {"assets/dup/d1.json", &a}, {"assets/dup/e1.json", &d}}) {
        std::vector<std::uint8_t> got;
        JAGE_CHECK(content.read(rel, got, error) && std::string_view(reinterpret_cast<const char*>(got.data()), got.size()) == *expect);
    }
    std::string manifest_clean, manifest_inc;
    JAGE_CHECK(p::read_text(p::join(layout(out_cross), "manifest.json"), manifest_clean));
    const b::BuildResult r_inc = build(project, runtime, out_cross);
    JAGE_CHECK(r_inc.build_id == r_cross.build_id && r_inc.files_written == 0);
    for (const b::PackReport& pk : r_inc.packs) JAGE_CHECK(pk.reused);
    JAGE_CHECK(p::read_text(p::join(layout(out_cross), "manifest.json"), manifest_inc) && manifest_inc == manifest_clean);
    (void)p::remove_directory(dir);
}

// A platform's align packs on that boundary under the patcher's chunk, and a packs.json of platforms alone keeps the default packs.
JAGE_TEST(packs, an_align_under_the_chunk_packs_tightly_and_platforms_alone_keep_the_default_packs) {
    b::PacksDocument doc;
    std::vector<std::string> issues;
    JAGE_CHECK(b::parse_packs(parse(R"({"format": "jage-packs", "version": 1, "platforms": {"windows": {"align": "4KiB"}, "linux": {"align": 1}, "macos": {"align": "1MiB"}}})"), doc, issues) && issues.empty());
    JAGE_CHECK(!doc.own_packs && doc.platform("windows").chunk == b::kMiB && doc.platform("windows").align == 4096 && doc.platform("linux").align == 1 && doc.platform("macos").align == 0);
    // a mobile platform keeps its rule under an align: only a package of a MiB or more owns its pages
    JAGE_CHECK(b::parse_packs(parse(R"({"platforms": {"android": {"align": "4KiB"}, "ios": {"align": 1}}})"), doc, issues) && doc.platform("android").align == 0 && doc.platform("android").align_from == b::kMobileAlignFrom && doc.platform("ios").align_from == b::kMobileAlignFrom);
    JAGE_CHECK(!b::parse_packs(parse(R"({"platforms": {"windows": {"chunk": 4096, "align": "64KiB"}}})"), doc, issues) && issues.back().find("align is at most the chunk") != std::string::npos);
    JAGE_CHECK(!b::parse_packs(parse(R"({"packs": []})"), doc, issues) && issues.back().find("packs is empty") != std::string::npos);
    const jage::test::TempDir dir_tmp("build-align", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project"), R"({"format": "jage-packs", "version": 1, "platforms": {")" + b::host_platform() + R"(": {"align": "4KiB"}}})");
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    std::string error;
    issues.clear();
    JAGE_CHECK(listed_collect(project, items, warnings, error));
    JAGE_CHECK(b::load_packs(project, items, doc, issues) && doc.from_file && !doc.own_packs && doc.packs.size() == 3 && doc.platform(b::host_platform()).align == 4096);
    JAGE_CHECK(b::assign_packs(doc, items, b::host_platform()).issues.empty());
    // built: the manifest and the packs keep the 1 MiB chunk, every package of a page or more lies on a page
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    (void)build(project, runtime, p::join(dir, "v1"));
    std::string manifest;
    JAGE_CHECK(p::read_text(p::join(layout(p::join(dir, "v1")), "manifest.json"), manifest) && parse(manifest).find("chunk") != nullptr && parse(manifest).find("chunk")->as_int() == static_cast<std::int64_t>(b::kMiB));
    std::size_t on_pages = 0;
    for (const char* name : {"base", "ui", "art"}) {
        b::Pack built;
        JAGE_CHECK(built.open(p::join(layout(p::join(dir, "v1")), std::string("packs/") + name + ".jagepack"), error) && built.chunk() == b::kMiB);
        for (const b::PackEntry& e : built.entries()) {
            if (e.stored < 4096) continue;
            JAGE_CHECK(e.offset % 4096 == 0);
            if (e.offset != 0) ++on_pages;
        }
    }
    JAGE_CHECK(on_pages > 0);
    // a new texture before b.png moves it: the patch names it with its own bytes, where the fixed grid counts a chunk
    JAGE_CHECK(p::write_file(p::join(project, "assets/ui/a2.png"), noise_png(7, 160)));
    (void)build(project, runtime, p::join(dir, "v2"));
    b::ChunkIndex base_index, next_index;
    JAGE_CHECK(b::index_build(p::join(dir, "v2"), 0, next_index, error) && b::index_build(p::join(dir, "v1"), next_index.chunk, base_index, error));
    b::Store grid = b::Store::steam();
    grid.any_offset = false;
    b::PatchReport any, fixed;
    JAGE_CHECK(b::estimate_patch(base_index, next_index, p::join(dir, "v2"), b::Store::steam(), any, error) && b::estimate_patch(base_index, next_index, p::join(dir, "v2"), grid, fixed, error));
    std::uint64_t moved = 0, moved_on_grid = 0;
    for (const b::PackageShift& s : any.shifted) moved += s.download;
    for (const b::PackageShift& s : fixed.shifted) moved_on_grid += s.download;
    JAGE_CHECK(any.notes.empty() && std::any_of(any.shifted.begin(), any.shifted.end(), [](const b::PackageShift& s) { return s.path == "assets/ui/b.png"; }));
    JAGE_CHECK(moved != 0 && moved <= any.download && moved < moved_on_grid);
    (void)p::remove_directory(dir);

    std::vector<std::vector<std::uint8_t>> plain;
    std::uint64_t content = 0;
    for (const std::size_t n : {std::size_t{300}, std::size_t{5000}, std::size_t{70000}, std::size_t{2 * b::kMiB + 17}, std::size_t{900}, std::size_t{600000}}) {
        plain.emplace_back(n);
        for (std::size_t i = 0; i < n; ++i) plain.back()[i] = static_cast<std::uint8_t>(i * 37 + n + (i >> 9));
        content += n;
    }
    std::vector<b::PackageInput> inputs;
    for (const auto& bytes : plain) inputs.push_back(b::PackageInput{jage::core::sha256(std::span<const std::uint8_t>(bytes)), bytes});
    for (const std::uint64_t align : {std::uint64_t{0}, std::uint64_t{4096}, std::uint64_t{1}}) {
        std::vector<b::PackEntry> entries, again;
        const std::vector<std::uint8_t> bytes = b::write_pack(inputs, b::kMiB, nullptr, entries, 0, align);
        JAGE_CHECK(bytes == b::write_pack(inputs, b::kMiB, nullptr, again, 0, align));
        b::Pack pack;
        JAGE_CHECK(pack.open_bytes(bytes, error) && pack.chunk() == b::kMiB && pack.table_offset() % b::kMiB == 0 && pack.entries().size() == inputs.size());
        const std::uint64_t padding = pack.table_offset() - content;
        std::printf("    align %llu: pack %zu bytes for %llu of content, padding %llu\n", static_cast<unsigned long long>(align), bytes.size(), static_cast<unsigned long long>(content), static_cast<unsigned long long>(padding));
        std::vector<b::PackEntry> by_offset(pack.entries().begin(), pack.entries().end());
        std::sort(by_offset.begin(), by_offset.end(), [](const b::PackEntry& x, const b::PackEntry& y) { return x.offset < y.offset; });
        for (std::size_t i = 0; i < by_offset.size(); ++i) {
            if (align == 4096 && by_offset[i].stored >= 4096) JAGE_CHECK(by_offset[i].offset % 4096 == 0);
            if (align == 1) JAGE_CHECK(by_offset[i].offset == (i == 0 ? 0 : by_offset[i - 1].offset + by_offset[i - 1].stored));
        }
        if (align == 0) JAGE_CHECK(padding > 2 * b::kMiB);
        else JAGE_CHECK(padding < b::kMiB);
        for (const auto& original : plain) {
            const b::PackEntry* e = pack.find(jage::core::sha256(std::span<const std::uint8_t>(original)));
            std::vector<std::uint8_t> read;
            JAGE_CHECK(e != nullptr && pack.read(*e, nullptr, read, error) && read == original);
        }
    }
    // packages that fill no chunk: the table follows on the next page, so a small pack stays small
    std::vector<b::PackEntry> entries;
    const std::vector<std::uint8_t> small = b::write_pack(std::span<const b::PackageInput>(inputs.data(), 2), b::kMiB, nullptr, entries, 0, 4096);
    b::Pack pack;
    JAGE_CHECK(pack.open_bytes(small, error) && pack.table_offset() == 3 * 4096 && small.size() < 4 * 4096);
}

// Two builds that differ in one texture, one chunk document and one model, by the byte-level 1 MiB chunk diff: as packed today and on 4 KiB.
JAGE_TEST(gate, a_tight_pack_patches_as_its_changed_packages_once_a_chunk_is_found_at_any_offset) {
    const jage::test::TempDir dir_tmp("build-any-offset", false);
    const std::string& dir = dir_tmp.path();
    const auto blob = [](std::uint32_t seed, std::size_t n) {
        std::vector<std::uint8_t> out(n);
        std::uint32_t x = seed * 2654435761u + 1;
        for (std::uint8_t& v : out) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; v = static_cast<std::uint8_t>(x >> 3); }
        return out;
    };
    // in path order: 40 chunk documents, 6 models, 6 textures; the second build changes chunk 17, model 2 and texture 3
    const auto packages = [&](bool second) {
        std::vector<std::vector<std::uint8_t>> out;
        for (std::uint32_t i = 0; i < 40; ++i) out.push_back(second && i == 17 ? blob(1000 + i, 30000 + (i * 7919) % 170000 + 3000) : blob(100 + i, 30000 + (i * 7919) % 170000));
        for (std::uint32_t i = 0; i < 6; ++i) out.push_back(second && i == 2 ? blob(2000 + i, 200000 + i * 260000 - 10000) : blob(200 + i, 200000 + i * 260000));
        for (std::uint32_t i = 0; i < 6; ++i) out.push_back(blob(second && i == 3 ? 3000 + i : 300 + i, b::kMiB + 300000 + i * 250000));
        return out;
    };
    const std::vector<std::vector<std::uint8_t>> v1 = packages(false), v2 = packages(true);
    const std::uint64_t changed = v2[17].size() + v2[42].size() + v2[49].size();
    std::string error;
    std::uint64_t padding[2] = {0, 0};
    for (int tight = 0; tight < 2; ++tight) {
        const std::string root = p::join(dir, tight != 0 ? "tight" : "today");
        std::uint64_t table = 0;
        for (const auto* version : {&v1, &v2}) {
            std::vector<b::PackageInput> inputs;
            for (const auto& bytes : *version) inputs.push_back(b::PackageInput{jage::core::sha256(std::span<const std::uint8_t>(bytes)), bytes});
            std::vector<b::PackEntry> entries;
            const std::vector<std::uint8_t> bytes = b::write_pack(inputs, b::kMiB, nullptr, entries, 0, tight != 0 ? 4096 : 0);
            b::Pack pack;
            JAGE_CHECK(pack.open_bytes(bytes, error));
            std::uint64_t stored = 0;
            for (const b::PackEntry& e : pack.entries()) stored += e.stored;
            padding[tight] = pack.table_offset() - stored;
            table = pack.size() - pack.table_offset();
            const std::string folder = p::join(root, version == &v1 ? "v1/packs" : "v2/packs");
            JAGE_CHECK(p::create_directories(folder) && p::write_file(p::join(folder, "world.jagepack"), bytes));
        }
        b::ChunkIndex base, next;
        JAGE_CHECK(b::index_build(p::join(root, "v2"), 0, next, error) && b::index_build(p::join(root, "v1"), next.chunk, base, error) && next.chunk == b::kMiB);
        b::Store grid = b::Store::steam();
        grid.any_offset = false;
        b::PatchReport any, fixed, plain;
        JAGE_CHECK(b::estimate_patch(base, next, p::join(root, "v2"), b::Store::steam(), any, error) && b::estimate_patch(base, next, p::join(root, "v2"), grid, fixed, error));
        std::printf("    %s: padding %llu, changed packages %llu, table %llu, download %llu at any offset, %llu on the grid\n", tight != 0 ? "align 4 KiB" : "today", static_cast<unsigned long long>(padding[tight]),
                    static_cast<unsigned long long>(changed), static_cast<unsigned long long>(table), static_cast<unsigned long long>(any.download), static_cast<unsigned long long>(fixed.download));
        // each changed package with the chunks at its two ends, the table's chunks and the pack's last one
        JAGE_CHECK(any.notes.empty() && any.download <= fixed.download && any.download <= changed + 3 * 2 * b::kMiB + table + 2 * b::kMiB);
        if (tight != 0) JAGE_CHECK(fixed.download > 2 * any.download);
        // a base index of an older engine, and a new build given as its index: the fixed grid, with the reason
        b::ChunkIndex old_base, read_back;
        JAGE_CHECK(b::index_from_json(b::index_json(base), read_back, error) && read_back.files.size() == 1 && read_back.files[0].weak == base.files[0].weak && !base.files[0].weak.empty());
        old_base = base;
        old_base.files[0].weak.clear();
        JAGE_CHECK(b::estimate_patch(old_base, next, p::join(root, "v2"), b::Store::steam(), plain, error) && plain.download == fixed.download && plain.notes.size() == 1 && plain.notes[0].find("no rolling sums") != std::string::npos);
        JAGE_CHECK(b::estimate_patch(base, next, {}, b::Store::steam(), plain, error) && plain.download == fixed.download && plain.notes.size() == 1 && plain.notes[0].find("chunk index") != std::string::npos);
    }
    JAGE_CHECK(padding[1] < b::kMiB + 52 * 4096 && padding[0] > 4 * padding[1]);
    b::ChunkIndex refused;
    JAGE_CHECK(!b::index_from_json(parse(R"({"format":"jage-chunks","chunk":1048576,"files":[{"path":"a","size":1,"hash":")" + jage::core::sha256(std::string_view("a")).hex() + R"(","chunks":[")" + jage::core::sha256(std::string_view("a")).hex() + R"("],"weak":["zz"]}]})"), refused, error) && error.find("rolling sum") != std::string::npos);
    (void)p::remove_directory(dir);
}

// The CI gate: a budget miss fails and names the files that shifted.
JAGE_TEST(gate, a_missed_budget_names_the_shifting_files) {
    auto file = [](std::string path, std::string cls, std::uint64_t chunks, std::uint32_t seed) {
        b::ChunkedFile f;
        f.path = std::move(path);
        f.cls = std::move(cls);
        f.size = chunks * b::kMiB;
        for (std::uint64_t i = 0; i < chunks; ++i) f.chunks.push_back(jage::core::sha256(std::to_string(seed) + ":" + std::to_string(i)));
        f.hash = jage::core::sha256(std::to_string(seed));
        return f;
    };
    b::ChunkIndex base, next;
    base.chunk = next.chunk = b::kMiB;
    base.files = {file("packs/world.jagepack", "content", 300, 1), file("jage-player", "runtime", 60, 2)};
    next.files = {file("packs/world.jagepack", "content", 300, 3), file("jage-player", "runtime", 60, 2)};
    b::PatchReport r;
    std::string error;
    JAGE_CHECK(b::estimate_patch(base, next, {}, b::Store::steam(), r, error));
    JAGE_CHECK(!r.within_budget && r.download == 300 * b::kMiB);
    JAGE_CHECK(r.text().find("over budget; the files that shifted:\n  packs/world.jagepack 300.00 MiB") != std::string::npos);
    // an engine runtime update alone is held to 50 MB
    next.files = {file("packs/world.jagepack", "content", 300, 1), file("jage-player", "runtime", 60, 4)};
    JAGE_CHECK(b::estimate_patch(base, next, {}, b::Store::steam(), r, error));
    JAGE_CHECK(!r.within_budget && std::any_of(r.budgets.begin(), r.budgets.end(), [](const b::Budget& x) { return x.name == "runtime" && x.applies && x.measured > x.limit; }));
    JAGE_CHECK(r.text().find("jage-player 60.00 MiB") != std::string::npos);
    // a platform's store holds any patch to its own limit, without Steam's budgets per class
    next.files = {file("packs/world.jagepack", "content", 1400, 5), file("jage-player", "runtime", 60, 2)};
    b::Store platform;
    JAGE_CHECK(b::parse_store("2147483648", platform) && !platform.steam_rules && platform.patch_limit == 2 * b::kGiB && !b::parse_store("0", platform) && !b::parse_store("2GiB", platform));
    JAGE_CHECK(b::estimate_patch(base, next, {}, platform, r, error) && r.within_budget);
    JAGE_CHECK(b::estimate_patch(base, next, {}, b::Store::limited(b::kGiB), r, error) && !r.within_budget);
    // a port names its store's limit in its platform data
    p::add_platform_data(jage::core::json::Value(jage::core::json::Object{{"patch_limits", jage::core::json::Value(jage::core::json::Object{{"test-port", jage::core::json::Value(std::int64_t{3} << 30)}})}}));
    JAGE_CHECK(b::parse_store("test-port", platform) && platform.patch_limit == 3 * b::kGiB && !platform.steam_rules && !b::parse_store("unknown-port", platform));
}

// The SteamPipe scripts: preview unless asked, one depot script per platform build, symbols excluded.
JAGE_TEST(steam, app_and_depot_scripts) {
    b::SteamAppBuild a;
    a.app_id = "480";
    a.description = "My Game 0.1.0 macos 0123456789ab";
    a.branch = "staging";
    a.build_output = "/srv/out";
    a.depots = {{"windows", "482", "/b/windows"}, {"macos", "481", "/b/macos"}};
    const auto files = b::steam_scripts(a);
    JAGE_CHECK(files.size() == 3 && files[0].first == "app_build_480.vdf" && files[1].first == "depot_build_481.vdf");
    JAGE_CHECK(files[0].second.find("\"Preview\" \"1\"") != std::string::npos && files[0].second.find("\"SetLive\" \"staging\"") != std::string::npos);
    JAGE_CHECK(files[0].second.find("\"481\" \"depot_build_481.vdf\"") != std::string::npos && files[2].second.find("\"ContentRoot\" \"/b/windows\"") != std::string::npos);
    JAGE_CHECK(files[1].second.find("\"FileExclusion\" \"*.pdb\"") != std::string::npos && files[1].second.find("\"Recursive\" \"1\"") != std::string::npos);
    JAGE_CHECK(files[1].second.find("\"FileExclusion\" \".jage-build*\"") != std::string::npos);
    a.preview = false;
    JAGE_CHECK(b::steam_scripts(a)[0].second.find("\"Preview\" \"0\"") != std::string::npos);
}

namespace {

// A stand-in runtime with a shader library and a font, which the start leaves to their reads and the background check.
std::string make_checked_runtime(const std::string& root) {
    (void)make_runtime(root);
    JAGE_CHECK(p::create_directories(p::join(root, "fonts")) && p::create_directories(p::join(root, "shaders")));
    JAGE_CHECK(p::write_file(p::join(root, "fonts/big.ttf"), std::vector<std::uint8_t>(b::kMiB + 7, 0x33)) && p::write_text(p::join(root, "shaders/a.slang"), "// a\n"));
    return root;
}

// A server build with game code, the checked runtime and three packs whose textures span several chunks each.
std::string make_checked_build(const std::string& dir) {
    const std::string project = make_project(p::join(dir, "project"), R"({"format": "jage-packs", "version": 1, "packs": [
        {"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]}, {"name": "ui", "include": [{"folder": "ui"}]}, {"name": "art", "include": [{"folder": "art"}]}]})");
    JAGE_CHECK(p::write_file(p::join(project, "assets/ui/a.png"), noise_png(1, 256)) && p::write_file(p::join(project, "assets/ui/b.png"), noise_png(2, 256)));
    JAGE_CHECK(p::write_file(p::join(dir, "Game.dll"), std::vector<std::uint8_t>(300 * 1024, 9)));
    const std::string out = p::join(dir, "out");
    (void)build(project, make_checked_runtime(p::join(dir, "runtime")), out, {p::join(dir, "Game.dll")}, true);
    return out;
}

// The manifest's file sizes outside the packs whose path passes `pick`.
std::uint64_t listed_bytes(const std::string& out, bool (*pick)(const std::string& path, const std::string& cls)) {
    std::string text;
    j::Value m;
    j::ParseError e;
    std::uint64_t total = 0;
    if (!p::read_text(p::join(layout(out), "manifest.json"), text) || !j::parse(text, m, e) || m.find("files") == nullptr) return 0;
    for (const j::Value& f : m.find("files")->as_array())
        if (f.find("class")->as_string() != "content" && pick(f.find("path")->as_string(), f.find("class")->as_string())) total += static_cast<std::uint64_t>(f.find("size")->as_int());
    return total;
}

void flip(const std::string& file, std::uint64_t at) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(file, bytes) && at < bytes.size());
    if (at >= bytes.size()) return;
    bytes[static_cast<std::size_t>(at)] ^= 0x01;
    JAGE_CHECK(p::write_file(file, bytes));
}

// The same pack in version 1: its entries alone in the table, the footer's version and table hash to match.
std::vector<std::uint8_t> as_version_1(const std::vector<std::uint8_t>& v2) {
    const auto u = [&](std::size_t at, int bytes) { std::uint64_t v = 0; for (int i = bytes - 1; i >= 0; --i) v = v << 8 | v2[at + static_cast<std::size_t>(i)]; return v; };
    const std::size_t footer = v2.size() - 64, count = static_cast<std::size_t>(u(footer + 12, 4)), table = static_cast<std::size_t>(u(footer + 16, 8));
    std::vector<std::uint8_t> v1(v2.begin(), v2.begin() + static_cast<std::ptrdiff_t>(table + count * 64));
    const jage::core::Sha256 hash = jage::core::sha256(std::span<const std::uint8_t>(v1.data() + table, count * 64));
    v1.insert(v1.end(), v2.begin() + static_cast<std::ptrdiff_t>(footer), v2.end());
    v1[v1.size() - 64 + 8] = 1;
    std::copy(hash.bytes.begin(), hash.bytes.end(), v1.end() - 32);
    return v1;
}

}  // namespace

// Acceptance: before the device only the manifest, the code and the tables; the background check reaches the rest; changed code ends the start.
JAGE_TEST(trust, a_start_hashes_the_manifest_and_the_code_and_refuses_a_changed_one) {
    const jage::test::TempDir dir_tmp_17("build-trust-steps", false);
    const std::string& dir = dir_tmp_17.path();
    const std::string out = make_checked_build(dir);
    const std::string state = p::join(dir, "state"), root = layout(out);
    std::string error;
    std::vector<std::uint8_t> manifest;
    JAGE_CHECK(p::read_file(p::join(root, "manifest.json"), manifest));
    const std::uint64_t code = listed_bytes(out, [](const std::string& path, const std::string& cls) { return cls == "code" || path.starts_with("csharp/") || path.starts_with("dotnet/"); });
    {
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(out, b::trusted_manifest_key(), state, setup, error) && setup.project == p::join(root, "content"));
        JAGE_CHECK(setup.assemblies.empty() && setup.modules.empty() && setup.game_library.empty() && setup.runtime_assembly.empty());
        b::VerifyCounters v = c.counters();
        JAGE_CHECK(v.manifest_bytes == manifest.size() && v.code_bytes == 0 && v.packs == 3 && v.packs_open == 0 && v.table_bytes == 0 && v.file_bytes == 0);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(c.read("project.json", bytes, error));
        v = c.counters();
        JAGE_CHECK(v.packs_open == 1 && v.packages == 1 && v.pack_bytes > 0 && v.pack_bytes <= b::kVerifyChunk);
        const bool finished = c.finish_game(setup, error);
        if (!finished) std::printf("finish_game: %s\n", error.c_str());
        JAGE_CHECK(finished && !setup.assemblies.empty() && !setup.runtime_assembly.empty());
        // what the device waits for: the manifest, the code and the packs' tables; one package of the packs, no font, shader or player byte
        v = c.counters();
        std::printf("before the device: manifest %llu, code %llu, tables %llu, packages %llu (%llu bytes of %llu), files %llu bytes\n", static_cast<unsigned long long>(v.manifest_bytes),
                    static_cast<unsigned long long>(v.code_bytes), static_cast<unsigned long long>(v.table_bytes), static_cast<unsigned long long>(v.packages),
                    static_cast<unsigned long long>(v.pack_bytes), static_cast<unsigned long long>(v.pack_region_bytes), static_cast<unsigned long long>(v.file_bytes));
        JAGE_CHECK(code > 300 * 1024 && v.code_bytes == code && v.packs_open == 3 && v.table_bytes > 0 && v.file_bytes == 0 && v.background_bytes == 0);
        JAGE_CHECK(v.packages == 1 && v.chunks > 8 && v.pack_bytes * 8 < v.pack_region_bytes);
        // the background check: every chunk and every file outside the code, the font and the stand-in player among them
        JAGE_CHECK(c.verify_rest(0, error));
        v = c.counters();
        JAGE_CHECK(v.background_done && v.background_chunks == v.chunks && v.background_bytes >= v.pack_region_bytes + b::kMiB + 3 * b::kMiB);
        JAGE_CHECK(v.background_files >= 4);  // fonts/big.ttf, shaders/a.slang, jage-player, THIRD_PARTY_NOTICES.txt
    }
    {
        // the entry's own read of the manifest is the start's: no second read, and changed bytes are refused as a changed file is
        b::ManifestText read;
        b::read_manifest_text(p::join(root, "manifest.json"), read);
        JAGE_CHECK(read.there && read.parsed && read.head.find("identity") != nullptr && read.bytes == manifest);
        const std::uint64_t reads = b::manifest_texts_read();
        b::Content c;
        b::GameSetup setup;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(c.begin_game(out, b::trusted_manifest_key(), state, setup, error, &read) && c.read("project.json", bytes, error) && !read.there && b::manifest_texts_read() == reads);
        b::read_manifest_text(p::join(root, "manifest.json"), read);
        read.bytes[read.bytes.size() / 2] ^= 1;
        b::Content changed;
        JAGE_CHECK(!changed.begin_game(out, b::trusted_manifest_key(), state, setup, error, &read) && error.find("does not verify against the trusted key") != std::string::npos);
    }
    // a code file changed after the build: the signature still holds, so the first step opens, and the second names the file and no code
    flip(p::join(root, "csharp/Game.dll"), 1000);
    {
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(out, b::trusted_manifest_key(), state, setup, error));
        JAGE_CHECK(!c.finish_game(setup, error) && error.find("csharp/Game.dll does not match the manifest") != std::string::npos);
        JAGE_CHECK(setup.assemblies.empty() && setup.game_library.empty() && setup.runtime_assembly.empty());
        b::Content whole;
        JAGE_CHECK(!whole.open_game(out, b::trusted_manifest_key(), state, setup, error) && error.find("csharp/Game.dll does not match the manifest") != std::string::npos);
    }
    b::VerifyReport r;
    JAGE_CHECK(b::verify_build(out, b::trusted_manifest_key(), r, error) && r.mismatches == std::vector<std::string>{"csharp/Game.dll does not match the manifest"});
    (void)p::remove_directory(dir);
}

// Acceptance: a read hashes the package's own bytes and no chunk, whatever its form; a changed byte fails it with the chunk named.
JAGE_TEST(mount, a_read_hashes_its_packages_own_bytes_and_no_chunk) {
    const auto noise = [](std::size_t n, std::uint32_t seed) {
        std::vector<std::uint8_t> v(n);
        for (std::size_t i = 0; i < n; ++i) { seed = seed * 1664525u + 1013904223u; v[i] = static_cast<std::uint8_t>(seed >> 24); }
        return v;
    };
    constexpr std::size_t kPackages = 1000, kBytes = 4096;
    b::PackKey key{};
    key[3] = 7;
    struct Form { const char* name; b::Compression compression; bool encrypted; };
    for (const Form form : {Form{"stored", b::Compression::None, false}, Form{"deflated", b::Compression::Deflate, false}, Form{"encrypted", b::Compression::None, true}}) {
        std::vector<std::vector<std::uint8_t>> plain;
        for (std::size_t i = 0; i < kPackages; ++i) {
            plain.push_back(noise(kBytes, static_cast<std::uint32_t>(i + 1)));
            if (form.compression == b::Compression::Deflate) std::fill(plain.back().begin() + kBytes / 2, plain.back().end(), std::uint8_t{7});
        }
        std::vector<b::PackageInput> inputs;
        for (const auto& p : plain) inputs.push_back({jage::core::sha256(p), p, form.compression, nullptr});
        std::vector<b::PackEntry> entries;
        std::vector<std::uint8_t> bytes = b::write_pack(inputs, 4096, form.encrypted ? &key : nullptr, entries);
        std::string error;
        b::Pack pack;
        JAGE_CHECK(pack.open_bytes(bytes, error) && pack.chunk_count() > 16);
        const auto read = [&](std::size_t i, std::vector<std::uint8_t>& out) {
            const b::PackEntry* e = pack.find(inputs[i].hash);
            return e != nullptr && pack.read(*e, form.encrypted ? &key : nullptr, out, error);
        };
        std::vector<std::uint8_t> back;
        std::size_t good = 0, marked = 0;
        for (std::size_t i = 0; i < kPackages; ++i) good += read(i, back) && back == plain[i] ? 1u : 0u;
        for (std::size_t c = 0; c < pack.chunk_count(); ++c) marked += pack.chunk_verified(c) ? 1u : 0u;
        std::printf("    %s: %zu of %zu read, %llu package bytes hashed of %zu, %zu of %zu chunks hashed\n", form.name, good, kPackages, static_cast<unsigned long long>(pack.package_hash_bytes()),
                    kPackages * kBytes, marked, pack.chunk_count());
        JAGE_CHECK(good == kPackages && pack.package_hash_bytes() == kPackages * kBytes && marked == 0);
        // the counters: each package once, every read's bytes
        const std::uint64_t packages = pack.read_packages(), stored = pack.read_bytes();
        JAGE_CHECK(read(5, back) && packages == kPackages && pack.read_packages() == packages && pack.read_bytes() == stored && pack.package_hash_bytes() == (kPackages + 1) * kBytes);
        // the background check hashes every chunk once
        std::uint64_t hashed = 0, region = 0;
        for (std::size_t c = 0; c < pack.chunk_count(); ++c) { JAGE_CHECK(pack.verify_chunk(c, hashed, error)); region += hashed; }
        JAGE_CHECK(region == pack.table_offset() && pack.verify_chunk(0, hashed, error) && hashed == 0);
        // a byte changed after all of that: the read refuses it and names its chunk, the packages beside it read on
        const b::PackEntry* victim = pack.find(inputs[500].hash);
        JAGE_CHECK(victim != nullptr);
        if (victim == nullptr) return;
        const std::uint64_t at = victim->offset + victim->stored / 2;
        bytes[static_cast<std::size_t>(at)] ^= 1;
        back = {1, 2, 3};
        JAGE_CHECK(!read(500, back) && back.size() == 3 && error.starts_with("chunk " + std::to_string(at / b::kVerifyChunk) + " at byte ") && error.ends_with("does not match the pack's table"));
        JAGE_CHECK(read(499, back) && back == plain[499]);
    }
}

// Acceptance: a built game's reads hash the packages' bytes, every read, and count each package once.
JAGE_TEST(mount, a_built_game_hashes_a_package_at_every_read_and_counts_it_once) {
    const jage::test::TempDir dir_tmp_18("build-mount-first-read", false);
    const std::string& dir = dir_tmp_18.path();
    const std::string out = make_checked_build(dir);
    std::uint64_t stored = 0;
    (void)package_at(out, "packs/ui.jagepack", noise_png(1, 256), &stored);
    std::string error;
    b::Content c;
    b::GameSetup setup;
    JAGE_CHECK(c.begin_game(out, b::trusted_manifest_key(), p::join(dir, "state"), setup, error) && c.finish_game(setup, error));
    c.mount(setup.project);
    const b::VerifyCounters before = c.counters();
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(setup.project, "assets/ui/a.png"), bytes) && bytes == noise_png(1, 256));
    const b::VerifyCounters first = c.counters();
    JAGE_CHECK(p::read_file(p::join(setup.project, "assets/ui/a.png"), bytes) && bytes == noise_png(1, 256));
    const b::VerifyCounters second = c.counters();
    JAGE_CHECK(first.packages == before.packages + 1 && first.pack_bytes == before.pack_bytes + stored && first.package_hash_bytes == before.package_hash_bytes + stored);
    JAGE_CHECK(second.packages == first.packages && second.pack_bytes == first.pack_bytes && second.package_hash_bytes == first.package_hash_bytes + stored);
}

// Acceptance: a read of a changed package fails naming pack, chunk and file; the background check finds an unread chunk and font.
JAGE_TEST(mount, a_changed_chunk_fails_its_read_and_the_background_check_finds_what_no_read_reached) {
    const jage::test::TempDir dir_tmp_19("build-mount-chunks", false);
    const std::string& dir = dir_tmp_19.path();
    const std::string out = make_checked_build(dir);
    const std::string state = p::join(dir, "state"), root = layout(out), ui = p::join(root, "packs/ui.jagepack");
    std::uint64_t a_stored = 0, b_stored = 0;
    const std::uint64_t a_at = package_at(out, "packs/ui.jagepack", noise_png(1, 256), &a_stored), b_at = package_at(out, "packs/ui.jagepack", noise_png(2, 256), &b_stored);
    const std::uint64_t victim = b_at + b_stored / 2, chunk = victim / b::kVerifyChunk;
    JAGE_CHECK(chunk > (a_at + a_stored - 1) / b::kVerifyChunk || chunk < a_at / b::kVerifyChunk);  // a chunk a.png does not share
    const std::string expected = "packs/ui.jagepack does not match the manifest: chunk " + std::to_string(chunk) + " at byte " + std::to_string(chunk * b::kVerifyChunk) + " ";
    flip(ui, victim);
    std::string error;
    {
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(out, b::trusted_manifest_key(), state, setup, error) && c.finish_game(setup, error));
        std::string failed;
        c.set_failure_handler([&failed](const std::string& what) { failed = what; });
        c.mount(setup.project);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(setup.project, "assets/ui/a.png"), bytes) && bytes == noise_png(1, 256) && failed.empty());
        c.start_background_check();
        c.wait_background_check();
        JAGE_CHECK(failed.starts_with(expected) && !c.counters().background_done);
        // the read of the changed package fails at its chunk and names the file it was for
        JAGE_CHECK(!c.read("assets/ui/b.png", bytes, error) && error.starts_with(expected) && error.find("read for assets/ui/b.png") != std::string::npos);
    }
    flip(ui, victim);
    flip(p::join(root, "fonts/big.ttf"), 5);
    {
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(out, b::trusted_manifest_key(), state, setup, error) && c.finish_game(setup, error));
        JAGE_CHECK(!c.verify_rest(0, error) && error == "fonts/big.ttf does not match the manifest");
        std::string failed;
        c.set_failure_handler([&failed](const std::string& what) { failed = what; });
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(!p::read_file(p::join(root, "fonts/big.ttf"), bytes) && failed == p::join(root, "fonts/big.ttf") + " does not match the manifest");
    }
    b::VerifyReport r;
    JAGE_CHECK(b::verify_build(out, b::trusted_manifest_key(), r, error) && r.mismatches == std::vector<std::string>{"fonts/big.ttf does not match the manifest"});
    (void)p::remove_directory(dir);
}

namespace {
struct AnimationWarnings {
    std::mutex lock;
    std::vector<std::string> lines;
};
// one animator of a one-state graph playing `clip`, ticked a few frames in the bound project; the animation warnings it raised
std::vector<std::string> bind_clip_animator(const std::string& project_root, std::uint64_t clip) {
    namespace an = jage::animation;
    an::reset_system();
    an::bind_project(project_root);
    an::Graph g;
    g.name = "wave";
    an::Layer l;
    l.name = "Base Layer";
    an::Machine m;
    m.name = l.name;
    m.path = l.name;
    char id[17];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(clip));
    g.motions.push_back(an::Motion{"Wave", id, an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    an::State st;
    st.name = "Wave";
    st.path = "Base Layer.Wave";
    st.motion = 0;
    l.states.push_back(st);
    m.states.push_back(0);
    m.default_state = 0;
    l.machines.push_back(m);
    g.layers.push_back(l);
    an::register_graph(0x3093, g);
    AnimationWarnings cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity < jage::core::Severity::Warning || d.subsystem != "animation") return;
        AnimationWarnings& c = *static_cast<AnimationWarnings*>(u);
        const std::lock_guard<std::mutex> hold(c.lock);
        c.lines.emplace_back(d.message);
    }, &cap);
    {
        jage::ecs::World w;
        const jage::ecs::Entity e = w.create<an::Animator, jage::scene::Transform, jage::scene::LocalToWorld>();
        w.get<an::Animator>(e)->graph.id = 0x3093;
        for (int k = 0; k < 3; ++k) an::tick_world(w, 1.0 / 60.0);
    }
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    an::reset_system();
    for (const std::string& line : cap.lines) std::printf("    animation: %s\n", line.c_str());
    return std::move(cap.lines);
}
}  // namespace

// Acceptance: a built game binds a clip document's clip from the derived blob the build packed and compresses nothing on first use.
JAGE_TEST(mount, a_built_clip_document_binds_without_compressing) {
    const jage::test::TempDir dir_tmp("build-mount-clip-document", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/anim")));
    const std::string_view wave = R"({"format": "jage-clip", "version": 1, "name": "Wave", "duration": 1, "sample_rate": 30,
        "bones": [{"bone": "root", "t": [[[0, 0, 0, 0], [0.5, 1, 0, 0], [1, 0, 0, 0]], [[0, 0, 0, 0]], [[0, 0, 0, 0]]]}]})";
    // a copy of the same bytes shares the derivation the first document makes
    JAGE_CHECK(p::write_text(p::join(project, "assets/anim/wave.clip.json"), wave) && p::write_text(p::join(project, "assets/anim/wave_copy.clip.json"), wave));
    const std::uint64_t at_build = jage::animation::clip_compressions();
    const std::string out = p::join(dir, "out");
    JAGE_CHECK(!build(project, make_runtime(p::join(dir, "runtime")), out).files.empty());
    std::printf("    the build compressed %llu clip(s)\n", static_cast<unsigned long long>(jage::animation::clip_compressions() - at_build));
    JAGE_CHECK(jage::animation::clip_compressions() > at_build);
    jage::assets::Manifest manifest;
    JAGE_CHECK(manifest.load(p::join(project, "assets.manifest.json")));
    const jage::assets::ManifestEntry* entry = manifest.find_path("anim/wave.clip.json");
    JAGE_CHECK(entry != nullptr);
    if (entry == nullptr) return;
    const jage::assets::ManifestEntry* copy = manifest.find_path("anim/wave_copy.clip.json");
    JAGE_CHECK(copy != nullptr);
    if (copy == nullptr) return;
    const std::uint64_t clip = entry->id.value, clip_copy = copy->id.value;
    std::string error;
    {
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        const std::string root = p::join(layout(out), "content");
        c.mount(root);
        const std::uint64_t before = jage::animation::clip_compressions();
        const bool bound = bind_clip_animator(root, clip).empty() && bind_clip_animator(root, clip_copy).empty();
        std::printf("    the built game's binds compressed %llu clip(s)\n", static_cast<unsigned long long>(jage::animation::clip_compressions() - before));
        JAGE_CHECK(bound && jage::animation::clip_compressions() == before);
    }
    // the same bind in the source project with no derived blob compresses the clip: the counter sees the bind's load
    JAGE_CHECK(p::remove_directory(p::join(project, "cache/derived")));
    const std::uint64_t before = jage::animation::clip_compressions();
    JAGE_CHECK(bind_clip_animator(project, clip).empty() && jage::animation::clip_compressions() == before + 1);
    (void)p::remove_directory(dir);
}

// A folder's model.settings.json ships with each animated model below it: the built game's skeleton fits the shipped mesh and its clips are the packed ones.
JAGE_TEST(mount, a_built_model_under_a_folder_unit_keeps_its_skeleton_and_its_clips) {
    namespace a = jage::assets;
    namespace an = jage::animation;
    const jage::test::TempDir dir_tmp("build-mount-folder-unit", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project"), R"({"format": "jage-packs", "version": 1, "packs": [
        {"name": "base", "include": [{"type": ["project", "scene", "prefab"]}, {"folder": "ui"}, {"folder": "art"}]},
        {"name": "one", "include": [{"folder": "props/one"}]}, {"name": "two", "include": [{"folder": "props/two"}]}]})");
    for (const char* folder : {"one", "two"}) {
        const std::string to = p::join(p::join(project, "assets/props"), folder);
        JAGE_CHECK(p::create_directories(to));
        for (const char* f : {"scene.gltf", "scene.bin"}) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(p::join(JAGE_BUILD_FIXTURES, f), bytes) && p::write_file(p::join(to, f), bytes));
        }
    }
    JAGE_CHECK(p::write_text(p::join(project, "assets/props/model.settings.json"), R"({"unit": "cm"})"));
    const std::string out = p::join(dir, "out");
    JAGE_CHECK(!build(project, make_runtime(p::join(dir, "runtime")), out).files.empty());
    std::string error;
    b::Content c;
    JAGE_CHECK(c.open(out, key_of(out), error));
    const std::string root = p::join(layout(out), "content");
    c.mount(root);
    a::Database db(root);
    JAGE_CHECK(db.open());
    for (const std::string model : {"props/one/scene.gltf", "props/two/scene.gltf"}) {
        const auto rec = db.find_path(model);
        std::vector<std::uint8_t> bytes;
        a::Model mesh, rig;
        JAGE_CHECK(rec != nullptr && p::read_file(p::join(rec->intermediate_dir, "model.bin"), bytes) && a::deserialize_model(bytes, mesh));
        JAGE_CHECK(an::project_model_of(root, model, rig, error));
        JAGE_CHECK(mesh.nodes.size() > 2 && rig.nodes.size() == mesh.nodes.size() && !mesh.skins.empty() && rig.skins.size() == mesh.skins.size());
        if (rig.nodes.size() != mesh.nodes.size() || mesh.nodes.size() < 3 || rig.skins.size() != mesh.skins.size() || mesh.skins.empty()) continue;
        std::printf("    %s: bone at %.4f in the mesh, %.4f in the skeleton\n", model.c_str(), static_cast<double>(mesh.nodes[2].translation.y), static_cast<double>(rig.nodes[2].translation.y));
        JAGE_CHECK(std::fabs(mesh.nodes[2].translation.y - 0.01f) < 1e-6f && rig.nodes[2].translation.y == mesh.nodes[2].translation.y);
        JAGE_CHECK(rig.skins[0].inverse_bind.size() == mesh.skins[0].inverse_bind.size() && std::memcmp(rig.skins[0].inverse_bind.data(), mesh.skins[0].inverse_bind.data(), mesh.skins[0].inverse_bind.size() * sizeof(a::Mat4)) == 0);
        const std::uint64_t before = an::clip_compressions();
        std::vector<std::string> clip_files;
        JAGE_CHECK(an::derive_model_clips(root, model, clip_files, error) && !clip_files.empty() && an::clip_compressions() == before);
        for (const std::string& f : clip_files) JAGE_CHECK(p::exists(f));
    }
}

// Acceptance: a start hashes no build.loose file; a loose file is hashed at its read, and a changed one fails that read, not the start.
JAGE_TEST(mount, a_loose_file_is_hashed_at_its_read_and_a_changed_one_fails_that_read) {
    const jage::test::TempDir dir_tmp("build-mount-loose", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "Voice/de")) && p::write_text(p::join(project, "Voice/de/hallo.txt"), "hallo") && p::write_text(p::join(project, "Voice/bye.txt"), "bye"));
    JAGE_CHECK(p::write_text(p::join(project, "NOTICES.txt"), "notices"));
    jage::scene::Project settings;
    std::string error;
    JAGE_CHECK(settings.open(project, error));
    settings.settings().set("build", parse(R"({"loose": ["Voice", "NOTICES.txt"]})"));
    JAGE_CHECK(settings.save(error));
    JAGE_CHECK(p::write_file(p::join(dir, "Game.dll"), std::vector<std::uint8_t>(64 * 1024, 9)));
    const std::string out = p::join(dir, "out"), state = p::join(dir, "state");
    (void)build(project, make_runtime(p::join(dir, "runtime")), out, {p::join(dir, "Game.dll")}, true);
    const std::string root = layout(out);
    {
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(out, b::trusted_manifest_key(), state, setup, error) && c.finish_game(setup, error));
        const b::VerifyCounters started = c.counters();
        std::string text;
        std::vector<p::FileInfo> voice;
        JAGE_CHECK(p::read_text(p::join(root, "Voice/de/hallo.txt"), text) && text == "hallo" && p::read_text(p::join(root, "NOTICES.txt"), text) && text == "notices");
        JAGE_CHECK(p::list_directory(p::join(root, "Voice"), voice) && voice.size() == 2 && voice[0].name == "bye.txt" && voice[1].name == "de" && voice[1].directory);
        const b::VerifyCounters read = c.counters();
        std::printf("    started: code %llu bytes, files %llu; after two loose reads: files %llu (%llu bytes)\n", static_cast<unsigned long long>(started.code_bytes),
                    static_cast<unsigned long long>(started.files), static_cast<unsigned long long>(read.files), static_cast<unsigned long long>(read.file_bytes));
        JAGE_CHECK(started.files == 0 && read.files == 2 && read.file_bytes == 12);
    }
    // changed after the build: the start passes, the read fails and names the file
    flip(p::join(root, "Voice/bye.txt"), 0);
    {
        b::Content c;
        b::GameSetup setup;
        const bool started = c.begin_game(out, b::trusted_manifest_key(), state, setup, error) && c.finish_game(setup, error);
        if (!started) std::printf("    start refused: %s\n", error.c_str());
        JAGE_CHECK(started);
        std::string failed, text;
        c.set_failure_handler([&failed](const std::string& what) { failed = what; });
        JAGE_CHECK(!p::read_text(p::join(root, "Voice/bye.txt"), text) && failed == p::join(root, "Voice/bye.txt") + " does not match the manifest");
    }
    (void)p::remove_directory(dir);
}

// Acceptance: a client ships each clip once, in the form its load type plays: an Ogg streaming or compressed in memory as itself, played
// from its own bytes; an Ogg decompressed on load (the default) as its ADPCM blob alone, held in memory, where SetData's steps work.
JAGE_TEST(packs, keep_in_memory_ships_a_long_loop_in_the_memory_format) {
    const jage::test::TempDir dir("build-kept-clip", false);
    const auto project = make_project(dir.child("project"));
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 16000;
    pcm.channels = 1;
    pcm.samples.resize(16000 * 11, 0.125f);
    JAGE_CHECK(p::write_file(p::join(project, "assets/loop.wav"), jage::assets::encode_wav(pcm)));
    list_sources(project);
    std::string text;
    j::Value listed;
    j::ParseError pe;
    const auto manifest = p::join(project, "assets.manifest.json");
    JAGE_CHECK(p::read_text(manifest, text) && j::parse(text, listed, pe));
    for (auto& entry : listed.find("entries")->as_array())
        if (entry.find("path")->as_string() == "loop.wav") entry.set("settings", parse(R"({"keep_in_memory":true})"));
    JAGE_CHECK(p::write_text(manifest, j::write(listed) + "\n"));
    const auto out = dir.child("out");
    JAGE_CHECK(build(project, make_runtime(dir.child("runtime")), out).clips_derived == 1);
    std::string error;
    b::Content content;
    JAGE_CHECK(content.open(out, key_of(out), error));
    const auto root = p::join(layout(out), "content");
    content.mount(root);
    const auto before = jage::audio::clips_derived_at_load();
    auto clip = jage::audio::load_clip_file(p::join(root, "assets/loop.wav"), {}, error);
    JAGE_CHECK(clip != nullptr && jage::audio::clip_state(*clip) == jage::audio::ClipState::Ready &&
               jage::audio::clip_info(*clip).format == jage::audio::ClipFormat::Adpcm && jage::audio::clip_info(*clip).frames == pcm.frames());
    JAGE_CHECK(jage::audio::clips_derived_at_load() == before);
}

JAGE_TEST(packs, a_clip_ships_once_in_the_form_its_load_type_plays) {
    const jage::test::TempDir dir_tmp("build-clip-once", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project"));
    std::vector<std::uint8_t> ogg;
    JAGE_CHECK(p::read_file(p::join(JAGE_BUILD_FIXTURES, "../audio/tone.ogg"), ogg) && p::create_directories(p::join(project, "assets/sounds")));
    for (const char* f : {"stream.ogg", "memory.ogg", "adpcm.ogg"}) JAGE_CHECK(p::write_file(p::join(project, "assets/sounds/" + std::string(f)), ogg));
    list_sources(project);
    std::string text;
    j::Value listed;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), text) && j::parse(text, listed, pe));
    for (j::Value& e : listed.find("entries")->as_array()) {
        const std::string& path = e.find("path")->as_string();
        if (path == "sounds/stream.ogg") e.set("settings", parse(R"({"load_type": "streaming"})"));
        if (path == "sounds/memory.ogg") e.set("settings", parse(R"({"load_type": "compressed_in_memory"})"));
    }
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), j::write(listed) + "\n"));
    const std::string out = p::join(dir, "out");
    JAGE_CHECK(build(project, make_runtime(p::join(dir, "runtime")), out).clips_derived == 1);
    // the clip table: the two Oggs as their sources, the default one by its blob's key
    j::Value table, m;
    JAGE_CHECK(p::read_text(p::join(project, jage::audio::kClipTablePath), text) && j::parse(text, table, pe));
    std::vector<std::string> sources;
    for (const j::Value& f : table.find("sources")->as_array()) sources.push_back(f.as_string());
    const j::Value* clips = table.find("clips");
    JAGE_CHECK((sources == std::vector<std::string>{"assets/sounds/memory.ogg", "assets/sounds/stream.ogg"}) && clips->as_object().size() == 1 && clips->find("assets/sounds/adpcm.ogg") != nullptr);
    const auto* playback = table.find("playback");
    JAGE_CHECK(table.find("version") && table.find("version")->as_int() == 3);
    for (const char* name : {"assets/sounds/memory.ogg", "assets/sounds/stream.ogg", "assets/sounds/adpcm.ogg"}) {
        const auto* h = playback ? playback->find(name) : nullptr;
        JAGE_CHECK(h && h->find("frames") && h->find("frames")->as_int() > 0 && h->find("channels") && h->find("channels")->as_int() == 2 &&
                   h->find("sample_rate") && h->find("sample_rate")->as_int() == 44100);
    }
    const std::string key = clips->find("assets/sounds/adpcm.ogg")->as_string(), blob = "cache/derived/" + key.substr(0, 2) + "/" + key;
    // the content table names each clip's bytes once
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text) && j::parse(text, m, pe));
    std::set<std::string> content;
    for (const j::Value& f : m.find("content")->as_array()) content.insert(f.find("path")->as_string());
    std::printf("    stream.ogg %s, memory.ogg %s, adpcm.ogg %s and its blob %s\n", content.contains("assets/sounds/stream.ogg") ? "shipped" : "missing", content.contains("assets/sounds/memory.ogg") ? "shipped" : "missing",
                content.contains("assets/sounds/adpcm.ogg") ? "shipped" : "left out", content.contains(blob) ? "shipped" : "missing");
    JAGE_CHECK(content.contains("assets/sounds/stream.ogg") && content.contains("assets/sounds/memory.ogg") && content.contains(blob) && !content.contains("assets/sounds/adpcm.ogg"));
    // the built game: the two Oggs stream from their bytes, the default one is made from its blob in memory; nothing derived at the load
    const std::string root = p::join(layout(out), "content");
    std::string error;
    b::Content c;
    JAGE_CHECK(c.open(out, key_of(out), error));
    c.mount(root);
    const std::uint64_t before = jage::audio::clips_derived_at_load();
    jage::audio::set_project_folder(root);
    jage::audio::prepare_clip_loads();
    jage::audio::set_project_folder("");
    const auto prepared = c.counters();
    for (const char* f : {"stream.ogg", "memory.ogg"}) {
        jage::audio::ClipRef played = jage::audio::load_clip_file(p::join(root, "assets/sounds/" + std::string(f)), jage::audio::ClipPolicy{}, error);
        JAGE_CHECK(played != nullptr && jage::audio::clip_state(*played) == jage::audio::ClipState::Ready && jage::audio::clip_info(*played).format == jage::audio::ClipFormat::VorbisStream);
    }
    jage::audio::ClipRef adpcm = jage::audio::load_clip_file(p::join(root, "assets/sounds/adpcm.ogg"), jage::audio::ClipPolicy{}, error);
    JAGE_CHECK(adpcm != nullptr);
    if (adpcm == nullptr) return;
    JAGE_CHECK(jage::audio::clip_state(*adpcm) == jage::audio::ClipState::Ready && jage::audio::clip_info(*adpcm).format == jage::audio::ClipFormat::Adpcm && !jage::audio::clip_info(*adpcm).streamed());
    JAGE_CHECK(jage::audio::clips_derived_at_load() == before);
    const auto loaded = c.counters();
    std::printf("    first clip loads hashed %llu package bytes\n", static_cast<unsigned long long>(loaded.package_hash_bytes - prepared.package_hash_bytes));
    JAGE_CHECK(loaded.package_hash_bytes == prepared.package_hash_bytes);
    JAGE_CHECK(jage::audio::load_clip_file(p::join(root, "assets/sounds/stream.ogg"), jage::audio::ClipPolicy{}, error) != nullptr);
    JAGE_CHECK(c.counters().package_hash_bytes == loaded.package_hash_bytes + ogg.size());
    jage::audio::ClipPolicy resident;
    resident.keep_in_memory = true;
    const auto source = p::join(root, "assets/sounds/stream.ogg");
    auto copy = jage::audio::load_clip_file_async(source, resident);
    JAGE_CHECK(copy != nullptr && jage::audio::wait_clip(copy, error) && !jage::audio::clip_info(*copy).streamed());
    auto original = jage::audio::load_clip_file_async(source, {});
    JAGE_CHECK(original != nullptr && jage::audio::wait_clip(original, error) && jage::audio::clip_info(*original).streamed());
    // SetData's steps (abi audio clip_data): the samples out, one changed, a float clip made of them that reads it back
    jage::assets::AudioClip pcm, back;
    JAGE_CHECK(jage::audio::clip_samples(*adpcm, pcm, error) && pcm.samples.size() > 100);
    pcm.samples[100] = 0.5f;
    jage::audio::ClipRef written = jage::audio::make_clip(pcm, jage::audio::ClipFormat::Float32, "adpcm.ogg", error);
    JAGE_CHECK(written != nullptr && jage::audio::clip_samples(*written, back, error) && back.samples[100] == 0.5f);
}

// Acceptance: a line of a built game plays although its clip is in the pack only as the derived form, with the words and the mouth of the shipped table.
JAGE_TEST(packs, a_spoken_line_plays_from_a_pack_without_its_source) {
    const jage::test::TempDir dir_tmp("build-voice-line", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/voice/en")) && p::write_file(p::join(project, "assets/voice/en/greet.wav"), tone_wav(0.5)));
    list_sources(project);
    const auto source = std::make_shared<jage::text::LocalizationSource>();
    (void)source->add_language("en");
    (void)source->define("greet");
    source->table("en")->entry("greet").value = "Ahoy";
    source->table("en")->entry("greet").voice = {"voice/en/greet.wav", {}};
    std::string error;
    JAGE_CHECK(source->save(p::join(project, "localization"), error));
    const std::string out = p::join(dir, "out");
    JAGE_CHECK(build(project, make_runtime(p::join(dir, "runtime")), out).clips_derived == 1);
    const std::string root = p::join(layout(out), "content");
    b::Content c;
    JAGE_CHECK(c.open(out, key_of(out), error));
    c.mount(root);
    JAGE_CHECK(!p::exists(p::join(root, "assets/voice/en/greet.wav")) && p::exists(p::join(root, jage::audio::speech_table_path("en"))));

    jage::audio::Engine& engine = jage::audio::engine();
    if (engine.running()) engine.stop();
    jage::audio::EngineDesc offline;
    offline.device = "offline";
    JAGE_CHECK(engine.start(offline, error));
    jage::audio::VoiceOver& voices = engine.voice_over();
    const std::uint64_t before = jage::audio::clips_derived_at_load();
    const auto say = [&](const char* clip) {
        jage::text::LocalizationManager words;
        source->table("en")->entry("greet").voice.clip = clip;
        words.add_source(source);
        jage::audio::SpokenLine line;
        JAGE_CHECK(words.set_language("en") && jage::audio::spoken_line(words, "greet", line));
        jage::audio::LineOptions how;
        how.project = root;
        (void)voices.say(line, how);
        for (const jage::test::HangDeadline start; !voices.lines().empty() && !voices.lines()[0].started && start.open();) { engine.frame(0.01); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
        const std::vector<jage::audio::LineState> lines = voices.lines();
        JAGE_CHECK(lines.size() == 1 && lines[0].started && !lines[0].silent && lines[0].length > 0.45 && lines[0].length < 0.55);
        const jage::assets::SpeechTrack* track = lines.empty() ? nullptr : voices.track(lines[0].line);
        JAGE_CHECK(track != nullptr && track->cues.size() == 1 && track->cues[0].text == "Ahoy" && track->visemes.size() > 1);
        voices.stop_all();
    };
    say("voice/en/greet.wav");
    std::string text;
    j::Value listed;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), text) && j::parse(text, listed, pe));
    for (const j::Value& e : listed.find("entries")->as_array()) if (e.find("path")->as_string() == "voice/en/greet.wav") say(e.find("id")->as_string().c_str());
    JAGE_CHECK(jage::audio::clips_derived_at_load() == before);
    engine.reset();
    engine.stop();
}

// Acceptance: a truncated, an extended and a swapped pack and a changed table end the start before the device, and jage verify names each.
JAGE_TEST(trust, a_truncated_extended_or_swapped_pack_and_a_changed_table_are_refused_at_the_start) {
    const jage::test::TempDir dir_tmp_20("build-trust-packs", false);
    const std::string& dir = dir_tmp_20.path();
    const std::string out = make_checked_build(dir);
    const std::string state = p::join(dir, "state"), art = p::join(layout(out), "packs/art.jagepack");
    std::vector<std::uint8_t> good, other;
    JAGE_CHECK(p::read_file(art, good) && p::read_file(p::join(layout(out), "packs/ui.jagepack"), other));
    b::Pack opened;
    std::string error;
    JAGE_CHECK(opened.open(art, error));
    const std::uint64_t table = opened.table_offset();
    const auto damaged = [&](const char* what, std::vector<std::uint8_t> bytes, std::string_view named) {
        JAGE_CHECK(p::write_file(art, bytes));
        b::Content c;
        b::GameSetup setup;
        std::string e;
        JAGE_CHECK(c.begin_game(out, b::trusted_manifest_key(), state, setup, e));
        const bool refused = !c.finish_game(setup, e) && e.find(named) != std::string::npos && setup.assemblies.empty();
        if (!refused) std::printf("%s: %s\n", what, e.c_str());
        JAGE_CHECK(refused);
        b::VerifyReport r;
        JAGE_CHECK(b::verify_build(out, b::trusted_manifest_key(), r, e));
        const bool named_by_verify = std::any_of(r.mismatches.begin(), r.mismatches.end(), [](const std::string& m) { return m.starts_with("packs/art.jagepack"); });
        if (!named_by_verify) std::printf("jage verify of the %s pack named nothing\n", what);
        JAGE_CHECK(named_by_verify);
    };
    std::vector<std::uint8_t> bytes = good;
    bytes.pop_back();
    damaged("truncated", bytes, "art.jagepack: not a JAGE pack");
    bytes = good;
    bytes.resize(static_cast<std::size_t>(table));
    damaged("cut at its table", bytes, "art.jagepack: not a JAGE pack");
    bytes = good;
    bytes.push_back(0);
    damaged("extended", bytes, "art.jagepack: not a JAGE pack");
    damaged("swapped", other, "packs/art.jagepack does not match the manifest");
    bytes = good;
    bytes[static_cast<std::size_t>(table) + 40] ^= 0x01;
    damaged("changed table", bytes, "art.jagepack: the table does not match its hash");
    JAGE_CHECK(p::write_file(art, good));
    b::VerifyReport r;
    JAGE_CHECK(b::verify_build(out, b::trusted_manifest_key(), r, error) && r.mismatches.empty() && r.packs == 3 && r.chunks > 8 && r.files > 5);
    (void)p::remove_directory(dir);
}

// Acceptance: the player refuses a manifest of version 1, whose packs carry no chunk hashes, naming the engine; the tools still read a version 1 pack.
JAGE_TEST(trust, a_version_1_manifest_is_refused_naming_the_engine_and_a_version_1_pack_still_reads) {
    const jage::test::TempDir dir_tmp_21("build-trust-version", false);
    const std::string& dir = dir_tmp_21.path();
    const std::string out = p::join(dir, "out");
    (void)build(make_project(p::join(dir, "project")), make_runtime(p::join(dir, "runtime")), out);
    std::string text, error;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text));
    const std::size_t at = text.find("\"version\": 2");
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) text[at + 11] = '1';
    const b::SigningKey key = b::SigningKey::development();
    JAGE_CHECK(p::write_text(p::join(layout(out), "manifest.json"), text) && p::write_text(p::join(layout(out), "manifest.sig"), key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
    b::Content c;
    JAGE_CHECK(!c.open(out, key.public_hex(), error) && error.find("manifest.json is version 1, whose packs carry no chunk hashes") != std::string::npos &&
               error.find("engine " + std::string(jage::core::version_string()) + " or newer") != std::string::npos);
    b::VerifyReport r;
    JAGE_CHECK(b::verify_build(out, key.public_hex(), r, error) && !r.mismatches.empty() && r.mismatches.front().starts_with("manifest.json is version 1: the player of engine "));
    // a version 1 pack: the entries alone in its table
    const std::vector<std::uint8_t> plain = noise_png(4);
    const std::vector<b::PackageInput> inputs = {{jage::core::sha256(plain), plain, b::Compression::None, nullptr}};
    std::vector<b::PackEntry> entries;
    std::vector<std::uint8_t> v2 = b::write_pack(inputs, 4096, nullptr, entries);
    b::Pack two;
    JAGE_CHECK(two.open_bytes(v2, error) && two.version() == 3 && two.chunk_count() == 1);
    const std::vector<std::uint8_t> v1 = as_version_1(v2);
    b::Pack one;
    std::vector<std::uint8_t> back;
    JAGE_CHECK(one.open_bytes(v1, error) && one.version() == 1 && one.chunk_count() == 0 && one.read(one.entries()[0], nullptr, back, error) && back == plain);
    (void)p::remove_directory(dir);
}

// Acceptance: a version 1 pack the re-signed manifest names by its table hash is still refused, by the player and by jage verify.
JAGE_TEST(trust, a_version_1_pack_under_a_version_2_manifest_is_refused) {
    const jage::test::TempDir dir_tmp_22("build-trust-pack-v1", false);
    const std::string& dir = dir_tmp_22.path();
    const std::string out = make_checked_build(dir);
    const std::string root = layout(out), art = p::join(root, "packs/art.jagepack");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(art, bytes));
    const std::vector<std::uint8_t> v1 = as_version_1(bytes);
    b::Pack one;
    std::string error, text;
    JAGE_CHECK(one.open_bytes(v1, error) && one.version() == 1 && p::write_file(art, v1));
    j::Value m;
    j::ParseError perr;
    const bool read = p::read_text(p::join(root, "manifest.json"), text) && j::parse(text, m, perr) && m.find("packs") != nullptr && m.find("files") != nullptr && m.find("identity") != nullptr;
    JAGE_CHECK(read);
    if (!read) return;
    for (j::Value& pk : m.find("packs")->as_array())
        if (pk.find("file")->as_string() == "packs/art.jagepack") { pk.set("size", j::Value(static_cast<std::uint64_t>(v1.size()))); pk.set("table", j::Value(one.table_hash().hex())); }
    jage::core::Sha256Stream content;
    for (j::Value& f : m.find("files")->as_array()) {
        if (f.find("path")->as_string() == "packs/art.jagepack") { f.set("size", j::Value(static_cast<std::uint64_t>(v1.size()))); f.set("hash", j::Value(jage::core::sha256(v1).hex())); }
        if (f.find("class")->as_string() == "content") content.update(f.find("path")->as_string() + "\t" + f.find("hash")->as_string() + "\n");
    }
    m.find("identity")->set("content", j::Value(content.finish().hex()));
    text = j::write(m) + "\n";
    const b::SigningKey key = b::SigningKey::development();
    JAGE_CHECK(p::write_text(p::join(root, "manifest.json"), text) && p::write_text(p::join(root, "manifest.sig"), key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
    {
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(out, key.public_hex(), p::join(dir, "state"), setup, error));
        JAGE_CHECK(!c.finish_game(setup, error) && error == "packs/art.jagepack is a pack of version 1 without chunk hashes, which this player refuses");
    }
    b::VerifyReport r;
    JAGE_CHECK(b::verify_build(out, key.public_hex(), r, error) && r.mismatches == std::vector<std::string>{"packs/art.jagepack is a pack of version 1 without chunk hashes: the player refuses it"});
    (void)p::remove_directory(dir);
}

// Trust root: player.json cannot name the key; a foreign key and a manifest re-signed with it are refused.
JAGE_TEST(trust, a_foreign_key_and_a_resigned_manifest_are_refused) {
    const jage::test::TempDir dir_tmp_23("build-trust-key", false);
    const std::string& dir = dir_tmp_23.path();
    const std::string out = p::join(dir, "out");
    (void)build(make_project(p::join(dir, "project")), make_runtime(p::join(dir, "runtime")), out);
    const std::string state = p::join(dir, "state");
    b::GameSetup setup;
    std::string error;
    {
        b::Content c;
        JAGE_CHECK(c.open_game(out, b::trusted_manifest_key(), state, setup, error) && setup.project == p::join(layout(out), "content"));
    }
    b::SigningKey foreign;
    foreign.seed.fill(7);
    std::vector<std::uint8_t> manifest;
    JAGE_CHECK(p::read_file(p::join(layout(out), "manifest.json"), manifest));
    JAGE_CHECK(p::write_text(p::join(layout(out), "manifest.sig"), foreign.sign_hex(manifest) + "\n"));
    JAGE_CHECK(p::write_text(p::join(layout(out), "player.json"), "{\"manifest\": \"manifest.json\", \"manifest_key\": \"" + foreign.public_hex() + "\"}\n"));
    b::Content named;
    JAGE_CHECK(!named.open_game(out, b::trusted_manifest_key(), state, setup, error) && error.find("does not trust") != std::string::npos);
    JAGE_CHECK(p::write_text(p::join(layout(out), "player.json"), "{\"manifest\": \"manifest.json\"}\n"));
    b::Content resigned;
    JAGE_CHECK(!resigned.open_game(out, b::trusted_manifest_key(), state, setup, error) && error.find("does not verify") != std::string::npos);
    (void)p::remove_directory(dir);
}

namespace {
// Whether a file below `root` holds `text`; the files' contents are never printed.
bool tree_holds(const std::string& root, std::string_view text) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(root, entries)) return false;
    for (const p::FileInfo& e : entries) {
        const std::string path = p::join(root, e.name);
        if (e.link) continue;
        if (e.directory) { if (tree_holds(path, text)) return true; continue; }
        std::vector<std::uint8_t> bytes;
        if (p::read_file(path, bytes) && std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()).find(text) != std::string_view::npos) return true;
    }
    return false;
}
}  // namespace

// Acceptance (manual 28, "Signing"): jage build takes the seed from env: or an owner-only file: only; a seed or a pack key given as the value, a
// missing variable or file and a file others may read are refused, and the seed shows in no output, no diagnostic and no file the build wrote.
JAGE_TEST(trust, the_signing_key_comes_from_a_variable_or_an_owner_only_file_and_shows_nowhere) {
    namespace pf = package_fixture;
    const jage::test::TempDir dir_tmp("build-signing-source", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = make_runtime(p::join(dir, "runtime"));
    const std::string out = p::join(dir, "out"), home = p::join(dir, "home"), part = "5eedc0de";
    std::string seed;
    for (int i = 0; i < 8; ++i) seed += part;
    b::SigningKey key;
    JAGE_CHECK(b::SigningKey::from_hex(seed, key) && p::create_directories(home));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" +
                                                             jage::build::engine_version_name() + "\", \"manifest_key\": \"" + key.public_hex() + "\"}\n"));
    list_sources(project);
    const std::string host = b::host_platform(), own = p::join(dir, "own.seed"), wide = p::join(dir, "wide.seed");
    const std::string line = seed + "\n";
    JAGE_CHECK(p::create_private(own, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(line.data()), line.size())) && p::write_text(wide, line));
    const std::vector<std::pair<std::string, std::string>> env = {{"JAGE_BATCH", "1"}, {"HOME", home}, {"JAGE_USER_CACHE_DIR", p::join(home, "cache")}, {"JAGE_USER_DATA_DIR", p::join(home, "data")}, {"JAGE_TEST_SIGNING_SEED", seed}};
    const auto run = [&](std::string_view option, std::string_view source) {
        return pf::cli({"build", project, "--platform", host, "--out", out, "--runtime", runtime, option, source, "--json"}, env);
    };
    const auto refused = [&](std::string_view option, std::string_view source, std::string_view says) {
        const p::ProcessResult r = run(option, source);
        const std::string all = r.stdout_text + r.stderr_text;
        const bool ok = r.exit_code == 2 && all.find(says) != std::string::npos && all.find(part) == std::string::npos && !p::exists(out);
        if (!ok) std::printf("    %.*s refused with exit %d, expected 2 and \"%.*s\"\n", static_cast<int>(option.size()), option.data(), r.exit_code, static_cast<int>(says.size()), says.data());
        return ok;
    };
    // one argument with '=': the value after it is no source and is never shown
    const auto refused_whole = [&](const std::string& argument, std::string_view says) {
        const p::ProcessResult r = pf::cli({"build", project, "--platform", host, "--out", out, "--runtime", runtime, argument, "--json"}, env);
        const std::string all = r.stdout_text + r.stderr_text;
        const bool ok = r.exit_code == 2 && all.find(says) != std::string::npos && all.find(part) == std::string::npos && !p::exists(out);
        if (!ok) std::printf("    an argument with '=' refused with exit %d, expected 2 and \"%.*s\"\n", r.exit_code, static_cast<int>(says.size()), says.data());
        return ok;
    };
    JAGE_CHECK(refused("--signing-key", seed, "--signing-key takes env:<VARIABLE> or file:<path>, never the secret itself"));
    JAGE_CHECK(refused("--signing-key", "env:JAGE_TEST_NO_SIGNING_SEED", "--signing-key: the variable named after env: is not set"));
    JAGE_CHECK(refused("--signing-key", "file:" + p::join(dir, "missing.seed"), "--signing-key: no file at the path after file:"));
    // what a shell gives for env:$SEED and file:$SEED, and the seed after '='
    JAGE_CHECK(refused("--signing-key", "env:" + seed, "--signing-key: the variable named after env: is not set"));
    JAGE_CHECK(refused("--signing-key", "file:" + seed, "--signing-key: no file at the path after file:"));
    JAGE_CHECK(refused_whole("--signing-key=" + seed, "--signing-key takes its source as the next argument: --signing-key env:<VARIABLE> or --signing-key file:<path>"));
    JAGE_CHECK(refused_whole("--pack-key=main=" + seed, "--pack-key takes its source as the next argument: --pack-key <pack>=env:<VARIABLE>"));
    JAGE_CHECK(refused_whole("--keystore-pass=" + seed, "--keystore-pass: "));
    JAGE_CHECK(refused_whole("--no-such-option=" + seed, "unknown argument --no-such-option=<value>"));
#if !defined(_WIN32)
    JAGE_CHECK(::chmod(wide.c_str(), 0644) == 0 && refused("--signing-key", "file:" + wide, "can be read or changed by other users"));
    JAGE_CHECK(::chmod(wide.c_str(), 0640) == 0 && refused("--signing-key", "file:" + wide, "can be read or changed by other users"));
#endif
    JAGE_CHECK(refused("--pack-key", "main=" + seed, "--pack-key takes env:<VARIABLE> or file:<path>"));
    JAGE_CHECK(refused("--pack-key", "main=env:" + seed, "--pack-key: the variable named after env: is not set"));
    JAGE_CHECK(refused("--pack-key", seed, "--pack-key takes <pack>=env:<VARIABLE> or <pack>=file:<path>"));
    for (const std::string& source : {std::string("env:JAGE_TEST_SIGNING_SEED"), "file:" + own}) {
        const p::ProcessResult r = run("--signing-key", source);
        const j::Value report = r.exit_code == 0 ? parse(r.stdout_text) : j::Value();
        if (r.exit_code != 0) std::printf("    jage build --signing-key %s exits %d\n", source.c_str(), r.exit_code);
        JAGE_CHECK(r.exit_code == 0 && report.find("signing") != nullptr && report.find("signing")->as_string() == "release");
        JAGE_CHECK((r.stdout_text + r.stderr_text).find(part) == std::string::npos);
        JAGE_CHECK(!tree_holds(out, part) && !tree_holds(home, part));
        std::string error;
        b::GameSetup setup;
        b::Content c;
        JAGE_CHECK(c.open_game(out, key.public_hex(), p::join(dir, "state"), setup, error));
    }
}

namespace {

// make_runtime whose player has the slot, as every player of an engine configured without a key.
std::string make_unkeyed_runtime(const std::string& root) {
    (void)make_runtime(root);
    JAGE_CHECK(p::write_file(p::join(root, "jage-player"), player_key_fixture::elf_player(1, 100000)));
    return root;
}

// One user of a computer: `jage` with a folder of its own for JAGE's files, on no build machine.
struct Maker {
    std::string home;
    bool build_machine = false;
    std::string signing_key = {};
    [[nodiscard]] std::string keys() const {
        const package_fixture::EnvVar data("JAGE_USER_DATA_DIR", p::join(home, "data"));
        return b::release_key_folder();
    }
    [[nodiscard]] p::ProcessResult jage(std::initializer_list<std::string_view> args) const {
        std::vector<std::pair<std::string, std::string>> env = {{"JAGE_BATCH", "1"}, {"CI", build_machine ? "true" : ""}, {"HOME", home}, {"JAGE_USER_DATA_DIR", p::join(home, "data")}, {"JAGE_USER_CACHE_DIR", p::join(home, "cache")}};
        if (!signing_key.empty()) env.emplace_back("JAGE_BUILD_SIGNING_KEY", signing_key);
        return package_fixture::cli(args, env);
    }
    [[nodiscard]] p::ProcessResult release(const std::string& project, const std::string& runtime, const std::string& out) const {
        return jage({"build", project, "--platform", b::host_platform(), "--out", out, "--runtime", runtime, "--release", "--json"});
    }
    [[nodiscard]] std::vector<std::string> key_files() const {
        std::vector<std::string> files;
        files_of(keys(), "", files);
        std::erase_if(files, [](const std::string& f) { return !f.ends_with(".key"); });
        return files;
    }
};

std::string text_of(const j::Value& v, std::string_view member) {
    const j::Value* m = v.find(member);
    return m != nullptr && m->type() == j::Type::String ? m->as_string() : std::string();
}

bool refused(const p::ProcessResult& r, std::string_view says) {
    const bool ok = r.exit_code != 0 && (r.stdout_text + r.stderr_text).find(says) != std::string::npos;
    if (!ok) std::printf("    exit %d, expected a refusal with \"%.*s\": %s\n", r.exit_code, static_cast<int>(says.size()), says.data(), (r.stdout_text + r.stderr_text).substr(0, 1200).c_str());
    return ok;
}

}  // namespace

// Acceptance: the first release build makes the project's key, outside the project and for this user alone, and its player trusts that key
// only; the next build uses the same one and writes the same bytes; a changed manifest and another key's build are refused.
JAGE_TEST(release_key, the_first_release_build_makes_the_projects_key_and_its_player_trusts_that_one_only) {
    const jage::test::TempDir dir_tmp("release-key-build", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = make_unkeyed_runtime(p::join(dir, "runtime")), out = p::join(dir, "out"), out2 = p::join(dir, "out2");
    const Maker maker{p::join(dir, "home")};
    std::vector<std::uint8_t> engine_player, engine_player_after;
    JAGE_CHECK(p::create_directories(maker.home) && p::read_file(p::join(runtime, "jage-player"), engine_player));
    list_sources(project);
    const p::ProcessResult first = maker.release(project, runtime, out);
    const j::Value report = first.exit_code == 0 ? parse(first.stdout_text) : j::Value();
    if (first.exit_code != 0) std::printf("    %s\n", first.stdout_text.substr(0, 2000).c_str());
    const std::string own = text_of(report, "release_key"), file = text_of(report, "release_key_file");
    JAGE_CHECK(first.exit_code == 0 && text_of(report, "signing") == "release" && own.size() == 64 && own != b::SigningKey::development().public_hex());
    JAGE_CHECK(maker.key_files().size() == 1 && file == p::join(maker.keys(), maker.key_files().front()) && p::file_name(file).starts_with("BuildTest-"));
    // the sentence that names the file and asks for a copy, as a note of the first release build alone
    const auto key_notes = [&](const j::Value& of) {
        const j::Value* notes = of.find("notes");
        return notes == nullptr ? -1 : static_cast<int>(std::ranges::count_if(notes->as_array(), [&](const j::Value& n) { return n.as_string().find(file + ": keep a copy") != std::string::npos; }));
    };
    JAGE_CHECK(key_notes(report) == 1);
    std::string seed;
    JAGE_CHECK(p::read_text(file, seed) && seed.size() == 65 && seed.back() == '\n');
    seed.pop_back();
    b::SigningKey key;
    JAGE_CHECK(b::SigningKey::from_hex(seed, key) && key.public_hex() == own);
#if !defined(_WIN32)
    struct stat info {};
    JAGE_CHECK(::stat(file.c_str(), &info) == 0 && (info.st_mode & 0777) == 0600 && ::stat(maker.keys().c_str(), &info) == 0 && (info.st_mode & 0777) == 0700);
#endif
    // the private half is in no output and no file of the project or the build; the public one is in project.json, and no player reads it there
    std::string error, project_text;
    JAGE_CHECK((first.stdout_text + first.stderr_text).find(seed) == std::string::npos && !tree_holds(project, seed) && !tree_holds(out, seed) && !tree_holds(p::join(maker.home, "cache"), seed));
    JAGE_CHECK(p::read_text(p::join(project, "project.json"), project_text) && text_of(parse(project_text), "release_key") == own);
    JAGE_CHECK(p::read_file(p::join(runtime, "jage-player"), engine_player_after) && engine_player_after == engine_player);
    const auto starts = [&](const std::string& build, const std::string& trusted) {
        b::GameSetup setup;
        b::Content c;
        return c.open_game(build, trusted, p::join(dir, "state"), setup, error);
    };
    JAGE_CHECK(b::trusted_manifest_key(out) == own && b::trusted_manifest_key(layout(out)) == own && b::key_of_build(out) == own && starts(out, own));
    JAGE_CHECK(!starts(out, b::SigningKey::development().public_hex()) && error.find("does not verify") != std::string::npos);
    {
        b::Content c;
        std::vector<std::uint8_t> shipped;
        JAGE_CHECK(c.open(layout(out), own, error) && c.read("project.json", shipped, error));
        JAGE_CHECK(std::string_view(reinterpret_cast<const char*>(shipped.data()), shipped.size()).find("release_key") == std::string_view::npos);
    }
    // the next release build: the same key, no second file, the same manifest and player
    const p::ProcessResult second = maker.release(project, runtime, out2);
    const j::Value report2 = second.exit_code == 0 ? parse(second.stdout_text) : j::Value();
    JAGE_CHECK(second.exit_code == 0 && text_of(report2, "release_key") == own && text_of(report2, "release_key_file") == file && key_notes(report2) == 0 && maker.key_files().size() == 1);
    std::vector<std::string> files, files2;
    files_of(out, "", files);
    files_of(out2, "", files2);
    JAGE_CHECK(files == files2 && !files.empty());
    for (const std::string& f : files) {
        std::vector<std::uint8_t> x, y;
        const bool same = p::read_file(p::join(out, f), x) && p::read_file(p::join(out2, f), y) && x == y;
        if (!same) std::printf("    differs: %s\n", f.c_str());
        JAGE_CHECK(same);
    }
    // jage verify takes the key of the build's own player and names it
    const p::ProcessResult verified = maker.jage({"verify", out, "--json"});
    JAGE_CHECK(verified.exit_code == 0 && text_of(parse(verified.stdout_text), "key") == own);
    JAGE_CHECK(refused(maker.jage({"verify", out, "--key", b::SigningKey::development().public_hex()}), "does not verify"));
    // another game's build: its manifest does not start in this game's player
    const std::string other = make_project(p::join(dir, "other")), other_out = p::join(dir, "other-out");
    list_sources(other);
    const p::ProcessResult third = maker.release(other, runtime, other_out);
    const std::string others = third.exit_code == 0 ? text_of(parse(third.stdout_text), "release_key") : std::string();
    JAGE_CHECK(others.size() == 64 && others != own && maker.key_files().size() == 2 && starts(other_out, others) && !starts(other_out, own));
    // a changed manifest
    flip(p::join(layout(out), "manifest.json"), 40);
    JAGE_CHECK(!starts(out, own) && error.find("does not verify") != std::string::npos);
}

// Two first builds at once: every one of them ends with the same key, and one key file lies there.
JAGE_TEST(release_key, first_builds_at_once_make_one_key) {
    const jage::test::TempDir dir_tmp("release-key-at-once", false);
    const std::string project = make_project(p::join(dir_tmp.path(), "project"));
    const Maker maker{p::join(dir_tmp.path(), "home")};
    const package_fixture::EnvVar data("JAGE_USER_DATA_DIR", p::join(maker.home, "data")), machine("CI", "");
    std::string error;
    jage::scene::Project first;
    JAGE_CHECK(first.open(project, error) && first.give_id(error));
    constexpr std::size_t kBuilds = 8;
    std::array<std::string, kBuilds> keys, errors;
    std::array<bool, kBuilds> made{};
    {
        std::atomic<std::size_t> ready{0};
        std::vector<std::unique_ptr<jage::test::Thread>> builds;
        for (std::size_t i = 0; i < kBuilds; ++i)
            builds.push_back(std::make_unique<jage::test::Thread>([&, i] {
                jage::scene::Project own;
                b::ReleaseKey key;
                const bool open = own.open(project, errors[i]);
                ++ready;
                while (ready.load() < kBuilds) std::this_thread::yield();
                if (open && b::project_release_key(own, key, errors[i])) keys[i] = key.key.public_hex();
                made[i] = key.made;
            }));
        for (const auto& build : builds) build->join();
    }
    for (std::size_t i = 0; i < kBuilds; ++i) {
        if (!errors[i].empty()) std::printf("    build %zu: %s\n", i, errors[i].c_str());
        JAGE_CHECK(keys[i].size() == 64 && keys[i] == keys[0]);
    }
    std::string text;
    JAGE_CHECK(std::ranges::count(made, true) == 1 && maker.key_files().size() == 1);
    JAGE_CHECK(p::read_text(p::join(project, "project.json"), text) && text_of(parse(text), "release_key") == keys[0]);
}

// An MCP call's release build signs with the project's own key, and the call itself reaches neither the key file nor its folder.
JAGE_TEST(release_key, a_confined_build_makes_and_reads_the_key_and_opens_nothing_else_there) {
    const jage::test::TempDir dir_tmp("release-key-confined", false);
    const std::string project = make_project(p::join(dir_tmp.path(), "project"));
    const Maker maker{p::join(dir_tmp.path(), "home")};
    const package_fixture::EnvVar data("JAGE_USER_DATA_DIR", p::join(maker.home, "data")), machine("CI", "");
    std::string error, text;
    jage::scene::Project own;
    JAGE_CHECK(own.open(project, error) && own.give_id(error));
    b::ReleaseKey made, read;
    {
        const p::ConfinementScope held({{project}, {}});
        const bool ok = b::project_release_key(own, made, error) && b::project_release_key(own, read, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok && made.made && !read.made && read.key.public_hex() == made.key.public_hex());
        JAGE_CHECK(!p::read_text(made.file, text) && !p::write_text(p::join(maker.keys(), "x.txt"), "x"));
    }
    JAGE_CHECK(p::read_text(made.file, text));
}

// A first build cut off while it wrote the key leaves no key file, and the next one makes the key; a cut file under a key's name is no dead end.
JAGE_TEST(release_key, a_build_cut_off_while_it_wrote_the_key_stops_no_later_one) {
    const jage::test::TempDir dir_tmp("release-key-cut", false);
    const std::string project = make_project(p::join(dir_tmp.path(), "project"));
    const Maker maker{p::join(dir_tmp.path(), "home")};
    const package_fixture::EnvVar data("JAGE_USER_DATA_DIR", p::join(maker.home, "data")), machine("CI", "");
    std::string error;
    jage::scene::Project own;
    JAGE_CHECK(own.open(project, error) && own.give_id(error) && p::create_private_directories(maker.keys()));
    const std::string name = p::join(maker.keys(), "BuildTest-" + std::string(own.id()) + "-" + std::string(16, 'a') + ".key"), cut(20, '7');
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(cut.data()), cut.size());
    JAGE_CHECK(p::create_private(name, bytes));
    b::ReleaseKey key;
    JAGE_CHECK(!b::project_release_key(own, key, error) && error.find("If no game was given out with this key, delete the file") != std::string::npos && own.release_key().empty());
    JAGE_CHECK(p::remove_file(name) && p::create_private(name + ".tmp-1-1", bytes));
    // Bug: a folder of keys that could not be read to its end passed for one without this project's key, and the build made a second key
    JAGE_CHECK(p::create_private(p::join(maker.keys(), "notes.txt"), bytes));
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/release-keys"); });
    const bool cut_off = b::project_release_key(own, key, error);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(maker.keys().ends_with("/release-keys") && !cut_off && error.find("cannot be read to its end") != std::string::npos && own.release_key().empty() && maker.key_files().empty());
    error.clear();
    const bool ok = b::project_release_key(own, key, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok && key.made && own.release_key() == key.key.public_hex() && maker.key_files().size() == 1);
    std::vector<std::string> files;
    files_of(maker.keys(), "", files);
    JAGE_CHECK(std::ranges::none_of(files, [](const std::string& f) { return f.find(".tmp-") != std::string::npos; }));
}

// The ways a key can be missing or wrong: a second computer, a build machine, a project from somebody else, a key file in the project's folder.
JAGE_TEST(release_key, a_missing_or_foreign_key_is_refused_with_the_step_that_helps) {
    const jage::test::TempDir dir_tmp("release-key-refusals", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = make_unkeyed_runtime(p::join(dir, "runtime")), out = p::join(dir, "out");
    const Maker maker{p::join(dir, "home")}, second{p::join(dir, "second")};
    Maker machine{p::join(dir, "machine"), true};
    std::string text, error;
    list_sources(project);
    JAGE_CHECK(p::create_directories(maker.home) && p::create_directories(second.home) && p::create_directories(machine.home));
    // a build machine makes no key it would lose
    JAGE_CHECK(refused(machine.release(project, runtime, out), "make the first release build on your computer") && machine.key_files().empty() && !p::exists(out));
    JAGE_CHECK(p::read_text(p::join(project, "project.json"), text) && text.find("release_key") == std::string::npos);
    // a folder inside the project would hand the key to everybody who gets the project
    const Maker inside{p::join(project, "home")};
    JAGE_CHECK(refused(inside.release(project, runtime, out), "inside the project, which others get") && !p::exists(inside.keys()));
    const p::ProcessResult made = maker.release(project, runtime, out);
    const std::string own = made.exit_code == 0 ? text_of(parse(made.stdout_text), "release_key") : std::string();
    JAGE_CHECK(own.size() == 64 && maker.key_files().size() == 1);
    if (maker.key_files().size() != 1) return;
    const std::string name = maker.key_files().front();
    // a second computer: refused until the copy lies there, never a new key
    JAGE_CHECK(refused(second.release(project, runtime, p::join(dir, "out-second")), "is not on this computer: copy the file") && second.key_files().empty());
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(maker.keys(), name), bytes) && p::create_private_directories(second.keys()) && p::create_private(p::join(second.keys(), name), bytes));
    const p::ProcessResult copied = second.release(project, runtime, p::join(dir, "out-second"));
    JAGE_CHECK(copied.exit_code == 0 && text_of(parse(copied.stdout_text), "release_key") == own);
    // the build machine with the key in its variable, which is never written down
    std::string seed(reinterpret_cast<const char*>(bytes.data()), 64);
    const jage::platform::WipeOnExit wipe_seed(seed);
    machine.signing_key = seed;
    const p::ProcessResult ci = machine.release(project, runtime, p::join(dir, "out-ci"));
    JAGE_CHECK(ci.exit_code == 0 && text_of(parse(ci.stdout_text), "release_key") == own && text_of(parse(ci.stdout_text), "release_key_file").empty() && machine.key_files().empty());
    JAGE_CHECK(b::trusted_manifest_key(p::join(dir, "out-ci")) == own);
    machine.signing_key = std::string(64, '7');
    JAGE_CHECK(refused(machine.release(project, runtime, p::join(dir, "out-ci-other")), "project.json names the release key " + own));
    // somebody else's project that names the public key of a game of this maker: his key signs nothing of it
    const std::string foreign = make_project(p::join(dir, "foreign"));
    list_sources(foreign);
    JAGE_CHECK(p::read_text(p::join(foreign, "project.json"), text));
    j::Value v = parse(text);
    v.erase("id");
    v.as_object().emplace_back("id", j::Value(std::string(32, 'a')));
    v.as_object().emplace_back("release_key", j::Value(own));
    JAGE_CHECK(p::write_text(p::join(foreign, "project.json"), j::write(v) + "\n"));
    JAGE_CHECK(refused(maker.release(foreign, runtime, p::join(dir, "out-foreign")), "belongs to another project of yours") && !p::exists(p::join(dir, "out-foreign")));
    // a file swapped for another key's
    JAGE_CHECK(p::remove_file(p::join(second.keys(), name)));
    const std::string swapped = std::string(64, '7') + "\n";
    JAGE_CHECK(p::create_private(p::join(second.keys(), name), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(swapped.data()), swapped.size())));
    JAGE_CHECK(refused(second.release(project, runtime, p::join(dir, "out-swapped")), "holds another key than its name says"));
    // a player without a slot gives no release build
    JAGE_CHECK(p::write_file(p::join(runtime, "jage-player"), std::vector<std::uint8_t>(5000, 0x5a)));
    JAGE_CHECK(refused(maker.release(project, runtime, p::join(dir, "out-slotless")), "takes no release key"));
}

// A TLS bundle holds a server's private key: cache-server and feed-server refuse one whose password variable is unset or empty before reading it.
JAGE_TEST(trust, a_tls_bundle_is_read_only_with_its_password) {
    namespace pf = package_fixture;
    const jage::test::TempDir dir_tmp("tls-bundle-password", false);
    const std::string& dir = dir_tmp.path();
    const std::string bundle = p::join(dir, "server.p12"), state = p::join(dir, "state"), feed = p::join(dir, "feed");
    JAGE_CHECK(p::create_directories(state) && p::create_directories(feed) && p::write_text(bundle, "no bundle\n"));
    const std::vector<std::pair<std::string, std::string>> empty = {{"JAGE_CACHE_TLS_PASSWORD", ""}, {"JAGE_FEED_TLS_PASSWORD", ""}, {"JAGE_TEST_TLS_PASSWORD", ""}};
    const std::string feed_arg = "public=" + feed;
    for (const p::ProcessResult& r : {pf::cli({"cache-server", "--port", "0", "--dir", p::join(dir, "cache"), "--tls-p12", bundle}, empty),
                                      pf::cli({"cache-server", "--port", "0", "--dir", p::join(dir, "cache"), "--tls-p12", bundle, "--tls-password-env", "JAGE_TEST_TLS_PASSWORD"}, empty),
                                      pf::cli({"feed-server", "serve", "--state", state, "--feed", feed_arg, "--port", "1", "--tls-p12", bundle}, empty)}) {
        const bool ok = r.exit_code == 2 && r.stdout_text.find("--tls-p12: the password variable (--tls-password-env, by default JAGE_") != std::string::npos;
        if (!ok) std::printf("    exit %d: %s\n", r.exit_code, r.stdout_text.c_str());
        JAGE_CHECK(ok);
    }
}

// Acceptance: jage build --development marks the build in its signed manifest and the player's setup and a shipping build carries no mark;
// player.json naming development is still refused, --release with --development is refused, and a release key makes a release-signed one.
JAGE_TEST(development, the_mark_is_in_the_signed_manifest_only) {
    const jage::test::TempDir dir_tmp_24("build-development", false);
    const std::string& dir = dir_tmp_24.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = make_runtime(p::join(dir, "runtime"));
    const std::string shipping = p::join(dir, "shipping"), development = p::join(dir, "development"), state = p::join(dir, "state");
    (void)build(project, runtime, shipping);
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = development;
    o.runtime = runtime;
    o.development = true;
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(listed_build(o, r, error) && r.signing == "development");
    b::GameSetup setup;
    {
        b::Content c;
        JAGE_CHECK(c.open_game(shipping, b::trusted_manifest_key(), state, setup, error) && !setup.development && !c.development_build() && c.manifest().find("development") == nullptr);
    }
    {
        b::Content c;
        JAGE_CHECK(c.open_game(development, b::trusted_manifest_key(), state, setup, error) && setup.development && c.development_build());
    }
    JAGE_CHECK(p::write_text(p::join(layout(shipping), "player.json"), "{\"manifest\": \"manifest.json\", \"development\": true}\n"));
    b::Content named;
    JAGE_CHECK(!named.open_game(shipping, b::trusted_manifest_key(), state, setup, error) && error.find("names only its manifest; it names development") != std::string::npos);
    o.release = true;
    o.out = p::join(dir, "release");
    JAGE_CHECK(!listed_build(o, r, error) && error.find("--release and --development exclude each other") != std::string::npos);
    // --release refuses the development key, so a runtime that trusts it (and takes Android's intent arguments) is never a release
    o.development = false;
    for (const auto test_signing = b::SigningKey::development(); const std::uint8_t byte : test_signing.seed) {
        static constexpr char kHex[] = "0123456789abcdef";
        o.signing_key += kHex[byte >> 4];
        o.signing_key += kHex[byte & 15];
    }
    JAGE_CHECK(!listed_build(o, r, error) && error.find("a release build refuses the development key") != std::string::npos);
    o.signing_key.clear();
    o.development = true;
    // a development build for a release-keyed player: signed with the release key without --release, told apart by signing and the mark
    b::SigningKey key;
    key.seed.fill(7);
    std::string seed;
    for (int i = 0; i < 32; ++i) seed += "07";
    const std::string keyed = make_runtime(p::join(dir, "runtime-keyed"));
    JAGE_CHECK(p::write_text(p::join(keyed, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"manifest_key\": \"" + key.public_hex() + "\"}\n"));
    o.release = false;
    o.runtime = keyed;
    o.signing_key = seed;
    o.out = p::join(dir, "release-keyed");
    JAGE_CHECK(listed_build(o, r, error) && r.signing == "release");
    b::Content release_keyed;
    JAGE_CHECK(release_keyed.open_game(o.out, key.public_hex(), state, setup, error) && setup.development && release_keyed.development_build() && !release_keyed.development_signed());
    (void)p::remove_directory(dir);
}

// Trust root: the code a built game starts is the manifest's; an assembly player.json adds is refused.
JAGE_TEST(trust, an_assembly_outside_the_manifest_is_refused) {
    const jage::test::TempDir dir_tmp_25("build-trust-code", false);
    const std::string& dir = dir_tmp_25.path();
    const std::string out = p::join(dir, "out");
    (void)build(make_project(p::join(dir, "project")), make_runtime(p::join(dir, "runtime")), out);
    JAGE_CHECK(p::create_directories(p::join(layout(out), "csharp")) && p::write_text(p::join(layout(out), "csharp/Extra.dll"), "not in the manifest"));
    JAGE_CHECK(p::write_text(p::join(layout(out), "player.json"), "{\"manifest\": \"manifest.json\", \"assemblies\": [\"csharp/Extra.dll\"]}\n"));
    b::GameSetup setup;
    std::string error;
    b::Content c;
    JAGE_CHECK(!c.open_game(out, b::trusted_manifest_key(), p::join(dir, "state"), setup, error) && error.find("names only its manifest") != std::string::npos);
    (void)p::remove_directory(dir);
}

// Acceptance: a macOS client build is an application bundle with its Info.plist, icon and layout; byte-identical twice.
JAGE_TEST(app, a_macos_client_is_an_application_bundle) {
    const jage::test::TempDir dir_tmp_26("build-app", false);
    const std::string& dir = dir_tmp_26.path();
    const std::string runtime = make_macos_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    jage::scene::Project settings;
    std::string error;
    JAGE_CHECK(settings.open(project, error));
    settings.settings().set("player", parse(R"({"product_name": "Glim & Fall", "company_name": "Silent Future", "version": "1.2.3", "copyright": "Copyright 2026 Silent Future", "usage": {"microphone": "Voice chat"}})"));
    JAGE_CHECK(settings.save(error));
    b::BuildOptions o;
    o.project = project;
    o.platform = "macos";
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    o.sequence = 7;
    b::BuildResult r;
    JAGE_CHECK(listed_build(o, r, error));
    const std::string app = p::join(o.out, "Glim & Fall.app"), resources = p::join(app, "Contents/Resources");
    JAGE_CHECK(r.app == app && r.layout == resources && r.executable == p::join(app, "Contents/MacOS/Glim & Fall") && layout(o.out) == resources && layout(app) == resources);
    std::string plist, text;
    JAGE_CHECK(p::read_text(p::join(app, "Contents/Info.plist"), plist) && p::read_text(p::join(app, "Contents/PkgInfo"), text) && text == "APPL????");
    JAGE_CHECK(has(plist, "CFBundleName", "<string>Glim &amp; Fall</string>") && has(plist, "CFBundleDisplayName", "<string>Glim &amp; Fall</string>") && has(plist, "CFBundleExecutable", "<string>Glim &amp; Fall</string>"));
    JAGE_CHECK(has(plist, "CFBundleIdentifier", "<string>com.silent-future.glim-fall</string>") && has(plist, "CFBundleShortVersionString", "<string>1.2.3</string>") && has(plist, "CFBundleVersion", "<string>7</string>"));
    JAGE_CHECK(has(plist, "JageBuildId", "<string>" + r.build_id.substr(0, 12) + "</string>") && has(plist, "CFBundleIconFile", "<string>AppIcon</string>") && has(plist, "CFBundlePackageType", "<string>APPL</string>"));
    JAGE_CHECK(has(plist, "JAGEEngine", "<string>JAGE Engine</string>") && has(plist, "JAGEEngineVersion", "<string>" + std::string(jage::core::version_string()) + "</string>"));
    b::GameInfo info;
    JAGE_CHECK(b::read_game_info(o.out, info, error) && info.product == "Glim & Fall" && info.version == "1.2.3" && info.platform == "macos" && info.build == r.build_id);
    JAGE_CHECK(info.marks.size() == 1 && info.marks[0].file == "Glim & Fall.app/Contents/Info.plist" && info.marks[0].engine == "JAGE Engine" && info.marks[0].version == jage::core::version_string());
    JAGE_CHECK(has(plist, "LSMinimumSystemVersion", "<string>15.0</string>") && has(plist, "NSHighResolutionCapable", "<true/>") && has(plist, "LSApplicationCategoryType", "<string>public.app-category.games</string>"));
    JAGE_CHECK(has(plist, "NSHumanReadableCopyright", "<string>Copyright 2026 Silent Future</string>") && has(plist, "NSMicrophoneUsageDescription", "<string>Voice chat</string>") && plist.find("NSCameraUsageDescription") == std::string::npos);
    // the code beside the Resources, the layout in them, the engine's icon with every size macOS draws
    JAGE_CHECK(p::read_text(r.executable, text) && text == "stand-in player" && p::exists(p::join(app, "Contents/MacOS/libextra.dylib")) && !p::exists(p::join(o.out, "jage-player")));
    for (const char* f : {"manifest.json", "manifest.sig", "player.json", "THIRD_PARTY_NOTICES.txt", "shaders/a.slang", "packs/base.jagepack"}) JAGE_CHECK(p::exists(p::join(resources, f)));
    std::vector<std::uint8_t> icns;
    std::vector<jage::assets::IcnsEntry> entries;
    JAGE_CHECK(p::read_file(p::join(resources, "AppIcon.icns"), icns) && jage::assets::read_icns(icns, entries, error) && entries.size() == 10);
    jage::assets::Image plate;
    JAGE_CHECK(entries.size() == 10 && jage::assets::decode_png(entries[5].data, plate, error));
    if (plate.width == 1024 && plate.height == 1024) {
        const auto alpha = [&](unsigned x, unsigned y) { return plate.pixels[(y * 1024 + x) * 4 + 3]; };
        JAGE_CHECK(alpha(99, 512) == 0 && alpha(100, 512) == 255 && alpha(923, 512) == 255 && alpha(924, 512) == 0);
        JAGE_CHECK(alpha(100, 100) == 0 && alpha(285, 100) == 255 && alpha(512, 512) == 255);
    } else JAGE_CHECK(false);
    // the player finds the layout from its executable's folder and opens it; the unsigned stand-in is named, not signed
    b::GameSetup setup;
    {
        b::Content c;
        JAGE_CHECK(b::player_layout_directory(p::join(app, "Contents/MacOS")) == resources && c.open_game(resources, b::trusted_manifest_key(), p::join(dir, "state"), setup, error) && setup.project == p::join(resources, "content"));
    }
    JAGE_CHECK(r.app_signing.empty() && std::any_of(r.warnings.begin(), r.warnings.end(), [](const std::string& w) { return w.find("is not code signed") != std::string::npos; }));
    // a second build elsewhere is the same bytes; a build over the first writes nothing
    o.out = p::join(dir, "again");
    b::BuildResult again, over;
    JAGE_CHECK(listed_build(o, again, error) && again.build_id == r.build_id);
    std::vector<std::string> a, c;
    files_of(p::join(dir, "out"), "", a);
    files_of(o.out, "", c);
    JAGE_CHECK(a == c && a.size() > 8);
    for (const std::string& f : a) {
        std::vector<std::uint8_t> x, y;
        JAGE_CHECK(p::read_file(p::join(dir, "out/" + f), x) && p::read_file(p::join(o.out, f), y) && x == y);
    }
    JAGE_CHECK(listed_build(o, over, error) && over.files_written == 0 && over.removed.empty());
    // the project's icon: scaled down exactly, refused when it is not a square of 1024 pixels or more
    jage::assets::Image icon;
    icon.width = icon.height = 1024;
    icon.pixels.resize(1024 * 1024 * 4);
    for (std::size_t i = 0; i < 1024 * 1024; ++i) { const bool left = i % 1024 < 512; icon.pixels[i * 4] = left ? 200 : 10; icon.pixels[i * 4 + 1] = 20; icon.pixels[i * 4 + 2] = left ? 30 : 220; icon.pixels[i * 4 + 3] = 255; }
    JAGE_CHECK(p::write_file(p::join(project, "icon.png"), jage::assets::encode_png(icon)) && settings.open(project, error) && b::set_app_setting(settings.settings(), "icon", j::Value("icon.png"), error) && settings.save(error));
    JAGE_CHECK(listed_build(o, over, error) && p::read_file(p::join(o.out, "Glim & Fall.app/Contents/Resources/AppIcon.icns"), icns) && jage::assets::read_icns(icns, entries, error) && entries.size() == 10);
    jage::assets::Image small, large;
    JAGE_CHECK(entries[0].type == "ic04" && jage::assets::decode_icns_argb(entries[0].data, 16, small, error) && entries[5].type == "ic10" && jage::assets::decode_png(entries[5].data, large, error) && large.pixels == icon.pixels);
    JAGE_CHECK(small.pixels[0] == 200 && small.pixels[2] == 30 && small.pixels[3] == 255 && small.pixels[15 * 4] == 10 && small.pixels[15 * 4 + 2] == 220);
    icon.width = icon.height = 256;
    icon.pixels.resize(256 * 256 * 4);
    JAGE_CHECK(p::write_file(p::join(project, "icon.png"), jage::assets::encode_png(icon)) && !listed_build(o, over, error) && error.find("square 8-bit image of at least 1024 pixels") != std::string::npos);
    // a server build stays a folder
    JAGE_CHECK(b::set_app_setting(settings.settings(), "icon", j::Value(""), error) && settings.save(error));
    o.server = true;
    o.out = p::join(dir, "server");
    JAGE_CHECK(listed_build(o, over, error) && over.app.empty() && p::exists(p::join(o.out, "Glim & Fall")) && p::exists(p::join(o.out, "manifest.json")));
    (void)p::remove_directory(dir);
}

// An iOS application bundle is flat: the executable and the layout share <Name>.app; a Mac bundle keeps them in Contents/MacOS and Contents/Resources.
JAGE_TEST(app, an_ios_bundle_holds_the_layout_beside_its_executable) {
    const jage::test::TempDir dir_tmp_27("build-ios-bundle", false);
    const std::string& dir = dir_tmp_27.path();
    const std::string ios_app = p::join(dir, "Tide Line.app");
    JAGE_CHECK(p::create_directories(ios_app) && p::write_text(p::join(ios_app, "player.json"), R"({"manifest": "manifest.json"})") && p::write_text(p::join(ios_app, "Tide Line"), "player"));
    JAGE_CHECK(b::player_layout_directory(ios_app) == p::normalize(ios_app));
    // a Mac Catalyst app is a Mac bundle: the executable in Contents/MacOS finds Contents/Resources, as on macOS
    const std::string mac_app = p::join(dir, "Tide Line Mac.app");
    JAGE_CHECK(p::create_directories(p::join(mac_app, "Contents/MacOS")) && p::create_directories(p::join(mac_app, "Contents/Resources")));
    JAGE_CHECK(p::write_text(p::join(mac_app, "Contents/Resources/player.json"), R"({"manifest": "manifest.json"})"));
    JAGE_CHECK(b::player_layout_directory(p::join(mac_app, "Contents/MacOS")) == p::normalize(p::join(mac_app, "Contents/Resources")));
    (void)p::remove_directory(dir);
}

JAGE_TEST(app, the_first_start_refuses_bad_targets_and_switches) {
    b::AppSettings app;
    std::string error;
    const auto reads = [&](j::Value target) {
        return b::read_app_settings(j::Object{{"player", j::Object{{"hardware_test_target_fps", target}}}}, "Game", app, error);
    };
    JAGE_CHECK(reads(1) && reads(1000) && reads(59.94));
    for (const auto& fps : {j::Value(0), j::Value(1001), j::Value("60")})
        JAGE_CHECK(!reads(fps) && error.find("hardware_test_target_fps") != std::string::npos && error.find("1 to 1000") != std::string::npos);
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"auto_tier":1}})"), "Game", app, error) && error.find("auto_tier") != std::string::npos);
}

// player.suspend_save_seconds is a number field of the application settings: 2 s unset and absent from the JSON, refused outside 0.1 to 30 s.
JAGE_TEST(app, suspend_save_seconds_is_a_number_field_refused_outside_its_range) {
    b::AppSettings app;
    std::string error;
    j::Value settings = j::Value(j::Object{});
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && app.suspend_save_seconds == 2.0f && !app.suspend_save_seconds_set);
    JAGE_CHECK(b::app_settings_json(app).find("suspend_save_seconds") == nullptr);
    JAGE_CHECK(b::set_app_setting(settings, "suspend_save_seconds", j::Value(2.5), error) && b::read_app_settings(settings, "Game", app, error));
    JAGE_CHECK(app.suspend_save_seconds == 2.5f && app.suspend_save_seconds_set && b::app_settings_json(app).find("suspend_save_seconds")->as_double() == 2.5);
    JAGE_CHECK(!b::set_app_setting(settings, "suspend_save_seconds", j::Value(45.0), error) && error.find("0.1 to 30") != std::string::npos);
    JAGE_CHECK(!b::set_app_setting(settings, "suspend_save_seconds", j::Value("2"), error) && error.find("takes a number") != std::string::npos);
    JAGE_CHECK(b::set_app_setting(settings, "suspend_save_seconds", j::Value(), error) && b::read_app_settings(settings, "Game", app, error) && !app.suspend_save_seconds_set);
}

// One rule names the file on every system: what Windows takes, never longer than a file system allows, and no name a folder of the build has.
JAGE_TEST(app, a_games_file_name_works_on_every_system) {
    const std::pair<const char*, const char*> names[] = {{"F\xC3\xA4hre: \xC3\x9C" "ber/See?", "F\xC3\xA4hre \xC3\x9C" "berSee"}, {" ..Tide\t\"2\" <*|\\>. ", "Tide2"}, {"???", "Game"}, {"con", "con_"}, {"Com7.Tide", "Com7_.Tide"}, {"Com\xC2\xB2", "Com\xC2\xB2_"}, {"LPT\xC2\xB9.Tide", "LPT\xC2\xB9_.Tide"}, {"com\xC2\xB3", "com\xC2\xB3_"}, {"Com\xC2\xB4", "Com\xC2\xB4"}, {"Lpt0", "Lpt0"}, {"Console", "Console"}};
    for (const auto& [name, file] : names) JAGE_CHECK(b::app_file_name(name) == file && b::app_file_name(b::app_file_name(name)) == file);
    std::string longest(99, 'x');
    for (int i = 0; i < 99; ++i) longest += "\xC3\xBC";
    JAGE_CHECK(b::app_file_name(longest) == longest.substr(0, 199));  // 200 bytes end inside a character
    JAGE_CHECK(b::app_program_file("Tide", "windows") == "Tide.exe" && b::app_program_file("Tide", "linux") == "Tide" && b::app_program_file("Tide", "macos") == "Tide");
    JAGE_CHECK(b::app_program_file("Packs", "windows") == "Packs.exe" && b::app_program_file("Packs", "linux") == "Packs.bin" && b::app_program_file("", "linux") == "Game.bin");
}

// The settings that name a game: defaults, the rules of each field, one field set at a time; the minimum system of a Mach-O program.
JAGE_TEST(app, the_settings_that_name_a_game) {
    b::AppSettings s;
    std::string error;
    JAGE_CHECK(b::read_app_settings(parse("{}"), "Tide Line", s, error) && s.name == "Tide Line" && s.version == "1.0" && s.identifier == "com.tide-line.tide-line" && s.identifier_derived);
    JAGE_CHECK(s.category == "public.app-category.games" && s.copyright.empty() && s.icon.empty() && s.usage.empty());
    // a project's own desktop identifier is taken as it is
    JAGE_CHECK(b::read_app_settings(parse(R"({"player": {"application_identifiers": {"Standalone": "com.example.pilot"}}})"), "x", s, error) && s.identifier == "com.example.pilot" && !s.identifier_derived);
    j::Value settings = parse(R"({"player": {"product_name": "A/B: C"}})");
    JAGE_CHECK(b::set_app_setting(settings, "bundle_identifier", j::Value("com.example.river"), error) && b::set_app_setting(settings, "category", j::Value("strategy-games"), error) && b::set_app_setting(settings, "usage.microphone", j::Value("Voice"), error));
    JAGE_CHECK(b::read_app_settings(settings, "x", s, error) && s.identifier == "com.example.river" && s.category == "public.app-category.strategy-games" && s.usage.size() == 1 && b::app_file_name(s.name) == "AB C");
    const std::string before = j::write(settings);
    JAGE_CHECK(!b::set_app_setting(settings, "bundle_identifier", j::Value("not an identifier"), error) && error.find("reverse DNS") != std::string::npos);
    JAGE_CHECK(!b::set_app_setting(settings, "bundle_identifier", j::Value("io.jage.engine"), error) && error.find("reserved") != std::string::npos);
    JAGE_CHECK(!b::set_app_setting(settings, "bundle_identifier", j::Value("IO.Jage.Engine.Sub"), error) && error.find("reserved") != std::string::npos);
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player": {"application_identifiers": {"Standalone": "io.jage.engine"}}})"), "x", s, error) && error.find("reserved") != std::string::npos);
    JAGE_CHECK(b::read_app_settings(parse(R"({"player": {"bundle_identifier": "de.silentfuture.jage-test.sample"}})"), "x", s, error) && s.identifier == "de.silentfuture.jage-test.sample");
    JAGE_CHECK(!b::set_app_setting(settings, "usage.bluetooth", j::Value("x"), error) && !b::set_app_setting(settings, "version", j::Value(1.5), error) && !b::set_app_setting(settings, "icon", j::Value("../icon.png"), error) && j::write(settings) == before);
    JAGE_CHECK(b::set_app_setting(settings, "usage.microphone", j::Value(""), error) && settings.find("player")->find("usage") == nullptr);
    // LC_BUILD_VERSION of a 64-bit Mach-O program: macOS 15.0
    std::vector<std::uint8_t> macho(56, 0);
    const auto put = [&](std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) macho[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); };
    put(0, 0xfeedfacf);
    put(16, 1);
    put(32, 0x32);
    put(36, 24);
    put(40, 1);
    put(44, 0x000f0000);
    JAGE_CHECK(b::is_macho(macho) && b::macho_minimum_system(macho) == "15.0" && b::macho_minimum_system(std::vector<std::uint8_t>(8, 0x5a)).empty());
}

// Verified code copies record their origin manifest and prune only dead siblings (deleted build or replaced build id), never live or unmarked ones.
JAGE_TEST(app, verified_copies_record_origin_and_prune_only_dead_builds) {
    const jage::test::TempDir dir_tmp("build-verified-prune", false);
    const std::string& dir = dir_tmp.path();
    const std::string cache_root = p::join(dir, "user-cache");
    std::string saved_cache;
    const bool had_cache = p::get_env("JAGE_USER_CACHE_DIR", saved_cache);
    JAGE_CHECK(p::set_env("JAGE_USER_CACHE_DIR", cache_root));
    struct Restore {
        bool had;
        std::string saved;
        ~Restore() {
            if (had) (void)p::set_env("JAGE_USER_CACHE_DIR", saved);
            else (void)p::unset_env("JAGE_USER_CACHE_DIR");
        }
    } restore{had_cache, saved_cache};

    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    const std::string game_dll = p::join(dir, "Game.dll");
    JAGE_CHECK(p::write_text(game_dll, "verified game assembly bytes"));
    const std::string out_a = p::join(dir, "out-a");
    const std::string out_b = p::join(dir, "out-b");
    const std::string out_c = p::join(dir, "out-c");
    const b::BuildResult ra = build(project, runtime, out_a, {game_dll}, true);
    JAGE_CHECK(p::write_text(p::join(project, "assets/extra.txt"), "variant-b"));
    const b::BuildResult rb = build(project, runtime, out_b, {game_dll}, true);
    JAGE_CHECK(p::write_text(p::join(project, "assets/extra.txt"), "variant-c1"));
    const b::BuildResult rc1 = build(project, runtime, out_c, {game_dll}, true);
    JAGE_CHECK(ra.build_id.substr(0, 16) != rb.build_id.substr(0, 16) && rb.build_id.substr(0, 16) != rc1.build_id.substr(0, 16));

    const std::string verified_root = p::join(p::join(cache_root, "jage"), "verified");
    const std::string dir_a = p::join(verified_root, ra.build_id.substr(0, 16));
    const std::string dir_b = p::join(verified_root, rb.build_id.substr(0, 16));
    const std::string dir_c1 = p::join(verified_root, rc1.build_id.substr(0, 16));
    const std::string legacy = p::join(verified_root, "deadbeef00000000");
    JAGE_CHECK(p::create_directories(legacy) && p::write_text(p::join(legacy, "keep.txt"), "legacy"));

    auto open_it = [&](const std::string& out, const std::string& tag) {
        b::Content c;
        b::GameSetup setup;
        std::string err;
        const bool ok = c.open_game(out, b::trusted_manifest_key(), p::join(dir, "state-" + tag), setup, err);
        if (!ok) std::printf("open_game(%s) failed: %s\n", tag.c_str(), err.c_str());
        JAGE_CHECK(ok);
    };

    open_it(out_a, "a");
    std::string origin_a;
    JAGE_CHECK(p::is_directory(dir_a) && p::read_text(p::join(dir_a, ".origin"), origin_a) && origin_a.find("manifest.json") != std::string::npos);

    // Keep an old-build Content alive across an in-place rebuild of out_c so its .hold-*.lock protects dir_c1.
    auto c_old = std::make_unique<b::Content>();
    {
        b::GameSetup setup;
        std::string err;
        JAGE_CHECK(c_old->open_game(out_c, b::trusted_manifest_key(), p::join(dir, "state-c1"), setup, err));
    }
    open_it(out_b, "b1");
    // All three live builds and the unmarked legacy folder stay.
    JAGE_CHECK(p::is_directory(dir_a) && p::is_directory(dir_b) && p::is_directory(dir_c1) && p::is_directory(legacy));

    // Delete out_a on disk and rebuild out_c in place with a new build id while c_old is still open.
    JAGE_CHECK(p::remove_directory(out_a));
    JAGE_CHECK(p::write_text(p::join(project, "assets/extra.txt"), "variant-c2"));
    const b::BuildResult rc2 = build(project, runtime, out_c, {game_dll}, true);
    JAGE_CHECK(rc2.build_id.substr(0, 16) != rc1.build_id.substr(0, 16));

    // Default 1-hour grace window keeps both recently dead dir_a and locked dir_c1 (protects momentary re-export).
    open_it(out_b, "b2");
    JAGE_CHECK(p::is_directory(dir_a) && p::is_directory(dir_c1) && p::is_directory(dir_b) && p::is_directory(legacy));

    // Past the age window, unlocked dead dir_a is pruned while live-locked dir_c1 stays untouched.
    JAGE_CHECK(b::prune_dead_verified_copies(verified_root, rb.build_id.substr(0, 16), 0) == 1);
    JAGE_CHECK(!p::exists(dir_a) && p::is_directory(dir_c1) && p::is_directory(dir_b) && p::is_directory(legacy));

    // Once the old-build player exits and releases its hold lock, dead dir_c1 is pruned too; live dir_b and legacy stay.
    c_old.reset();
    JAGE_CHECK(b::prune_dead_verified_copies(verified_root, rb.build_id.substr(0, 16), 0) == 1);
    JAGE_CHECK(!p::exists(dir_c1) && p::is_directory(dir_b) && p::is_directory(legacy));
}

// Apple bundles (macOS client) refuse player.version values that are not 1 to 3 dot-separated non-negative integers; servers and non-Apple targets keep free text.
JAGE_TEST(app, apple_bundles_refuse_invalid_player_version_and_other_targets_allow_free_text) {
    const jage::test::TempDir dir_tmp_28("build-apple-version", false);
    const std::string& dir = dir_tmp_28.path();
    const std::string runtime = make_macos_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    std::string error;
    const auto set_version = [&](std::string_view v) {
        jage::scene::Project pr;
        JAGE_CHECK(pr.open(project, error) && b::set_app_setting(pr.settings(), "version", j::Value(std::string(v)), error) && pr.save(error));
    };
    b::BuildOptions o;
    o.project = project;
    o.platform = "macos";
    o.runtime = runtime;
    b::BuildResult r;
    JAGE_CHECK(!b::valid_apple_version(""));
    for (const char* bad : {"1.0-beta", "2.3.4.5", "v1.0", "-1.0", "1.", ".1", "1..2", "1.0 ", "1.0+abc"}) {
        set_version(bad);
        o.out = p::join(dir, "bad-mac");
        JAGE_CHECK(!listed_build(o, r, error) && error.find("player.version") != std::string::npos && error.find("one to three non-negative integers") != std::string::npos);
    }
    for (const char* good : {"0", "1", "1.0", "0.1.0", "1.2.3", "10.20.30"}) {
        set_version(good);
        o.out = p::join(dir, "good-mac");
        JAGE_CHECK(listed_build(o, r, error));
    }
    // a macOS dedicated server and non-Apple targets write no Apple bundle and keep free-text versions
    set_version("1.0-beta");
    o.server = true;
    o.out = p::join(dir, "server-beta");
    JAGE_CHECK(listed_build(o, r, error));
    const std::string linux_rt = make_runtime(p::join(dir, "runtime-linux"));
    JAGE_CHECK(p::create_directories(p::join(linux_rt, "shaders")) && p::write_text(p::join(linux_rt, "runtime.json"), "{\"platform\": \"linux\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"graphics\": \"none\"}\n") &&
               p::write_text(p::join(linux_rt, "shaders/a.slang"), "// a\n") &&
               p::write_text(p::join(linux_rt, "runtime-notices.json"), R"({"version":1,"platform":"linux","entries":[{"name":"Fixture","feature":"","text":"fixture licence\n"}]})"));
    o.server = false;
    o.platform = "linux";
    o.runtime = linux_rt;
    o.out = p::join(dir, "linux-beta");
    JAGE_CHECK(listed_build(o, r, error));
    (void)p::remove_directory(dir);
}

// Without settings.player.version, every packager and build manifest uses core::kDefaultProductVersion ("1.0"), matching Application.Version.
JAGE_TEST(app, a_project_without_a_player_version_uses_the_shared_default_everywhere) {
    const jage::test::TempDir dir_tmp_29("build-default-version", false);
    const std::string& dir = dir_tmp_29.path();
    const std::string runtime = make_macos_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    std::string error;
    b::BuildOptions o;
    o.project = project;
    o.platform = "macos";
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    b::BuildResult r;
    JAGE_CHECK(listed_build(o, r, error));
    std::string manifest_text, plist;
    JAGE_CHECK(p::read_text(p::join(r.layout, "manifest.json"), manifest_text));
    const j::Value manifest = parse(manifest_text);
    const j::Value* identity = manifest.find("identity");
    JAGE_CHECK(identity != nullptr && identity->find("version") != nullptr && identity->find("version")->as_string() == jage::core::kDefaultProductVersion);
    JAGE_CHECK(p::read_text(p::join(r.app, "Contents/Info.plist"), plist));
    JAGE_CHECK(has(plist, "CFBundleShortVersionString", "<string>" + std::string(jage::core::kDefaultProductVersion) + "</string>"));
    o.server = true;
    o.out = p::join(dir, "server");
    b::BuildResult sr;
    JAGE_CHECK(listed_build(o, sr, error));
    JAGE_CHECK(p::read_text(p::join(sr.layout, "manifest.json"), manifest_text));
    const j::Value server_manifest = parse(manifest_text);
    const j::Value* server_id = server_manifest.find("identity");
    JAGE_CHECK(server_id != nullptr && server_id->find("version") != nullptr && server_id->find("version")->as_string() == jage::core::kDefaultProductVersion);
    b::AppSettings app;
    JAGE_CHECK(b::read_app_settings(parse("{}"), "NoVersion", app, error) && app.version == jage::core::kDefaultProductVersion);
    JAGE_CHECK(b::app_settings_json(app).find("version")->as_string() == jage::core::kDefaultProductVersion);
    b::android::ApkSettings apk;
    JAGE_CHECK(b::android::read_apk_settings(parse("{}"), app, 1, false, apk, error) && apk.version_name == jage::core::kDefaultProductVersion);
    JAGE_CHECK(b::android::manifest_xml(apk).find("android:versionName=\"" + std::string(jage::core::kDefaultProductVersion) + "\"") != std::string::npos);
    b::ios::Bundle ios_bundle;
    ios_bundle.app = app;
    ios_bundle.executable = "NoVersion";
    ios_bundle.bundle_id = "com.noversion.noversion";
    ios_bundle.build_id = "0123456789abcdef";
    ios_bundle.sequence = 1;
    ios_bundle.variant = b::ios::Variant::Device;
    JAGE_CHECK(has(b::ios::info_plist(ios_bundle), "CFBundleShortVersionString", "<string>" + std::string(jage::core::kDefaultProductVersion) + "</string>"));
    const auto has_version_warning = [](const b::BuildResult& res) {
        return std::any_of(res.warnings.begin(), res.warnings.end(), [](const std::string& w) {
            return w.find("settings.player.version") != std::string::npos && w.find(std::string(jage::core::kDefaultProductVersion)) != std::string::npos;
        });
    };
    JAGE_CHECK(!has_version_warning(r));
    b::SigningKey release_key;
    release_key.seed.fill(7);
    std::string release_seed;
    for (int i = 0; i < 32; ++i) release_seed += "07";
    const std::string keyed_runtime = make_macos_runtime(p::join(dir, "runtime-release"));
    JAGE_CHECK(p::write_text(p::join(keyed_runtime, "runtime.json"), "{\"platform\": \"macos\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"manifest_key\": \"" + release_key.public_hex() + "\"}\n"));
    b::BuildOptions rel;
    rel.project = project;
    rel.platform = "macos";
    rel.out = p::join(dir, "release-unset");
    rel.runtime = keyed_runtime;
    rel.signing_key = release_seed;
    rel.release = true;
    b::BuildResult rel_unset;
    JAGE_CHECK(listed_build(rel, rel_unset, error) && has_version_warning(rel_unset));
    jage::scene::Project set_ver;
    JAGE_CHECK(set_ver.open(project, error) && b::set_app_setting(set_ver.settings(), "version", j::Value("2.0"), error) && set_ver.save(error));
    rel.out = p::join(dir, "release-set");
    b::BuildResult rel_set;
    JAGE_CHECK(listed_build(rel, rel_set, error) && !has_version_warning(rel_set));
    (void)p::remove_directory(dir);
}

// Bug: a build that could not read a file stopped with "cannot read" and its path, and nobody could tell why.
JAGE_TEST(extras, a_file_the_build_cannot_read_is_named_with_the_systems_reason) {
    const jage::test::TempDir tmp("build-unread", false);
    b::BuildOptions o;
    o.project = make_project(p::join(tmp.path(), "project"));
    o.platform = "macos";
    o.out = p::join(tmp.path(), "out");
    o.runtime = make_macos_runtime(p::join(tmp.path(), "runtime"));
    const std::string extra = p::join(o.project, "layout-extras/README.txt"), library = p::join(o.runtime, "libextra.dylib");
    JAGE_CHECK(p::create_directories(p::join(o.project, "layout-extras")) && p::write_text(extra, "read me"));
    // one file the build reads whole, and one it opens to look for code that must not ship
    for (const std::string& file : {extra, library}) {
        b::BuildResult r;
        std::string error;
        std::vector<std::uint8_t> probe;
        JAGE_CHECK(p::set_file_mode(file, 0));
        if (p::read_file(file, probe)) {
            std::printf("    this account reads a file without permissions (root, or Windows): no file the build cannot read is reachable here\n");
        } else {
            const bool built = listed_build(o, r, error);
            std::printf("    %s\n", error.c_str());
            JAGE_CHECK(!built && error.starts_with("cannot read ") && error.find(p::file_name(file)) != std::string::npos && error.ends_with(": Permission denied (errno 13)"));
        }
        JAGE_CHECK(p::set_file_mode(file, 0644));
    }
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(listed_build(o, r, error));
    (void)p::remove_directory(tmp.path());
}

// Bug (F-035): a file put into --out vanished without a word. layout-extras ships such files; a stranger is removed and named.
JAGE_TEST(extras, layout_extras_are_copied_and_a_stranger_is_named) {
    const jage::test::TempDir dir_tmp_30("build-extras", false);
    const std::string& dir = dir_tmp_30.path();
    const std::string runtime = make_macos_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "layout-extras/docs")) && p::write_text(p::join(project, "layout-extras/README.txt"), "read me") && p::write_text(p::join(project, "layout-extras/docs/start.command"), "#!/bin/sh\nset -eu\n"));
    b::BuildOptions o;
    o.project = project;
    o.platform = "macos";
    o.out = p::join(dir, "out");
    o.runtime = runtime;
    b::BuildResult r;
    std::string error, text;
    JAGE_CHECK(listed_build(o, r, error) && (r.extras == std::vector<std::string>{"README.txt", "docs/start.command"}));
    // beside the bundle, outside the signed manifest
    JAGE_CHECK(p::read_text(p::join(o.out, "README.txt"), text) && text == "read me" && p::exists(p::join(o.out, "docs/start.command")) && p::exists(p::join(o.out, "BuildTest.app/Contents/Info.plist")));
    JAGE_CHECK(std::none_of(r.files.begin(), r.files.end(), [](const b::BuildFile& f) { return f.path.find("README") != std::string::npos; }));
    // Bug: a folder that could not be read to its end was missing from the build, or from the index a patch is made of, and nothing said so
    static std::string_view cut;
    const auto cut_at = [](std::string_view at) { return at.ends_with(cut); };
    for (const std::string_view folder : {"/layout-extras", "/project/scenes/main", "/runtime"}) {
        cut = folder;
        error.clear();
        p::detail::set_listing_fault(cut_at);
        const bool built = listed_build(o, r, error);
        p::detail::set_listing_fault(nullptr);
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(!built && error.find(folder) != std::string::npos && error.find(" to its end") != std::string::npos && p::exists(p::join(o.out, "docs/start.command")));
    }
    b::ChunkIndex index;
    cut = "/out";
    p::detail::set_listing_fault(cut_at);
    const bool indexed = b::index_build(o.out, 0, index, error);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!indexed && error.find("/out to its end") != std::string::npos && b::index_build(o.out, 0, index, error));
    JAGE_CHECK(p::write_text(p::join(o.out, "stranger.txt"), "mine") && p::create_directories(p::join(o.out, "notes")) && p::write_text(p::join(o.out, "notes/list.txt"), "mine"));
    JAGE_CHECK(listed_build(o, r, error) && (r.removed == std::vector<std::string>{"notes/list.txt", "stranger.txt"}) && !p::exists(p::join(o.out, "notes")) && p::exists(p::join(o.out, "README.txt")));
    JAGE_CHECK(std::any_of(r.warnings.begin(), r.warnings.end(), [](const std::string& w) { return w.find("removed 2 files of no build") != std::string::npos && w.find("stranger.txt") != std::string::npos && w.find("layout-extras") != std::string::npos; }));
    // what the build before wrote and this one does not goes without a warning: the bundle under its earlier name
    jage::scene::Project settings;
    JAGE_CHECK(settings.open(project, error) && b::set_app_setting(settings.settings(), "product_name", j::Value("Renamed"), error) && settings.save(error));
    JAGE_CHECK(listed_build(o, r, error) && r.removed.empty() && !p::exists(p::join(o.out, "BuildTest.app")) && p::exists(p::join(o.out, "Renamed.app/Contents/Resources/manifest.json")) && p::exists(p::join(o.out, "README.txt")));
    // a server build is a plain folder: the extras sit beside the player, and one named like a file of the build is refused
    o.server = true;
    o.out = p::join(dir, "server");
    JAGE_CHECK(listed_build(o, r, error) && p::exists(p::join(o.out, "README.txt")) && p::exists(p::join(o.out, "Renamed")));
    JAGE_CHECK(p::write_text(p::join(project, "layout-extras/player.json"), "{}") && !listed_build(o, r, error) && error.find("layout-extras/player.json is a file the build writes itself") != std::string::npos);
    // bug: a folder with another project's bundle counted as an earlier build and was emptied; it is refused and keeps every file
    const std::string other = p::join(dir, "other"), shared = p::join(dir, "shared");
    JAGE_CHECK(jage::scene::Project::create(other, "Other", error));
    o.server = false;
    o.project = other;
    o.out = shared;
    JAGE_CHECK(listed_build(o, r, error) && p::write_text(p::join(shared, "notes.txt"), "mine"));
    o.project = project;
    JAGE_CHECK(!listed_build(o, r, error) && error.find("holds the macos build of Other: refusing to replace it") != std::string::npos);
    JAGE_CHECK(p::exists(p::join(shared, "Other.app/Contents/Resources/manifest.json")) && p::exists(p::join(shared, "Other.app/Contents/Info.plist")) && p::exists(p::join(shared, "notes.txt")) && !p::exists(p::join(shared, "Renamed.app")));
    (void)p::remove_directory(dir);
}

namespace {

// A macOS client build of a fresh test project into `out`, with its own stand-in runtime.
b::BuildOptions out_build(const std::string& dir, const std::string& out) {
    b::BuildOptions o;
    o.project = p::exists(p::join(dir, "project/project.json")) ? p::join(dir, "project") : make_project(p::join(dir, "project"));
    o.runtime = p::exists(p::join(dir, "runtime/runtime.json")) ? p::join(dir, "runtime") : make_macos_runtime(p::join(dir, "runtime"));
    o.platform = "macos";
    o.out = out;
    return o;
}

// The project's id as its project.json holds it, empty when it has none.
std::string id_of(const std::string& project) {
    std::string text;
    j::Value v;
    j::ParseError perr;
    const j::Value* id = p::read_text(p::join(project, "project.json"), text) && j::parse(text, v, perr) ? v.find("id") : nullptr;
    return id != nullptr ? id->as_string() : std::string();
}

std::string marker_text(std::string_view project, const std::string& id, std::string_view platform = "macos") {
    return R"({"format": "jage-build-folder", "project": ")" + std::string(project) + R"(", "platform": ")" + std::string(platform) + R"(", "id": ")" + id + "\"}";
}

// The marker a build left in `out` names this project, platform and a project id.
bool marked(const std::string& out, std::string_view project = "BuildTest", std::string_view platform = "macos") {
    std::string text;
    j::Value m;
    j::ParseError perr;
    if (!p::read_text(p::join(out, ".jage-build"), text) || !j::parse(text, m, perr)) return false;
    const j::Value* f = m.find("format");
    const j::Value* n = m.find("project");
    const j::Value* l = m.find("platform");
    const j::Value* d = m.find("id");
    return f != nullptr && f->as_string() == "jage-build-folder" && n != nullptr && n->as_string() == project && l != nullptr && l->as_string() == platform && d != nullptr && d->as_string().size() == 32;
}

// A folder that is no build: a web manifest at its top and a note beside it.
std::string foreign_folder(const std::string& dir) {
    JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(dir, "manifest.json"), R"({"name": "web app", "files": [{"path": "notes.txt"}]})") && p::write_text(p::join(dir, "notes.txt"), "mine"));
    return dir;
}

bool foreign_intact(const std::string& dir) {
    std::string text;
    return p::read_text(p::join(dir, "notes.txt"), text) && text == "mine" && p::read_text(p::join(dir, "manifest.json"), text) && text.find("web app") != std::string::npos;
}

}  // namespace

// Bug: an empty --out and one holding only dot files became a build without the marker; the second was refused.
JAGE_TEST(out_folder, an_empty_folder_and_one_of_dot_files_take_the_build_and_its_marker) {
    const jage::test::TempDir tmp("build-out-empty", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "empty"));
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(p::create_directories(o.out) && listed_build(o, r, error) && marked(o.out) && p::exists(p::join(o.out, "BuildTest.app/Contents/Resources/manifest.json")));
    o.out = p::join(tmp.path(), "dots");
    JAGE_CHECK(p::create_directories(o.out) && p::write_text(p::join(o.out, ".DS_Store"), "finder"));
    JAGE_CHECK(listed_build(o, r, error) && marked(o.out) && p::exists(p::join(o.out, ".DS_Store")) && r.removed.empty());
    o.out = p::join(tmp.path(), "new/folder");
    JAGE_CHECK(listed_build(o, r, error) && marked(o.out));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(o.out, ".jage-build"), text) && text.find(id_of(o.project)) != std::string::npos);
    // a build of this project from before the marker, alone in its folder, is its own and gets one
    JAGE_CHECK(p::remove_file(p::join(o.out, ".jage-build")) && listed_build(o, r, error) && marked(o.out) && r.removed.empty());
    (void)p::remove_directory(tmp.path());
}

// Bug (data loss): a folder holding this project's bundle beside other files counted as its earlier build and lost every other file.
JAGE_TEST(out_folder, a_desktop_holding_this_projects_bundle_and_other_files_is_refused) {
    const jage::test::TempDir tmp("build-out-desktop", false);
    const std::string desktop = p::join(tmp.path(), "Desktop");
    b::BuildOptions o = out_build(tmp.path(), desktop);
    b::BuildResult r;
    std::string error;
    // BuildTest.app on the desktop from a build before the marker, among the user's files
    JAGE_CHECK(listed_build(o, r, error) && p::remove_file(p::join(desktop, ".jage-build")) && p::remove_file(p::join(desktop, ".jage-build.lock")));
    JAGE_CHECK(p::write_text(p::join(desktop, "notes.txt"), "mine") && p::create_directories(p::join(desktop, "docs")) && p::write_text(p::join(desktop, "docs/plan.txt"), "mine") && p::write_text(p::join(desktop, ".DS_Store"), "finder"));
    JAGE_CHECK(!listed_build(o, r, error) && error.find(desktop) != std::string::npos && error.find("holds an earlier build of this project and files of no build: refusing to replace it (it holds docs/plan.txt, notes.txt)") != std::string::npos);
    std::string text;
    JAGE_CHECK(p::read_text(p::join(desktop, "notes.txt"), text) && text == "mine" && p::read_text(p::join(desktop, "docs/plan.txt"), text) && text == "mine");
    JAGE_CHECK(p::exists(p::join(desktop, "BuildTest.app/Contents/Resources/manifest.json")) && p::exists(p::join(desktop, "BuildTest.app/Contents/Info.plist")) && !p::exists(p::join(desktop, ".jage-build")));
    // the bundle alone beside dot files is that build
    JAGE_CHECK(p::remove_file(p::join(desktop, "notes.txt")) && p::remove_directory(p::join(desktop, "docs")) && listed_build(o, r, error) && marked(desktop) && r.removed.empty());
    (void)p::remove_directory(tmp.path());
}

// Bug (data loss): beside this project's build from before the marker, a user's file named like a layout-extras file counted as the build's and was overwritten.
JAGE_TEST(out_folder, a_users_file_named_like_an_extra_beside_an_earlier_build_is_refused) {
    const jage::test::TempDir tmp("build-out-extra", false);
    const std::string desktop = p::join(tmp.path(), "Desktop");
    b::BuildOptions o = out_build(tmp.path(), desktop);
    b::BuildResult r;
    std::string error, text;
    JAGE_CHECK(p::create_directories(p::join(o.project, "layout-extras")) && p::write_text(p::join(o.project, "layout-extras/README.txt"), "ours"));
    JAGE_CHECK(listed_build(o, r, error) && p::remove_file(p::join(desktop, ".jage-build")) && p::write_text(p::join(desktop, "README.txt"), "the user's"));
    JAGE_CHECK(!listed_build(o, r, error) && error.find("holds an earlier build of this project and files of no build: refusing to replace it (it holds README.txt)") != std::string::npos);
    JAGE_CHECK(p::read_text(p::join(desktop, "README.txt"), text) && text == "the user's" && !p::exists(p::join(desktop, ".jage-build")));
    // the extra with the bytes the build wrote is that build's
    JAGE_CHECK(p::write_text(p::join(desktop, "README.txt"), "ours") && listed_build(o, r, error) && marked(desktop));
    (void)p::remove_directory(tmp.path());
}

// Bug: a folder the build could not list counted as empty in its check, so an unreadable folder beside this project's earlier build was taken.
JAGE_TEST(out_folder, a_folder_holding_one_the_build_cannot_list_is_refused) {
    const jage::test::TempDir tmp("build-out-unlisted", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "earlier"));
    b::BuildResult r;
    std::string error, text;
    JAGE_CHECK(listed_build(o, r, error) && p::remove_file(p::join(o.out, ".jage-build")));
    const std::string closed = p::join(o.out, "private");
    JAGE_CHECK(p::create_directories(closed) && p::write_text(p::join(closed, "diary.txt"), "mine") && p::set_file_mode(closed, 0));
    if (std::vector<p::FileInfo> probe; p::list_directory(closed, probe)) {
        std::printf("    this account lists a folder without permissions (root, or Windows): no folder the build cannot list is reachable here\n");
    } else {
        JAGE_CHECK(!listed_build(o, r, error) && error.find(o.out) != std::string::npos && error.find(" holds the folder private, which cannot be listed: refusing to replace a folder the build cannot read") != std::string::npos);
        JAGE_CHECK(!p::exists(p::join(o.out, ".jage-build")));
    }
    JAGE_CHECK(p::set_file_mode(closed, 0755) && p::read_text(p::join(closed, "diary.txt"), text) && text == "mine");
    (void)p::remove_directory(tmp.path());
}

// Bug (data loss): two builds into one folder at once; the later one replaced the marker and removed the other's files.
JAGE_TEST(out_folder, a_second_build_into_the_folder_while_one_runs_is_refused) {
    const jage::test::TempDir tmp("build-out-twice", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "out"));
    b::BuildResult r;
    std::string error;
    // the folder's lock held by another build: refused before anything is built, the folder as it was
    JAGE_CHECK(listed_build(o, r, error) && marked(o.out));
    p::FileLock other_build;
    JAGE_CHECK(other_build.acquire(p::join(o.out, ".jage-build.lock")));
    JAGE_CHECK(p::write_text(p::join(o.out, "stray.txt"), "x") && !listed_build(o, r, error) && error.find("another build is writing into " + o.out) != std::string::npos && p::exists(p::join(o.out, "stray.txt")));
    other_build.release();
    JAGE_CHECK(listed_build(o, r, error) && (r.removed == std::vector<std::string>{"stray.txt"}));
    // another project builds into a new folder while this build is under way: this one is refused at the write, the other's build stays
    const std::string other = p::join(tmp.path(), "other");
    JAGE_CHECK(jage::scene::Project::create(other, "Other", error));
    list_sources(other);
    o.out = p::join(tmp.path(), "shared");
    p::ProcessResult second;
    bool started = false;
    o.stage_ended = [&](std::string_view, double) {
        if (started) return;
        started = true;
        const std::vector<std::string_view> args{"build", other, "--platform", "macos", "--out", o.out, "--runtime", o.runtime};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, second) && second.exit_code == 0);
    };
    JAGE_CHECK(!listed_build(o, r, error) && started && error.find("holds the macos build of Other: refusing to replace it") != std::string::npos);
    JAGE_CHECK(marked(o.out, "Other") && p::exists(p::join(o.out, "Other.app/Contents/Resources/manifest.json")) && !p::exists(p::join(o.out, "BuildTest.app")));
    // a foreign build appears without a lock in a new folder while this build runs: refused at the write, the lock file it made stays, so no two builds ever hold it
    o.out = p::join(tmp.path(), "appeared");
    started = false;
    o.stage_ended = [&](std::string_view, double) {
        if (started) return;
        started = true;
        JAGE_CHECK(p::create_directories(o.out) && p::write_text(p::join(o.out, ".jage-build"), marker_text("Other", id_of(other))) && p::write_text(p::join(o.out, "game.bin"), "theirs"));
    };
    JAGE_CHECK(!listed_build(o, r, error) && started && error.find("holds the macos build of Other: refusing to replace it") != std::string::npos);
    JAGE_CHECK(p::exists(p::join(o.out, ".jage-build.lock")) && p::exists(p::join(o.out, "game.bin")) && marked(o.out, "Other"));
    // this project builds into its own folder while that build holds it: the second build is refused and the first ends whole
    o.out = p::join(tmp.path(), "out");
    started = false;
    o.stage_ended = [&](std::string_view, double) {
        if (started) return;
        started = true;
        const std::vector<std::string_view> args{"build", o.project, "--platform", "macos", "--out", o.out, "--runtime", o.runtime};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, second) && second.exit_code != 0 && (second.stdout_text + second.stderr_text).find("another build is writing into") != std::string::npos);
    };
    JAGE_CHECK(listed_build(o, r, error) && started && marked(o.out) && p::exists(p::join(o.out, "BuildTest.app/Contents/Resources/manifest.json")));
    (void)p::remove_directory(tmp.path());
}

// Bug: a build of three minutes said nothing until its end, which a person at a terminal takes for a hang.
JAGE_TEST(out_folder, a_build_at_a_terminal_names_its_stages_and_never_stays_silent) {
    std::FILE* out = std::tmpfile();
    JAGE_CHECK(out != nullptr);
    if (out == nullptr) return;
    {
        b::BuildTalk talk(out, 0.05);
        talk.ended("scan", 1.2);
        talk.ended("a_stage_nobody_named", 2.0);
        jage::core::Work work("Compile the shaders");
        work.step({}, 2, 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    std::string said;
    std::rewind(out);
    for (int c = std::fgetc(out); c != EOF; c = std::fgetc(out)) said += static_cast<char>(c);
    std::fclose(out);
    JAGE_CHECK(said.starts_with("  read the project ") && said.find("   1.2 s\n") != std::string::npos && said.find("  a_stage_nobody_named ") != std::string::npos);
    JAGE_CHECK(said.find("  still building, ") != std::string::npos && said.find(" s so far, Compile the shaders, 2 of 5\n") != std::string::npos);
    // a pipe is no terminal: what a script reads stays as it was
    const jage::test::TempDir tmp("build-talk", false);
    const b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "out"));
    list_sources(o.project);
    p::ProcessResult ran;
    const std::vector<std::string_view> args{"build", o.project, "--platform", "macos", "--out", o.out, "--runtime", o.runtime};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, ran) && ran.exit_code == 0 && ran.stdout_text.find("read the project") == std::string::npos && ran.stdout_text.find("still building") == std::string::npos);
}

// Bug: a folder carrying the marker of this build was refused; one with another project's marker is refused and loses nothing.
JAGE_TEST(out_folder, a_folder_with_the_marker_is_the_builds_and_a_stray_file_in_it_is_named) {
    const jage::test::TempDir tmp("build-out-marker", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "marked"));
    b::BuildResult r;
    std::string error;
    const std::string id = id_of(o.project);
    JAGE_CHECK(id.size() == 32 && p::create_directories(o.out) && p::write_text(p::join(o.out, ".jage-build"), marker_text("BuildTest", id)) && p::write_text(p::join(o.out, "stray.txt"), "x"));
    JAGE_CHECK(listed_build(o, r, error) && (r.removed == std::vector<std::string>{"stray.txt"}) && !p::exists(p::join(o.out, "stray.txt")) && marked(o.out));
    o.out = p::join(tmp.path(), "theirs");
    JAGE_CHECK(p::create_directories(o.out) && p::write_text(p::join(o.out, ".jage-build"), marker_text("Other", std::string(32, '1'))) && p::write_text(p::join(o.out, "game.bin"), "theirs"));
    JAGE_CHECK(!listed_build(o, r, error) && error.find(o.out) != std::string::npos && error.find("holds the macos build of Other: refusing to replace it") != std::string::npos);
    JAGE_CHECK(p::exists(p::join(o.out, "game.bin")) && marked(o.out, "Other") && !p::exists(p::join(o.out, "BuildTest.app")));
    // another project of the same name builds elsewhere
    o.out = p::join(tmp.path(), "namesake");
    JAGE_CHECK(p::create_directories(o.out) && p::write_text(p::join(o.out, ".jage-build"), marker_text("BuildTest", std::string(32, '0'))) && p::write_text(p::join(o.out, "game.bin"), "theirs"));
    JAGE_CHECK(!listed_build(o, r, error) && error.find("holds the macos build of BuildTest, another project of that name: refusing to replace it") != std::string::npos && p::exists(p::join(o.out, "game.bin")));
    (void)p::remove_directory(tmp.path());
}

// Bug: the marker named the project folder, so a moved or copied project was refused its own build folder (cli.first_game, build.player).
JAGE_TEST(out_folder, a_moved_or_copied_project_rebuilds_into_its_folder_and_another_project_is_refused) {
    const jage::test::TempDir tmp("build-out-moved", false);
    b::BuildOptions o = out_build(tmp.path(), "");
    b::BuildResult r;
    std::string error;
    o.out = p::join(o.project, "builds/macos");
    JAGE_CHECK(listed_build(o, r, error) && marked(o.out));
    // moved: the same project rebuilds into the build folder it carries
    const std::string moved = p::join(tmp.path(), "elsewhere/Moved Game");
    JAGE_CHECK(p::create_directories(p::parent_path(moved)) && p::rename(o.project, moved));
    o.project = moved;
    o.out = p::join(moved, "builds/macos");
    const bool rebuilt = listed_build(o, r, error);
    jage::test::check(rebuilt && marked(o.out), error.c_str());
    // copied with its build folder: the copy rebuilds into its own
    const std::string copy = p::join(tmp.path(), "copy");
    copy_checkout(moved, copy);
    o.project = copy;
    o.out = p::join(copy, "builds/macos");
    const bool copied = listed_build(o, r, error);
    jage::test::check(copied && marked(o.out) && id_of(copy) == id_of(moved), error.c_str());
    // a different project, and another project of the same name, into that folder: refused, the build stays whole
    const std::string other = p::join(tmp.path(), "other");
    JAGE_CHECK(jage::scene::Project::create(other, "Other", error));
    list_sources(other);
    o.project = other;
    JAGE_CHECK(!listed_build(o, r, error) && error.find("holds the macos build of BuildTest: refusing to replace it") != std::string::npos);
    o.project = make_project(p::join(tmp.path(), "twin"));
    JAGE_CHECK(!listed_build(o, r, error) && error.find("holds the macos build of BuildTest, another project of that name: refusing to replace it") != std::string::npos);
    JAGE_CHECK(marked(o.out) && p::exists(p::join(o.out, "BuildTest.app/Contents/Resources/manifest.json")) && !p::exists(p::join(o.out, "Other.app")));
    (void)p::remove_directory(tmp.path());
}

// A project from before the id gets one at its first build, written once; an editor's save of the project opened before keeps it.
JAGE_TEST(out_folder, a_project_without_an_id_gets_one_at_its_first_build_and_keeps_it) {
    const jage::test::TempDir tmp("build-out-id", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "out"));
    b::BuildResult r;
    std::string error, text;
    j::Value v;
    j::ParseError perr;
    const std::string file = p::join(o.project, "project.json");
    JAGE_CHECK(p::read_text(file, text) && j::parse(text, v, perr));
    v.erase("id");
    JAGE_CHECK(p::write_text(file, j::write(v) + "\n") && id_of(o.project).empty());
    jage::scene::Project open_before;
    JAGE_CHECK(open_before.open(o.project, error) && open_before.id().empty());
    JAGE_CHECK(listed_build(o, r, error) && marked(o.out));
    const std::string id = id_of(o.project);
    std::string saved, after;
    JAGE_CHECK(id.size() == 32 && open_before.save(error) && id_of(o.project) == id && p::read_text(file, saved));
    // written once: the next build leaves project.json as it is
    JAGE_CHECK(listed_build(o, r, error) && p::read_text(file, after) && after == saved && p::read_text(p::join(o.out, ".jage-build"), text) && text.find(id) != std::string::npos);
    // a marker from before the id, beside this project's build alone, counts as none and is renewed
    JAGE_CHECK(p::write_text(p::join(o.out, ".jage-build"), R"({"format": "jage-build-folder", "project": "BuildTest", "platform": "macos", "folder": ")" + std::string(64, 'a') + "\"}"));
    const bool renewed = listed_build(o, r, error);
    jage::test::check(renewed && p::read_text(p::join(o.out, ".jage-build"), text) && text.find(id) != std::string::npos && text.find("\"folder\"") == std::string::npos, error.c_str());
    (void)p::remove_directory(tmp.path());
}

// Bug: a build of a project without an id failed at once while another writer (an editor save, jage package) held the project lock.
JAGE_TEST(out_folder, a_build_waits_for_the_project_lock_to_give_the_project_its_id) {
    const jage::test::TempDir tmp("build-out-id-wait", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "out"));
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(project_id(o.project, true).empty());
    list_sources(o.project);
    std::atomic<bool> held{false};
    std::thread writer([&] {
        jage::scene::ProjectLock save;
        std::string why;
        JAGE_CHECK(save.acquire(o.project, "a save of project.json", why));
        held = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        save.release();
    });
    while (!held) std::this_thread::yield();
    const bool built = b::build_project(o, r, error);
    writer.join();
    jage::test::check(built && project_id(o.project).size() == 32 && marked(o.out), error.c_str());
    (void)p::remove_directory(tmp.path());
}

// Bug (data loss): any folder with a manifest.json at its top counted as an earlier build and lost every file the build did not list.
JAGE_TEST(out_folder, a_foreign_folder_is_refused_naming_it_and_keeps_every_file) {
    const jage::test::TempDir tmp("build-out-foreign", false);
    b::BuildOptions o = out_build(tmp.path(), foreign_folder(p::join(tmp.path(), "site")));
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!listed_build(o, r, error) && error.find(o.out) != std::string::npos && error.find("holds files and no earlier build of this project") != std::string::npos && error.find("manifest.json, notes.txt") != std::string::npos);
    JAGE_CHECK(foreign_intact(o.out) && !p::exists(p::join(o.out, ".jage-build")) && !p::exists(p::join(o.out, "BuildTest.app")));
    o.out = p::join(tmp.path(), "plain");
    JAGE_CHECK(p::create_directories(o.out) && p::write_text(p::join(o.out, "notes.txt"), "mine"));
    JAGE_CHECK(!listed_build(o, r, error) && error.find("holds files and no earlier build of this project") != std::string::npos && p::exists(p::join(o.out, "notes.txt")));
    (void)p::remove_directory(tmp.path());
}

// Bug: --out at the home folder was guarded by nothing; it and a folder holding it are refused.
JAGE_TEST(out_folder, the_home_folder_is_refused) {
    const jage::test::TempDir tmp("build-out-home", false);
    const std::string home = p::join(tmp.path(), "users/home");
    b::BuildOptions o = out_build(tmp.path(), home);
    JAGE_CHECK(p::create_directories(home));
    std::string had_home, had_profile;
    const bool home_set = p::get_env("HOME", had_home), profile_set = p::get_env("USERPROFILE", had_profile);
    JAGE_CHECK(p::set_env("HOME", home) && p::set_env("USERPROFILE", home));
    b::BuildResult r;
    std::string error, nested_error;
    const bool built = listed_build(o, r, error);
    o.out = p::join(tmp.path(), "users");
    const bool nested = listed_build(o, r, nested_error);
    JAGE_CHECK(home_set ? p::set_env("HOME", had_home) : p::unset_env("HOME"));
    JAGE_CHECK(profile_set ? p::set_env("USERPROFILE", had_profile) : p::unset_env("USERPROFILE"));
    JAGE_CHECK(!built && error.find("is the home folder") != std::string::npos && error.find(home) != std::string::npos);
    JAGE_CHECK(!nested && nested_error.find("is the home folder") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(home, "BuildTest.app")) && !p::exists(p::join(home, ".jage-build")));
    (void)p::remove_directory(tmp.path());
}

// Bug (data loss): --out a link to a foreign folder emptied it, and a link inside --out was followed and the folder it leads to emptied.
JAGE_TEST(out_folder, a_link_to_a_foreign_folder_is_refused_and_a_link_inside_goes_as_itself) {
    const jage::test::TempDir tmp("build-out-link", false);
    const std::string site = foreign_folder(p::join(tmp.path(), "site"));
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "link"));
    JAGE_CHECK(p::create_directory_link(site, o.out));
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!listed_build(o, r, error) && error.find(o.out + " (") != std::string::npos && error.find("holds files and no earlier build of this project") != std::string::npos);
    JAGE_CHECK(foreign_intact(site) && !p::exists(p::join(site, ".jage-build")) && p::is_link(o.out));
    o.out = p::join(tmp.path(), "out");
    JAGE_CHECK(listed_build(o, r, error) && p::create_directory_link(site, p::join(o.out, "shared")));
    JAGE_CHECK(listed_build(o, r, error) && (r.removed == std::vector<std::string>{"shared"}) && !p::exists(p::join(o.out, "shared")) && foreign_intact(site));
    // a link whose target is gone is still in the folder: it goes as itself from the build's folder and makes any other folder foreign
    const std::string gone = p::join(tmp.path(), "gone");
    JAGE_CHECK(p::create_directories(gone) && p::create_directory_link(gone, p::join(o.out, "dangling")) && p::remove_directory(gone));
    JAGE_CHECK(listed_build(o, r, error) && (r.removed == std::vector<std::string>{"dangling"}) && !p::is_link(p::join(o.out, "dangling")));
    o.out = p::join(tmp.path(), "held");
    JAGE_CHECK(p::create_directories(o.out) && p::create_directories(gone) && p::create_directory_link(gone, p::join(o.out, "dangling")) && p::remove_directory(gone));
    JAGE_CHECK(!listed_build(o, r, error) && error.find("holds files and no earlier build of this project: refusing to replace it (it holds dangling)") != std::string::npos && p::is_link(p::join(o.out, "dangling")));
    (void)p::remove_directory(tmp.path());
}

namespace {
struct Swap {
    std::string out, site;
    bool done = false, swapped = false;
    // `path` names `name` in --out, by the spelling given or the resolved one
    bool at(std::string_view path, std::string_view name) const { return path == p::join(out, name) || path == p::join(p::resolved_path(out), name); }
};
// Turns --out's folder notes into a link to the site once, when the removal reaches its first file.
void swap_notes(void* user, std::string_view path) {
    Swap& s = *static_cast<Swap*>(user);
    if (s.done || !(path.starts_with(p::join(s.out, "notes") + "/") || path.starts_with(p::join(p::resolved_path(s.out), "notes") + "/"))) return;
    s.done = true;
    JAGE_CHECK(p::rename(p::join(s.out, "notes"), p::join(s.out, "notes-moved")) && p::create_directory_link(s.site, p::join(s.out, "notes")));
}
// Turns --out itself into a link to the site once, when the build writes the bundle's manifest.json; Windows refuses the rename of the held folder.
void swap_out_at_write(void* user, std::string_view path) {
    Swap& s = *static_cast<Swap*>(user);
    if (s.done || !s.at(path, "BuildTest.app/Contents/Resources/manifest.json")) return;
    s.done = true;
    s.swapped = p::rename(s.out, s.out + "-moved") && p::create_directory_link(s.site, s.out);
}
// Turns the bundle's Resources folder into a link to the site once, when the build writes its manifest.json there.
void swap_resources(void* user, std::string_view path) {
    Swap& s = *static_cast<Swap*>(user);
    if (s.done || !s.at(path, "BuildTest.app/Contents/Resources/manifest.json")) return;
    s.done = true;
    const std::string resources = p::join(s.out, "BuildTest.app/Contents/Resources");
    s.swapped = p::rename(resources, resources + "-moved") && p::create_directory_link(s.site, resources);
}
// Turns --out itself into a link to the site once, when the removal reaches its stray notes.txt; Windows refuses the rename of the held folder.
void swap_out(void* user, std::string_view path) {
    Swap& s = *static_cast<Swap*>(user);
    if (s.done || !s.at(path, "notes.txt")) return;
    s.done = true;
    s.swapped = p::rename(s.out, s.out + "-moved") && p::create_directory_link(s.site, s.out);
}
}  // namespace

// Bug (data loss): the removal went by each file's path, so a folder of --out turned into a link to another folder meanwhile lost that folder's files.
JAGE_TEST(out_folder, a_folder_turned_into_a_link_during_the_removal_is_not_followed) {
    const jage::test::TempDir tmp("build-out-swap", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "out"));
    b::BuildResult r;
    std::string error;
    Swap swap{o.out, foreign_folder(p::join(tmp.path(), "site"))};
    JAGE_CHECK(listed_build(o, r, error) && p::create_directories(p::join(o.out, "notes")) && p::write_text(p::join(o.out, "notes/manifest.json"), "stray") && p::write_text(p::join(o.out, "notes/notes.txt"), "stray"));
    p::detail::set_remove_pause(swap_notes, &swap);
    const bool built = listed_build(o, r, error);
    p::detail::set_remove_pause(nullptr, nullptr);
    JAGE_CHECK(swap.done && !built && error.find("the removal in " + o.out + " stopped") != std::string::npos && error.find("is a link or no folder now") != std::string::npos);
    JAGE_CHECK(foreign_intact(swap.site) && p::is_link(p::join(o.out, "notes")) && p::exists(p::join(o.out, "notes-moved/notes.txt")));
    (void)p::remove_directory(tmp.path());
}

// Bug (data loss): the removal opened --out by its path for each file, so --out turned into a link meanwhile lost the folder the link leads to its files.
JAGE_TEST(out_folder, out_turned_into_a_link_during_the_removal_is_never_followed) {
    const jage::test::TempDir tmp("build-out-swap-out", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "out"));
    b::BuildResult r;
    std::string error;
    Swap swap{o.out, foreign_folder(p::join(tmp.path(), "site"))};
    JAGE_CHECK(listed_build(o, r, error) && p::write_text(p::join(o.out, "notes.txt"), "stray"));
    p::detail::set_remove_pause(swap_out, &swap);
    const bool built = listed_build(o, r, error);
    p::detail::set_remove_pause(nullptr, nullptr);
    JAGE_CHECK(swap.done && foreign_intact(swap.site));
    if (swap.swapped) {
        JAGE_CHECK(!built && error.find("is no longer the folder this build marked: refusing to write anything in it") != std::string::npos);
        JAGE_CHECK(!p::exists(p::join(o.out + "-moved", "notes.txt")) && marked(o.out + "-moved"));
    } else {
        jage::test::check(built && !p::exists(p::join(o.out, "notes.txt")), error.c_str());
    }
    (void)p::remove_directory(tmp.path());
}

// Bug (data loss): the build wrote into --out by its paths, so a folder in it turned into a link meanwhile had the build overwrite what the link named.
JAGE_TEST(out_folder, a_folder_turned_into_a_link_during_the_writes_is_never_written_through) {
    const jage::test::TempDir tmp("build-out-swap-write", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "out"));
    b::BuildResult r;
    std::string error;
    Swap swap{o.out, foreign_folder(p::join(tmp.path(), "site"))};
    p::detail::set_write_pause(swap_resources, &swap);
    const bool built = listed_build(o, r, error);
    p::detail::set_write_pause(nullptr, nullptr);
    JAGE_CHECK(swap.done && swap.swapped && foreign_intact(swap.site) && !p::exists(p::join(swap.site, "manifest.sig")));
    JAGE_CHECK(!built && error.find("cannot write") != std::string::npos && error.find("Resources/manifest.json") != std::string::npos);
    (void)p::remove_directory(tmp.path());
}

// Bug (data loss): --out itself turned into a link while the build wrote had the build write into the folder the link named.
JAGE_TEST(out_folder, out_turned_into_a_link_during_the_writes_is_never_written_through) {
    const jage::test::TempDir tmp("build-out-swap-out-write", false);
    b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "out"));
    b::BuildResult r;
    std::string error;
    Swap swap{o.out, foreign_folder(p::join(tmp.path(), "site"))};
    p::detail::set_write_pause(swap_out_at_write, &swap);
    const bool built = listed_build(o, r, error);
    p::detail::set_write_pause(nullptr, nullptr);
    JAGE_CHECK(swap.done && foreign_intact(swap.site) && !p::exists(p::join(swap.site, "manifest.sig")) && !p::exists(p::join(swap.site, "BuildTest.app")));
    if (swap.swapped) {
        JAGE_CHECK(!built && error.find("is no longer the folder this build marked: refusing to seal the build in it") != std::string::npos);
        JAGE_CHECK(p::exists(p::join(o.out + "-moved", "BuildTest.app/Contents/Resources/manifest.json")) && marked(o.out + "-moved"));
    } else {
        jage::test::check(built, error.c_str());
    }
    (void)p::remove_directory(tmp.path());
}

// Bug (data loss): the project guard compared text, so --out a link to the project passed it and the build emptied the project.
JAGE_TEST(out_folder, the_project_root_and_a_link_to_it_are_refused) {
    const jage::test::TempDir tmp("build-out-project", false);
    b::BuildOptions o = out_build(tmp.path(), "");
    const std::string project = o.project;
    JAGE_CHECK(p::write_text(p::join(project, "manifest.json"), R"({"name": "web app"})"));
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(p::create_directory_link(project, p::join(tmp.path(), "to-project")));
    for (const std::string& out : {project, p::join(tmp.path(), "to-project"), p::join(tmp.path(), "to-project/assets/ui"), tmp.path()}) {
        o.out = out;
        JAGE_CHECK(!listed_build(o, r, error) && error.find("--out " + out) != std::string::npos &&
                   (error.find("is the project or holds it") != std::string::npos || error.find("lies in the project's assets folder") != std::string::npos));
    }
    JAGE_CHECK(p::exists(p::join(project, "project.json")) && p::exists(p::join(project, "assets/ui/a.png")) && p::exists(p::join(project, "manifest.json")) && !p::exists(p::join(project, ".jage-build")));
    (void)p::remove_directory(tmp.path());
}

namespace {

// A built layout repacked as an installed APK: assets/ the layout, lib/arm64-v8a/ one game library the re-signed manifest lists.
std::string installed_apk(const std::string& out, const std::string& apk, const std::vector<std::uint8_t>& library) {
    const std::string root = layout(out), listed = "../lib/arm64-v8a/libgame.so";
    std::string text;
    j::Value m;
    j::ParseError perr;
    const bool read = p::read_text(p::join(root, "manifest.json"), text) && j::parse(text, m, perr) && m.find("files") != nullptr && m.find("player") != nullptr && m.find("identity") != nullptr;
    JAGE_CHECK(read);
    if (!read) return {};  // a failed build wrote no manifest
    j::Array files;
    for (j::Value& f : m.find("files")->as_array())
        if (!f.find("path")->as_string().starts_with("../MacOS/")) files.push_back(f);  // a bundle's executable is not in an APK
    files.push_back(j::Value(j::Object{{"path", j::Value(listed)}, {"class", j::Value("code")}, {"size", j::Value(static_cast<std::uint64_t>(library.size()))}, {"hash", j::Value(jage::core::sha256(library).hex())}}));
    m.set("files", j::Value(files));
    m.find("player")->set("modules", j::Value(j::Array{j::Value(listed)}));
    for (const char* cls : {"runtime", "code", "content"}) {
        jage::core::Sha256Stream h;
        for (const j::Value& f : files)
            if (f.find("class")->as_string() == cls && f.find("program") != nullptr) h.update("program\t" + f.find("program")->as_string() + "\n");
        for (const j::Value& f : files)
            if (f.find("class")->as_string() == cls && f.find("program") == nullptr) h.update(f.find("path")->as_string() + "\t" + f.find("hash")->as_string() + "\n");
        m.find("identity")->set(cls, j::Value(h.finish().hex()));
    }
    text = j::write(m) + "\n";
    const b::SigningKey key = b::SigningKey::development();
    JAGE_CHECK(p::write_text(p::join(root, "manifest.json"), text) && p::write_text(p::join(root, "manifest.sig"), key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
    std::vector<std::string> names;
    files_of(root, "", names);
    std::vector<b::android::ZipEntry> entries;
    for (const std::string& n : names) {
        b::android::ZipEntry e{"assets/" + n, {}, false};
        JAGE_CHECK(p::read_file(p::join(root, n), e.data));
        e.deflate = !b::android::stored_entry(e.name);
        entries.push_back(std::move(e));
    }
    entries.push_back(b::android::ZipEntry{"lib/arm64-v8a/libgame.so", library, false});
    std::sort(entries.begin(), entries.end(), [](const b::android::ZipEntry& x, const b::android::ZipEntry& y) { return b::android::apk_entry_before(x.name, y.name); });
    std::vector<std::uint8_t> zip;
    std::string error;
    JAGE_CHECK(b::android::write_zip(entries, zip, error) && p::write_file(apk, zip));
    return listed;
}

}  // namespace

// Acceptance: a desktop build of a project that names Android libraries leaves them out, even when their files are not in the checkout.
JAGE_TEST(android, a_desktop_build_leaves_the_android_libraries_out) {
    const jage::test::TempDir dir_tmp_31("desktop-native-libraries", false);
    const std::string& dir = dir_tmp_31.path();
    const std::string project = make_project(p::join(dir, "project"));
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    jage::scene::Project pr;
    std::string error;
    JAGE_CHECK(pr.open(project, error));
    if (pr.settings().find("player") == nullptr) pr.settings().as_object().emplace_back("player", j::Value(j::Object{}));
    pr.settings().find("player")->as_object().emplace_back("native_libraries", j::Value(j::Object{{"arm64-v8a", j::Value(j::Array{j::Value("native/libmissing.so")})}}));
    JAGE_CHECK(pr.save(error));
    const b::BuildResult r = build(project, runtime, p::join(dir, "out"));
    JAGE_CHECK(r.files_written > 0 && !p::exists(p::join(dir, "out/modules/libmissing.so")));
    (void)p::remove_directory(dir);
}

// Acceptance: an installed APK's player reads its layout from the mounted assets, verifies the library the manifest lists in the
// package itself and loads it by its file name; a changed byte in the package's library ends the start.
JAGE_TEST(android, an_installed_apk_starts_from_its_assets_and_verifies_its_library_in_the_package) {
    const jage::test::TempDir dir_tmp_32("build-android-installed", false);
    const std::string& dir = dir_tmp_32.path();
    const std::string out = p::join(dir, "out"), apk = p::join(dir, "base.apk"), state = p::join(dir, "state");
    (void)build(make_project(p::join(dir, "project")), make_runtime(p::join(dir, "runtime")), out);
    std::vector<std::uint8_t> library(70001);
    for (std::size_t i = 0; i < library.size(); ++i) library[i] = static_cast<std::uint8_t>(i * 7 + 3);
    const std::string listed = installed_apk(out, apk, library);
    if (listed.empty()) return;
    // never created on disk: the two trees answer every path below them, as /android_asset and /android_lib do on the device
    const std::string assets = p::normalize(p::join(dir, "installed/assets")), libs = p::normalize(p::join(dir, "installed/lib"));
    std::string error;
    auto tree = std::make_shared<b::android::ApkTree>();
    JAGE_CHECK(tree->open(apk, "assets/", error));
    p::mount(assets, tree);
    p::set_package_roots({assets, libs, apk});
    JAGE_CHECK(b::android::mount_package_libraries(error));
    JAGE_CHECK(b::player_layout_directory(p::executable_directory()) == assets && b::installed_package_layout(assets) && !b::installed_package_layout(layout(out)));
    JAGE_CHECK(b::listed_file_path(assets, listed) == p::join(libs, "libgame.so") && b::listed_file_path(layout(out), listed) == p::join(layout(out), listed));
    {
        b::Content c;
        b::GameSetup setup;
        const bool started = c.begin_game(assets, b::trusted_manifest_key(), state, setup, error) && c.finish_game(setup, error);
        if (!started) std::printf("the installed start failed: %s\n", error.c_str());
        JAGE_CHECK(started);
        JAGE_CHECK(setup.modules == std::vector<std::string>{"libgame.so"} && c.counters().code_bytes >= library.size());
        JAGE_CHECK((setup.native_libraries == std::vector<std::pair<std::string, std::string>>{{"libgame.so", "libgame.so"}}));
        JAGE_CHECK(setup.project == p::join(assets, "content"));
        // the packs mounted at the project, inside the APK's assets: the deeper mount answers
        c.mount(setup.project);
        std::string project_json;
        JAGE_CHECK(p::read_text(p::join(setup.project, "project.json"), project_json) && project_json.find("BuildTest") != std::string::npos);
        // nothing of an installed package is copied: the library loads from the package by its name
        JAGE_CHECK(!p::exists(p::join(p::join(p::join(p::engine_cache_directory(), "verified"), setup.build.substr(0, 16)), listed)));
    }
    // one byte of the library changed inside the package
    std::uint64_t at = 0;
    {
        b::android::ApkTree lib_tree;
        JAGE_CHECK(lib_tree.open(apk, "lib/arm64-v8a/", error) && lib_tree.size() == 1 && lib_tree.offset_of("libgame.so", at));
    }
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(apk, bytes) && at + 100 < bytes.size());
    bytes[static_cast<std::size_t>(at) + 100] ^= 0x40;
    JAGE_CHECK(p::write_file(apk, bytes) && b::android::mount_package_libraries(error));
    {
        auto again = std::make_shared<b::android::ApkTree>();
        JAGE_CHECK(again->open(apk, "assets/", error));
        p::mount(assets, again);
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(assets, b::trusted_manifest_key(), state, setup, error));
        JAGE_CHECK(!c.finish_game(setup, error) && error == listed + " does not match the manifest");
    }
    p::set_package_roots({});
    p::unmount(libs);
    p::unmount(assets);
    (void)p::remove_directory(dir);
}

// Acceptance: the package reader bounds what it reads: no zip, a directory outside the package, a name that leaves the prefix.
JAGE_TEST(android, the_package_reader_refuses_a_damaged_or_escaping_package) {
    std::vector<b::android::ZipEntry> entries{{"assets/a.txt", {'a', 'b', 'c'}, false}, {"assets/sub/b.json", std::vector<std::uint8_t>(300, '{'), true}, {"lib/arm64-v8a/libx.so", {1, 2, 3, 4}, false}};
    std::vector<std::uint8_t> zip;
    std::string error;
    JAGE_CHECK(b::android::write_zip(entries, zip, error));
    auto tree = std::make_shared<b::android::ApkTree>();
    JAGE_CHECK(tree->open_bytes(zip, "assets/", error) && tree->size() == 2);
    std::vector<std::uint8_t> out;
    std::vector<p::FileInfo> list;
    JAGE_CHECK(tree->read("sub/b.json", out) && out == entries[1].data && tree->list("", list) && list.size() == 2 && list[0].name == "a.txt" && list[1].name == "sub" && list[1].directory);
    std::span<const std::uint8_t> view;
    std::shared_ptr<const void> keep;
    JAGE_CHECK(tree->map("a.txt", view, keep) && view.data() >= zip.data() && view.size() == 3 && keep != nullptr && !tree->map("sub/b.json", view, keep));
    b::android::ApkTree bad;
    JAGE_CHECK(!bad.open_bytes(std::span<const std::uint8_t>(zip.data(), 10), "", error) && error == "no zip: shorter than its end record");
    std::vector<std::uint8_t> moved = zip;
    for (std::size_t i = 0; i < 4; ++i) moved[moved.size() - 6 + i] = i == 3 ? 0x7f : 0xff;  // the central directory's offset past the end
    JAGE_CHECK(!bad.open_bytes(moved, "", error) && error == "the central directory lies outside the package");
    std::vector<b::android::ZipEntry> escaping{{"assets/../secret", {1}, false}};
    JAGE_CHECK(b::android::write_zip(escaping, zip, error) && !bad.open_bytes(zip, "assets/", error) && error == "the entry assets/../secret is no relative path");
}

namespace {

// The runtime identifier of this host's desktop client, as a runtime's runtime.json names it under aot.
std::string host_rid() {
#if defined(__aarch64__) || defined(_M_ARM64)
    const std::string arch = "arm64";
#else
    const std::string arch = "x64";
#endif
#if defined(__APPLE__)
    return "osx-" + arch;
#elif defined(_WIN32)
    return "win-" + arch;
#else
    return "linux-" + arch;
#endif
}

std::string library_name(std::string_view stem) {
#if defined(__APPLE__)
    return "lib" + std::string(stem) + ".dylib";
#elif defined(_WIN32)
    return std::string(stem) + ".dll";
#else
    return "lib" + std::string(stem) + ".so";
#endif
}

void put32(std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); }

// The headers of a shared library for `rid`'s system and machine, `other` for the other machine of the two 64-bit ones.
std::vector<std::uint8_t> library_bytes(std::string_view rid, bool other = false) {
    const bool arm = rid.ends_with("arm64") != other;
    std::vector<std::uint8_t> b(512, 0);
    if (rid.starts_with("osx")) {
        put32(b, 0, 0xFEEDFACFu);
        put32(b, 4, arm ? 0x0100000Cu : 0x01000007u);
        put32(b, 12, 6);
    } else if (rid.starts_with("win")) {
        b[0] = 'M';
        b[1] = 'Z';
        put32(b, 0x3C, 0x40);
        b[0x40] = 'P';
        b[0x41] = 'E';
        put32(b, 0x44, arm ? 0xAA64u : 0x8664u);
        put32(b, 0x56, 0x2022u);
    } else {
        b[0] = 0x7F;
        b[1] = 'E';
        b[2] = 'L';
        b[3] = 'F';
        b[4] = 2;
        b[5] = 1;
        put32(b, 16, 3u | ((arm ? 183u : 62u) << 16));
    }
    return b;
}

// A stand-in runtime that names this host's identifier, and a project that names `files` under `key`.
std::string make_rid_runtime(const std::string& root) {
    (void)make_runtime(root);
    JAGE_CHECK(p::write_text(p::join(root, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"aot\": {\"rid\": \"" + host_rid() + "\"}}\n"));
    return root;
}

void name_libraries(const std::string& project, const std::string& key, const std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& files) {
    jage::scene::Project pr;
    std::string error;
    JAGE_CHECK(pr.open(project, error));
    j::Array paths;
    for (const auto& [name, bytes] : files) {
        JAGE_CHECK(p::create_directories(p::join(project, "native/" + key)) && p::write_file(p::join(project, "native/" + key + "/" + name), bytes));
        paths.emplace_back("native/" + key + "/" + name);
    }
    if (pr.settings().find("player") == nullptr) pr.settings().as_object().emplace_back("player", j::Value(j::Object{}));
    pr.settings().find("player")->as_object().emplace_back("native_libraries", j::Value(j::Object{{key, j::Value(std::move(paths))}}));
    JAGE_CHECK(pr.save(error));
}

bool refused(const std::string& project, const std::string& runtime, const std::string& out, std::string_view why) {
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = out;
    o.runtime = runtime;
    b::BuildResult r;
    std::string error;
    const bool built = listed_build(o, r, error);
    if (built || error.find(why) == std::string::npos) std::printf("expected a refusal naming \"%s\", got: %s\n", std::string(why).c_str(), built ? "a build" : error.c_str());
    return !built && error.find(why) != std::string::npos && !p::exists(p::join(out, "manifest.json"));
}

}  // namespace

// Acceptance: a client build places the runtime identifier's libraries beside its player, reports them and lists them in the manifest;
// the start hashes them with the code and names them in place for the native library rule, with no verified copy.
JAGE_TEST(code, a_client_places_its_native_libraries_beside_the_player_and_starts_them_in_place) {
    const jage::test::TempDir dir_tmp_33("build-native-libraries", false);
    const std::string& dir = dir_tmp_33.path();
    std::vector<std::uint8_t> plugin;
    JAGE_CHECK(p::read_file(JAGE_TESTPLUGIN_FILE, plugin));
    const std::string project = make_project(p::join(dir, "project")), out = p::join(dir, "out"), name(p::file_name(JAGE_TESTPLUGIN_FILE));
    name_libraries(project, host_rid(), {{name, plugin}});
    const b::BuildResult r = build(project, make_rid_runtime(p::join(dir, "runtime")), out);
    const std::string beside = p::join(std::string(p::parent_path(r.executable)), name);
    JAGE_CHECK(p::exists(beside) && r.native_libraries.size() == 1 && r.native_libraries[0].key == host_rid() && r.native_libraries[0].bytes == plugin.size());
    std::string text;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text));
    const j::Value m = parse(text);
    const j::Value* listed = m.find("player") != nullptr ? m.find("player")->find("native_libraries") : nullptr;
    JAGE_CHECK(listed != nullptr && listed->as_array().size() == 1 && listed->as_array()[0].as_string() == r.native_libraries[0].file);
    {
        b::Content c;
        b::GameSetup setup;
        std::string error;
        std::string start_at = layout(out);
#if !defined(_WIN32)
        // the start reached through a linked folder: it holds the file by its real path
        const std::string linked = p::join(dir, "linked");
        JAGE_CHECK(::symlink(out.c_str(), linked.c_str()) == 0 && start_at.starts_with(out));
        start_at = linked + start_at.substr(out.size());
#endif
        const bool started = c.begin_game(start_at, b::trusted_manifest_key(), p::join(dir, "state"), setup, error) && c.finish_game(setup, error);
        if (!started) std::printf("start: %s\n", error.c_str());
        JAGE_CHECK(started);
        const auto at = std::find_if(setup.native_libraries.begin(), setup.native_libraries.end(), [&](const auto& x) { return x.first == name; });
        const std::string held = p::canonical_path(beside);
        JAGE_CHECK(at != setup.native_libraries.end() && at->second == held);
        JAGE_CHECK(!p::exists(p::join(p::join(p::join(p::engine_cache_directory(), "verified"), setup.build.substr(0, 16)), r.native_libraries[0].file)));
        const auto calls_verified = [&] {
            p::Library again;
            std::string why;
            if (!again.open(held, why)) return false;
            using Checksum = std::uint32_t (*)(const std::uint8_t*, std::uint32_t);
            const auto checksum = reinterpret_cast<Checksum>(again.symbol("jage_testplugin_checksum"));
            std::uint8_t bytes[256];
            for (int i = 0; i < 256; ++i) bytes[i] = static_cast<std::uint8_t>(i);
            return checksum != nullptr && checksum(bytes, 256) == 0x90a458c5u;
        };
        // the start holds the verified image: another library renamed over the file after it (Windows refuses that for a loaded
        // file), then the file removed, its path still opens the verified image
        std::vector<std::uint8_t> decoy;
        const std::string planted = held + ".planted";
        JAGE_CHECK(p::read_file(JAGE_TESTPLUGIN_DECOY_FILE, decoy) && p::write_file(planted, decoy));
        (void)p::rename(planted, held);
        (void)p::remove_file(planted);
        JAGE_CHECK(calls_verified());
        (void)p::remove_file(held);
        JAGE_CHECK(calls_verified());
    }
    // a library that passes the checks and does not load ends the start with its name
    {
        const std::string other = make_project(p::join(dir, "other")), other_out = p::join(dir, "other-out");
        name_libraries(other, host_rid(), {{library_name("fake"), library_bytes(host_rid())}});
        (void)build(other, make_rid_runtime(p::join(dir, "runtime-other")), other_out);
        b::Content c;
        b::GameSetup setup;
        std::string error;
        JAGE_CHECK(c.begin_game(layout(other_out), b::trusted_manifest_key(), p::join(dir, "state-other"), setup, error) && !c.finish_game(setup, error));
        JAGE_CHECK(error.find("cannot load the native library") != std::string::npos && error.find(library_name("fake")) != std::string::npos);
    }
    (void)p::remove_directory(dir);
}

// Acceptance: the NativeAOT entry names a dependency by a public top-level type that is not [Obsolete] or [Experimental] and reads its P/Invokes' modules.
JAGE_TEST(code, an_assembly_is_named_by_a_public_type_of_it) {
#if defined(JAGE_TEST_IMPORTS_ASSEMBLY)
    std::vector<std::uint8_t> bytes;
    b::AssemblyImports imports;
    JAGE_CHECK(p::read_file(JAGE_TEST_IMPORTS_ASSEMBLY, bytes) && b::read_assembly_imports(bytes, imports));
    JAGE_CHECK(imports.type == "TestGame.Imports.PluginImports");
    JAGE_CHECK(imports.modules == std::vector<std::string>{"jage_testplugin"});
    // a TypeDef count past the table stream is refused, a generic arity past 64 names no type
    const auto find = [&](std::string_view s) { return static_cast<std::size_t>(std::search(bytes.begin(), bytes.end(), s.begin(), s.end()) - bytes.begin()); };
    const std::size_t root = find("BSJB"), header = find(std::string_view("#~\0", 3)), tables = root + (static_cast<std::size_t>(bytes[header - 8]) | static_cast<std::size_t>(bytes[header - 7]) << 8 | static_cast<std::size_t>(bytes[header - 6]) << 16 | static_cast<std::size_t>(bytes[header - 5]) << 24);
    const std::uint64_t valid = bytes[tables + 8] & 3u;
    std::vector<std::uint8_t> rows = bytes;
    for (std::size_t i = 0; i < 4; ++i) rows[tables + 24 + 4 * static_cast<std::size_t>(std::popcount(valid)) + i] = 0xFF;
    JAGE_CHECK(!b::read_assembly_imports(rows, imports) && imports.type.empty());
    std::vector<std::uint8_t> arity = bytes;
    const std::string_view generic = "PluginI`99999";
    std::copy(generic.begin(), generic.end(), arity.begin() + static_cast<std::ptrdiff_t>(find("PluginImports")));
    JAGE_CHECK(b::read_assembly_imports(arity, imports) && imports.type.empty() && imports.modules.size() == 1);
    // the entry pastes the type into typeof: a namespace or name that is no ASCII identifier path names no type (the fuzz finding: a '<' in the namespace)
    for (const auto& [at, patch] : {std::pair<std::string_view, std::string_view>{std::string_view("\0TestGame.Imports\0", 18), std::string_view("\0Test<ame", 9)},
                                    {std::string_view("\0TestGame.Imports\0", 18), std::string_view("\0TestGame..", 11)},
                                    {"PluginImports", "Plugin)mports"}, {"PluginImports", std::string_view("`1\0", 3)},
                                    {std::string_view("\0TestGame.Imports\0", 18), std::string_view("\0Test\xC3(ame", 9)}}) {
        std::vector<std::uint8_t> named = bytes;
        std::copy(patch.begin(), patch.end(), named.begin() + static_cast<std::ptrdiff_t>(find(at)));
        JAGE_CHECK(b::read_assembly_imports(named, imports) && imports.type.empty() && imports.modules.size() == 1);
    }
    // the only public type unnamed: the warning names the identifier rule
    std::vector<std::uint8_t> bracket = bytes;
    const std::string_view bracket_patch("\0Test<ame", 9);
    std::copy(bracket_patch.begin(), bracket_patch.end(), bracket.begin() + static_cast<std::ptrdiff_t>(find(std::string_view("\0TestGame.Imports\0", 18))));
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(b::read_assembly_imports(bracket, imports) && b::unnamed_dependency("Imports.dll", imports, {}, warnings, error) && warnings.size() == 1);
    JAGE_CHECK(!warnings.empty() && warnings[0] == "Imports.dll has no public top-level type without [Obsolete] or [Experimental] whose name and namespace are C# identifiers: "
                                                   "the native library resolver does not cover its P/Invokes (it imports none of player.native_libraries)");
    // a keyword and a non-ASCII namespace are legal names: the entry writes each part with '@' and the rest as escapes
    std::vector<std::uint8_t> keyword = bytes;
    const std::string_view word("class\0", 6);
    std::copy(word.begin(), word.end(), keyword.begin() + static_cast<std::ptrdiff_t>(find("PluginImports")));
    JAGE_CHECK(b::read_assembly_imports(keyword, imports) && imports.type == "TestGame.Imports.class");
    JAGE_CHECK(b::assembly_type_reference(imports.type) == "@TestGame.@Imports.@class");
    std::vector<std::uint8_t> letters = bytes;
    const std::string_view umlaut("\0Test\xC3\xBCme", 9);
    std::copy(umlaut.begin(), umlaut.end(), letters.begin() + static_cast<std::ptrdiff_t>(find(std::string_view("\0TestGame.Imports\0", 18))));
    JAGE_CHECK(b::read_assembly_imports(letters, imports) && imports.type == "Test\xC3\xBCme.Imports.PluginImports");
    JAGE_CHECK(b::assembly_type_reference(imports.type) == "@Test\\u00FCme.@Imports.@PluginImports");
#endif
    JAGE_CHECK(b::assembly_type_reference("Ns.Name<,>") == "@Ns.@Name<,>" && b::assembly_type_reference("\xF0\x9F\x98\x80x") == "@\\U0001F600x");
    b::AssemblyImports none;
    const std::vector<std::uint8_t> junk(512, 0x4d);
    JAGE_CHECK(!b::read_assembly_imports(junk, none) && !b::read_assembly_imports({}, none) && none.type.empty());
}

// Acceptance: a dependency without a type to name fails the build when its P/Invoke names a listed library, else it is a report warning.
JAGE_TEST(code, an_unnamed_dependency_that_calls_a_listed_library_fails) {
    const std::vector<std::string> listed = {"libjage_testplugin.dylib"};
    std::vector<std::string> warnings;
    std::string error;
    b::AssemblyImports imports;
    imports.modules = {"other", "jage_testplugin.dylib"};
    JAGE_CHECK(!b::unnamed_dependency("Hidden.dll", imports, listed, warnings, error) && error.find("Hidden.dll calls libjage_testplugin.dylib") == 0 && warnings.empty());
    imports.modules = {"other"};
    JAGE_CHECK(b::unnamed_dependency("Hidden.dll", imports, listed, warnings, error) && warnings.size() == 1 && warnings[0].find("Hidden.dll has no public top-level type") == 0);
}

// Acceptance: a universal library passes with its slice of the identifier's machine, and one without that slice is refused.
JAGE_TEST(code, a_universal_library_passes_with_its_slice_of_the_machine) {
    const auto be32 = [](std::vector<std::uint8_t>& b, std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (24 - 8 * i)); };
    const auto universal = [&](std::vector<std::uint32_t> cpus) {
        std::vector<std::uint8_t> b(4096 * (cpus.size() + 1), 0);
        be32(b, 0, 0xCAFEBABEu);
        be32(b, 4, static_cast<std::uint32_t>(cpus.size()));
        for (std::size_t i = 0; i < cpus.size(); ++i) {
            const std::size_t at = 8 + i * 20, slice = 4096 * (i + 1);
            be32(b, at, cpus[i]);
            be32(b, at + 8, static_cast<std::uint32_t>(slice));
            be32(b, at + 12, 4096);
            be32(b, at + 16, 12);
            put32(b, slice, 0xFEEDFACFu);
            put32(b, slice + 4, cpus[i]);
            put32(b, slice + 12, 6);
        }
        return b;
    };
    std::string error;
    JAGE_CHECK(b::check_desktop_library(universal({0x01000007u, 0x0100000Cu}), "libsteam_api.dylib", "osx-arm64", error));
    JAGE_CHECK(b::check_desktop_library(universal({0x01000007u, 0x0100000Cu}), "libsteam_api.dylib", "osx-x64", error));
    JAGE_CHECK(!b::check_desktop_library(universal({0x01000007u}), "libsteam_api.dylib", "osx-arm64", error) && error.find("is a universal file without an AArch64 slice") != std::string::npos);
}

// Acceptance: a key of no known form, a library of another machine and a library named as a file of the build are refused before anything is written.
JAGE_TEST(code, a_native_library_of_an_unknown_key_another_machine_or_a_build_file_name_is_refused) {
    const jage::test::TempDir dir_tmp_34("build-native-refused", false);
    const std::string& dir = dir_tmp_34.path();
    const std::string runtime = make_rid_runtime(p::join(dir, "runtime"));
    JAGE_CHECK(p::write_text(p::join(runtime, library_name("runtimeown")), "the runtime's own library"));
    const std::string a = make_project(p::join(dir, "a")), m = make_project(p::join(dir, "m")), n = make_project(p::join(dir, "n"));
    name_libraries(a, "macos", {{library_name("plugin"), library_bytes(host_rid())}});
    JAGE_CHECK(refused(a, runtime, p::join(dir, "out-a"), "names the ABI macos: an Android client's ABIs are arm64-v8a and armeabi-v7a"));
    name_libraries(m, host_rid(), {{library_name("plugin"), library_bytes(host_rid(), true)}});
    JAGE_CHECK(refused(m, runtime, p::join(dir, "out-m"), "of another machine"));
    name_libraries(n, host_rid(), {{library_name("runtimeown"), library_bytes(host_rid())}});
    JAGE_CHECK(refused(n, runtime, p::join(dir, "out-n"), "is the name of a file the build writes itself"));
    JAGE_CHECK(b::is_native_library_key("arm64-v8a") && b::is_native_library_key("armeabi-v7a") && b::is_native_library_key("linux-bionic-arm64") && !b::is_native_library_key("x86_64") && !b::is_native_library_key("mips"));
    (void)p::remove_directory(dir);
}

JAGE_TEST(code, play_and_the_shader_census_resolve_the_projects_own_native_libraries) {
    namespace pf = package_fixture;
    const jage::test::TempDir temp("play-own-native-libraries", false);
    const std::string dir = temp.path(), project = make_project(p::join(dir, "game")), key = b::host_library_key();
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/crate.material.json"), R"({"format": "jage-material", "version": 1, "shader": "Lit", "textures": {"_BaseMap": "ui/a.png"}})"));
    {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(p::join(project, "scenes/main"), issues));
        jage::scene::Entity& cam = doc.create("Camera", jage::scene::LocalId{});
        cam.components["Transform"] = parse(R"({"position": [0, 0, -5]})");
        cam.components["Camera"] = parse(R"({"fov": 60, "near_plane": 0.1, "far_plane": 100})");
        JAGE_CHECK(doc.save(p::join(project, "scenes/main"), issues));
    }
    std::vector<std::uint8_t> plugin;
    JAGE_CHECK(p::read_file(JAGE_TESTPLUGIN_FILE, plugin));
    const std::string plugin_name(p::file_name(JAGE_TESTPLUGIN_FILE));
    name_libraries(project, key, {{plugin_name, plugin}});
    const auto read_logs = [](const std::string& home) {
        std::string logged;
        std::vector<std::string> stack{home};
        while (!stack.empty()) {
            const std::string at = stack.back();
            stack.pop_back();
            std::vector<p::FileInfo> entries;
            if (!p::list_directory(at, entries)) continue;
            for (const p::FileInfo& e : entries) {
                if (e.directory) stack.push_back(p::join(at, e.name));
                else if (e.name == "player.log") { std::string t; if (p::read_text(p::join(at, e.name), t)) logged += t; }
            }
        }
        return logged;
    };
    const auto env_for = [](const std::string& home, bool require_plugin) {
        std::vector<std::pair<std::string, std::string>> env{{"JAGE_BATCH", "1"}, {"HOME", home}, {"USERPROFILE", home}, {"XDG_DATA_HOME", p::join(home, "data")},
            {"XDG_CACHE_HOME", p::join(home, "cache")}, {"APPDATA", p::join(home, "roaming")}, {"LOCALAPPDATA", p::join(home, "local")}, {"JAGE_USER_CACHE_DIR", p::join(home, "cache")}, {"JAGE_USER_DATA_DIR", p::join(home, "data")}};
        if (require_plugin) env.emplace_back("JAGE_TESTGAME_REQUIRE_PLUGIN", "1");
        return env;
    };
    // C++ NativeLibrary loads the project's own listed library in jage play.
    const std::string cpp_home = p::join(dir, "cpp-home");
    JAGE_CHECK(p::create_directories(cpp_home));
    const p::ProcessResult cpp_play = pf::cli({"play", project, "--module", JAGE_TEST_GAMEPLAY_MODULE, "--headless", "--frames", "1"}, env_for(cpp_home, false));
    const std::string cpp_log = read_logs(cpp_home);
    JAGE_CHECK(cpp_play.exit_code == 0 && pf::has(cpp_log, "test plugin from C++: jage_testplugin_checksum of bytes 0..255 is 0x90a458c5, expected 0x90a458c5: match"));
#if defined(JAGE_TESTGAME_ASSEMBLY)
    if (p::exists(JAGE_TESTGAME_ASSEMBLY)) {
        // C# DllImport, LibraryImport (in dependency) and NativeLibrary.Load resolve the project's own library in jage play.
        const std::string cs_home = p::join(dir, "cs-home");
        JAGE_CHECK(p::create_directories(cs_home));
        const p::ProcessResult cs_play = pf::cli({"play", project, "--assembly", JAGE_TESTGAME_ASSEMBLY, "--headless", "--frames", "1"}, env_for(cs_home, true));
        const std::string cs_log = read_logs(cs_home);
        if (cs_play.exit_code != 0) std::printf("    jage play C# exited %d: %s\n%s\n", cs_play.exit_code, (cs_play.stdout_text + cs_play.stderr_text).substr(0, 800).c_str(), cs_log.substr(0, 800).c_str());
        JAGE_CHECK(cs_play.exit_code == 0 && pf::has(cs_log, "test plugin from C#: jage_testplugin_checksum of bytes 0..255 is 0x90a458c5, expected 0x90a458c5: match") &&
                   pf::has(cs_log, "test plugin from C# DllImport and NativeLibrary: match"));
        // A client build whose game calls the listed library in Setup passes the shader census.
        if (jage::test::require_graphics_device(b::detail::graphics_device_present(), "native library shader census")) {
            jage::scene::Project pr;
            std::string error;
            JAGE_CHECK(pr.open(project, error));
            const std::string bin_dir(p::parent_path(JAGE_TESTGAME_ASSEMBLY));
            JAGE_CHECK(p::create_directories(p::join(project, "csharp")));
            for (const char* dll : {"TestGame.dll", "TestGame.Imports.dll", "TestGame.deps.json"}) {
                std::vector<std::uint8_t> bytes;
                if (p::read_file(p::join(bin_dir, dll), bytes)) JAGE_CHECK(p::write_file(p::join(project, std::string("csharp/") + dll), bytes));
            }
            pr.settings().find("player")->as_object().emplace_back("assemblies", j::Value(j::Array{j::Value("csharp/TestGame.dll")}));
            JAGE_CHECK(pr.save(error));
            list_sources(project);
            const std::string build_home = p::join(dir, "build-home"), out = p::join(dir, "built");
            JAGE_CHECK(p::create_directories(build_home));
            const p::ProcessResult built = pf::cli({"build", project, "--platform", b::host_platform(), "--out", out, "--runtime", JAGE_PLAYER_RUNTIME_DIR, "--development", "--coreclr", "--json"}, env_for(build_home, true));
            if (built.exit_code != 0) std::printf("    jage build census exited %d: %s\n", built.exit_code, (built.stdout_text + built.stderr_text).substr(0, 1200).c_str());
            JAGE_CHECK(built.exit_code == 0);
            if (built.exit_code == 0) {
                std::string rjson;
                const bool has_graphics = p::read_text(p::join(JAGE_PLAYER_RUNTIME_DIR, "runtime.json"), rjson) && rjson.find("\"graphics\": \"none\"") == std::string::npos;
                const j::Value report = parse(built.stdout_text);
                const j::Value* shaders = report.find("shaders");
                const j::Value* runs = shaders != nullptr ? shaders->find("census_runs") : nullptr;
                std::printf("    own native library census_runs: %lld (graphics=%d)\n", static_cast<long long>(runs != nullptr ? runs->as_int() : 0), has_graphics ? 1 : 0);
                if (has_graphics) JAGE_CHECK(runs != nullptr && runs->as_int() > 0);
            }
        }
    }
#endif
}

// Acceptance: a package's native library and gameplay module of the host key load in play and lie beside a built desktop
// player, the module from its {abi} folder of this engine's layout; a file name two owners bring is refused naming both.
JAGE_TEST(code, a_packages_native_code_is_placed_like_the_projects) {
    namespace pf = package_fixture;
    const jage::test::TempDir temp("build-package-native", false);
    // a child's data and caches land below `at` on every desktop system, whatever this process's variables say
    const auto home_env = [](const std::string& at) {
        return std::vector<std::pair<std::string, std::string>>{{"JAGE_BATCH", "1"}, {"HOME", at}, {"USERPROFILE", at}, {"XDG_DATA_HOME", p::join(at, "data")}, {"XDG_CACHE_HOME", p::join(at, "cache")},
                                                                {"APPDATA", p::join(at, "roaming")}, {"LOCALAPPDATA", p::join(at, "local")}, {"JAGE_USER_CACHE_DIR", p::join(at, "cache")}, {"JAGE_USER_DATA_DIR", p::join(at, "data")}};
    };
    const std::string dir = temp.path(), project = make_project(p::join(dir, "game")), key = b::host_library_key(), abi_layout = jage::assets::running_package_engine().layout;
    JAGE_CHECK(key == host_rid());
    std::vector<std::uint8_t> plugin, module;
    JAGE_CHECK(p::read_file(JAGE_TESTPLUGIN_FILE, plugin) && p::read_file(JAGE_TEST_GAMEPLAY_MODULE, module));
    const std::string plugin_name(p::file_name(JAGE_TESTPLUGIN_FILE)), module_name(p::file_name(JAGE_TEST_GAMEPLAY_MODULE));
    const std::string nat = p::join(dir, "nat");
    JAGE_CHECK(p::create_directories(p::join(nat, "native/" + key)) && p::write_file(p::join(nat, "native/" + key + "/" + plugin_name), plugin));
    JAGE_CHECK(p::create_directories(p::join(nat, "modules/" + abi_layout)) && p::write_file(p::join(nat, "modules/" + abi_layout + "/" + module_name), module));
    JAGE_CHECK(pf::write(p::join(nat, "package.json"), R"({"name":"nat","version":"1.0.0","licence":"MIT","native_libraries":{")" + key + R"(":["native/)" + key + "/" + plugin_name +
                                                       R"("]},"modules":{")" + key + R"(":["modules/{abi}/)" + module_name + R"("]}})"));
    const std::vector<std::string_view> add = {"add", "../nat", "--project", project};
    JAGE_CHECK(b::package_command(add) == 0);
    // each child starts while this process's XDG_DATA_HOME names a folder outside its home, which stays unwritten; only a Linux child reads it
    const std::string outside = p::join(dir, "outside-data");
    const auto with_outside_data = [&](const auto& launch) {
        std::string old;
        const bool had = p::get_env("XDG_DATA_HOME", old);
        JAGE_CHECK(p::set_env("XDG_DATA_HOME", outside));
        const auto result = launch();
        JAGE_CHECK(had ? p::set_env("XDG_DATA_HOME", old) : p::unset_env("XDG_DATA_HOME"));
        return result;
    };
    // play: the module loads after the project's own, and its C++ finds the package's library by name
    const std::string home = p::join(dir, "home");
    JAGE_CHECK(p::create_directories(home));
    const p::ProcessResult played = with_outside_data([&] { return pf::cli({"play", project, "--headless", "--frames", "1", "--json"}, home_env(home)); });
    const std::string said = played.stdout_text + played.stderr_text;
    if (played.exit_code != 0) std::printf("    jage play exits %d: %s\n", played.exit_code, said.substr(0, 800).c_str());
    JAGE_CHECK(played.exit_code == 0 && pf::has(said, "nat/modules/" + abi_layout + "/" + module_name));
    // the module's C++ asked the package's library by name: its answer is in the player's log below the home
    std::string logged;
    std::vector<std::string> stack{home};
    while (!stack.empty()) {
        const std::string at = stack.back();
        stack.pop_back();
        std::vector<p::FileInfo> entries;
        if (!p::list_directory(at, entries)) continue;
        for (const p::FileInfo& e : entries) {
            if (e.directory) stack.push_back(p::join(at, e.name));
            else if (e.name == "player.log") { std::string t; if (p::read_text(p::join(at, e.name), t)) logged += t; }
        }
    }
    JAGE_CHECK(pf::has(logged, "test plugin from C++: jage_testplugin_checksum of bytes 0..255 is 0x90a458c5, expected 0x90a458c5: match"));
    // the module reads the closure the host set from the lock (packages_closure, what Jage.Packages.Closure() reads)
    JAGE_CHECK(pf::has(logged, "packages closure: nat 1.0.0 nat;"));
    // a built desktop player: the library beside it, the module among the build's modules
    const std::string out = p::join(dir, "out");
    const b::BuildResult r = build(project, make_rid_runtime(p::join(dir, "runtime")), out);
    JAGE_CHECK(r.native_libraries.size() == 1 && r.native_libraries[0].key == key && r.native_libraries[0].bytes == plugin.size());
    JAGE_CHECK(p::exists(p::join(std::string(p::parent_path(r.executable)), plugin_name)));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text));
    const j::Value manifest = parse(text);
    const j::Value* modules = manifest.find("player") != nullptr ? manifest.find("player")->find("modules") : nullptr;
    JAGE_CHECK(modules != nullptr && modules->as_array().size() == 1 && modules->as_array()[0].as_string().ends_with("/" + module_name));
    // a built player of the engine's own runtime starts the package's module, which reads the closure from the signed manifest
    {
        const std::string built = p::join(dir, "built");
        const std::string runtime = b::testing::undrawn_runtime(JAGE_PLAYER_RUNTIME_DIR, p::join(dir, "undrawn-runtime"));
        const p::ProcessResult b_run = with_outside_data([&] { return pf::cli({"build", project, "--platform", b::host_platform(), "--out", built, "--runtime", runtime, "--json"}, home_env(home)); });
        if (b_run.exit_code != 0) std::printf("    jage build with the engine's runtime exits %d: %s\n", b_run.exit_code, (b_run.stdout_text + b_run.stderr_text).substr(0, 1500).c_str());
        JAGE_CHECK(b_run.exit_code == 0);
        const j::Value report = b_run.exit_code == 0 ? parse(b_run.stdout_text) : j::Value();
        const std::string exe = report.find("executable") != nullptr ? report.find("executable")->as_string() : std::string();
        const std::string player_home = p::join(dir, "player-home");
        JAGE_CHECK(p::create_directories(player_home));
        const std::vector<std::string_view> run_args = {"--headless", "--frames", "1"};
        p::ProcessResult ran;
        const std::vector<std::pair<std::string, std::string>> run_env = home_env(player_home);
        JAGE_CHECK(!exe.empty() && with_outside_data([&] { return p::run_process(p::ProgramClass::Engine, exe, run_args, ran, {}, run_env); }));
        std::string built_log;
        std::vector<std::string> folders{player_home};
        while (!folders.empty()) {
            const std::string at = folders.back();
            folders.pop_back();
            std::vector<p::FileInfo> entries;
            if (!p::list_directory(at, entries)) continue;
            for (const p::FileInfo& e : entries) {
                if (e.directory) folders.push_back(p::join(at, e.name));
                else if (e.name == "player.log") { std::string t; if (p::read_text(p::join(at, e.name), t)) built_log += t; }
            }
        }
        if (ran.exit_code != 0) std::printf("    the built player exits %d: %s\n", ran.exit_code, (ran.stdout_text + ran.stderr_text).substr(0, 800).c_str());
        JAGE_CHECK(ran.exit_code == 0 && pf::has(built_log, "packages closure: nat 1.0.0 nat;"));
    }
    // two owners of one file name: the project and the package, in play and in a build, then two packages, then a module in another case
    name_libraries(project, key, {{plugin_name, plugin}});
    const p::ProcessResult clash = with_outside_data([&] { return pf::cli({"play", project, "--headless", "--frames", "1"}, home_env(home)); });
    JAGE_CHECK(!p::exists(outside));
    JAGE_CHECK(clash.exit_code != 0 && pf::has(clash.stdout_text + clash.stderr_text, "package nat brings the native library " + plugin_name + ", which player.native_libraries names as well"));
    JAGE_CHECK(refused(project, make_rid_runtime(p::join(dir, "runtime-2")), p::join(dir, "out-2"), "package nat brings the native library " + plugin_name + ", which player.native_libraries names as well"));
    {
        const std::string cased = make_project(p::join(dir, "cased"));
        std::string upper = module_name;
        for (char& c : upper) c = c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        JAGE_CHECK(p::create_directories(p::join(cased, "mods")) && p::write_file(p::join(cased, "mods/" + upper), module));
        jage::scene::Project pr;
        std::string error;
        JAGE_CHECK(pr.open(cased, error));
        if (pr.settings().find("player") == nullptr) pr.settings().as_object().emplace_back("player", j::Value(j::Object{}));
        pr.settings().find("player")->as_object().emplace_back("modules", j::Value(j::Array{j::Value("mods/" + upper)}));
        JAGE_CHECK(pr.save(error));
        const std::vector<std::string_view> add_cased = {"add", "../nat", "--project", cased};
        JAGE_CHECK(b::package_command(add_cased) == 0);
        JAGE_CHECK(refused(cased, make_rid_runtime(p::join(dir, "runtime-cased")), p::join(dir, "out-cased"), "package nat brings the module " + module_name + ", which the project's modules name as well"));
    }
    const std::string other = make_project(p::join(dir, "other")), twin = p::join(dir, "twin");
    JAGE_CHECK(p::create_directories(p::join(twin, "lib")) && p::write_file(p::join(twin, "lib/" + plugin_name), plugin));
    JAGE_CHECK(pf::write(p::join(twin, "package.json"), R"({"name":"twin","version":"1.0.0","licence":"MIT","native_libraries":{")" + key + R"(":["lib/)" + plugin_name + R"("]}})"));
    for (const char* folder : {"../nat", "../twin"}) {
        const std::vector<std::string_view> add_other = {"add", folder, "--project", other};
        JAGE_CHECK(b::package_command(add_other) == 0);
    }
    JAGE_CHECK(refused(other, make_rid_runtime(p::join(dir, "runtime-3")), p::join(dir, "out-3"), "packages nat and twin both bring the native file " + plugin_name + " for " + key));
}

// Native file names clash under ASCII case folding for every key, a Linux and an Android one included, whatever the file system of this machine.
JAGE_TEST(code, native_file_names_clash_without_case_for_every_key) {
    const jage::test::TempDir temp("build-native-fold", false);
    const std::string dir = temp.path();
    std::string error;
    jage::assets::GamePackage one, two;
    one.name = "one";
    two.name = "two";
    one.native_libraries = {{"linux-x64", {p::join(dir, "one/libA.so")}}};
    two.native_libraries = {{"linux-x64", {p::join(dir, "two/liba.so")}}};
    const std::vector<jage::assets::GamePackage> closure{one, two};
    std::vector<b::PackageNativeFile> native;
    JAGE_CHECK(!b::package_native_files(closure, "linux-x64", native, error) && error == "packages one and two both bring the native file liba.so for linux-x64");
    const std::string project = make_project(p::join(dir, "game"));
    JAGE_CHECK(p::create_directories(p::join(project, "native/a")) && p::create_directories(p::join(project, "native/b")));
    JAGE_CHECK(p::write_text(p::join(project, "native/a/libFoo.so"), "a") && p::write_text(p::join(project, "native/b/libfoo.so"), "b"));
    for (const std::string key : {"linux-x64", "arm64-v8a"}) {
        const j::Value settings(j::Object{{"player", j::Value(j::Object{{"native_libraries", j::Value(j::Object{{key, j::Value(j::Array{j::Value("native/a/libFoo.so"), j::Value("native/b/libfoo.so")})}})}})}});
        std::vector<std::string> libs;
        bool named = false;
        JAGE_CHECK(!b::native_libraries(settings, project, key, libs, named, error) && error == "player.native_libraries." + key + " names native/b/libfoo.so twice");
    }
    const std::vector<std::uint8_t> none;
    for (const char* name : {"libjagegame.so", "libJAGE_player.so", "libvklayer_khronos_validation.so", "libArcore_sdk_jni.so"})
        JAGE_CHECK(!b::android::check_native_library(none, name, "arm64-v8a", error) && error == "player.native_libraries: " + std::string(name) + " is the name of a library the build packs itself");
    JAGE_CHECK(p::create_directories(p::join(project, "mods/a")) && p::create_directories(p::join(project, "mods/b")));
    JAGE_CHECK(p::write_text(p::join(project, "mods/a/Game.dll"), "a module") && p::write_text(p::join(project, "mods/b/game.dll"), "a module"));
    {
        jage::scene::Project pr;
        JAGE_CHECK(pr.open(project, error));
        if (pr.settings().find("player") == nullptr) pr.settings().as_object().emplace_back("player", j::Value(j::Object{}));
        pr.settings().find("player")->as_object().emplace_back("modules", j::Value(j::Array{j::Value("mods/a/Game.dll"), j::Value("mods/b/game.dll")}));
        JAGE_CHECK(pr.save(error));
    }
    JAGE_CHECK(refused(project, make_rid_runtime(p::join(dir, "runtime")), p::join(dir, "out"), "two game code files are named game.dll"));
}

// A native library or module path outside the portable ASCII set is refused where it enters, naming the file, the list and the character.
JAGE_TEST(code, a_native_path_outside_the_portable_set_is_refused_where_it_enters) {
    const jage::test::TempDir temp("build-native-portable", false);
    const std::string dir = temp.path();
    std::string error;
    JAGE_CHECK(jage::assets::native_path_rule("native/{abi}/linux-x64/lib_kit-1.2.so").find("'{'") != std::string::npos);
    JAGE_CHECK(jage::assets::native_path_rule("native/linux-x64/lib_kit-1.2.so").empty() && !jage::assets::native_path_rule("/abs/lib.so").empty() && !jage::assets::native_path_rule("a//lib.so").empty());
    const std::string rule = "a native library or module path takes ASCII letters, digits, '.', '_' and '-' only, its parts joined by single '/', so that it names one file on every file system";
    const std::string kit = p::join(dir, "kit");
    JAGE_CHECK(p::create_directories(p::join(kit, "native")) && p::write_text(p::join(kit, "native/lib+plug.so"), "x"));
    JAGE_CHECK(p::write_text(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0.0","licence":"MIT","engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}},"native_libraries":{"linux-x64":["native/lib+plug.so"]}})"));
    b::PackagePackOptions pack;
    pack.folder = kit;
    pack.out = p::join(dir, "kit.jagepackage");
    b::PackagePackResult packed;
    JAGE_CHECK(!b::pack_package(pack, packed, error) && error == "package kit: package.json's native_libraries linux-x64 names native/lib+plug.so, which holds the character '+' (byte 2B) at byte 10: " + rule);
    JAGE_CHECK(p::write_text(p::join(kit, "package.json"), "{\"name\":\"kit\",\"version\":\"1.0.0\",\"licence\":\"MIT\",\"modules\":{\"linux-x64\":[\"native/lib\u00C4.so\"]}}"));
    jage::assets::PackageDescriptor descriptor;
    JAGE_CHECK(!jage::assets::read_package_descriptor(kit, descriptor, error) && error == "package kit: package.json's modules linux-x64 names native/lib\xC3\x84.so, which holds the character '\xC3\x84' (bytes C3 84) at byte 10: " + rule);
    const j::Value libraries(j::Object{{"player", j::Value(j::Object{{"native_libraries", j::Value(j::Object{{"arm64-v8a", j::Value(j::Array{j::Value("native/lib plug.so")})}})}})}});
    std::vector<std::string> libs;
    bool named = false;
    JAGE_CHECK(!b::native_libraries(libraries, dir, "linux-x64", libs, named, error) && error == "project.json: player.native_libraries.arm64-v8a names native/lib plug.so, which holds the character ' ' (byte 20) at byte 10: " + rule);
    const j::Value modules(j::Object{{"player", j::Value(j::Object{{"modules", j::Value(j::Array{j::Value("mods\\game.so")})}})}});
    JAGE_CHECK(!b::check_module_names(modules, error) && error == "project.json: player.modules names mods\\game.so, which holds the character '\\' (byte 5C) at byte 4: " + rule);
}

// Acceptance: player.native_libraries is the client's; a server build ships none of its libraries and says so.
JAGE_TEST(code, a_server_build_ships_no_native_library_and_says_so) {
    const jage::test::TempDir dir_tmp_35("build-native-server", false);
    const std::string& dir = dir_tmp_35.path();
    const std::string project = make_project(p::join(dir, "project")), out = p::join(dir, "out"), name = library_name("plugin");
    name_libraries(project, host_rid(), {{name, library_bytes(host_rid())}});
    JAGE_CHECK(p::write_file(p::join(dir, "Game.dll"), std::vector<std::uint8_t>(1024, 9)));
    const b::BuildResult r = build(project, make_rid_runtime(p::join(dir, "runtime")), out, {p::join(dir, "Game.dll")}, true);
    JAGE_CHECK(r.native_libraries.empty() && !p::exists(p::join(out, name)));
    JAGE_CHECK(std::any_of(r.notes.begin(), r.notes.end(), [](const std::string& x) { return x.find("a server build ships none") != std::string::npos; }));
    (void)p::remove_directory(dir);
}

JAGE_TEST(code, a_pin_without_modules_names_no_engine_with_modules) {
    JAGE_CHECK(b::commit_pin_names("0123456789ab", "01234567") && b::commit_pin_names("0123456789ab-m0123456789ab", "0123456789ab-m0123"));
    JAGE_CHECK(!b::commit_pin_names("0123456789ab-m0123456789ab", "01234567") && !b::commit_pin_names("0123456789ab-m0123456789ab", "0123456789ab") && !b::commit_pin_names("0123456789ab", "0123456789ab-m0123456789ab"));
}

// A stand-in runtime of an engine with the module "sea": the client's player, and in server/ the server's, whose bytes hold a server library's mark.
std::string make_module_runtime(const std::string& root, bool marked_client) {
    const std::string dir = make_runtime(root);
    std::string json;
    JAGE_CHECK(p::read_text(p::join(dir, "runtime.json"), json));
    const std::size_t end = json.rfind('}');
    JAGE_CHECK(end != json.npos && p::write_text(p::join(dir, "runtime.json"),
                                                 json.substr(0, end) + R"(, "modules": [{"name": "sea", "version": "1.0.0", "commit": "aaaaaaaaaaaa", "client": false, "server": true}], "server_player": "server"})"));
    const auto player = [](std::string_view text) {
        std::vector<std::uint8_t> bytes{0, 'a', 's', 'm'};  // a native image no desktop exporter reads further
        bytes.resize(4096, 0x5a);
        bytes.insert(bytes.end(), text.begin(), text.end());
        bytes.resize(3 * b::kMiB, 0x5a);
        return bytes;
    };
    const std::string mark = std::string("JAGE-SERVER") + "-ONLY:sea/sea_zones;";
    JAGE_CHECK(p::create_directories(p::join(dir, "server")) && p::write_file(p::join(dir, "server/jage-player"), player(mark)));
    // the check's own prefix is no mark
    JAGE_CHECK(p::write_file(p::join(dir, "jage-player"), player(marked_client ? mark : std::string("JAGE-SERVER") + "-ONLY:")));
    return dir;
}

JAGE_TEST(code, server_only_libraries_ship_with_the_servers_player_and_stop_a_client_build) {
    const jage::test::TempDir tmp("build-server-only", false);
    const std::string& dir = tmp.path();
    const std::string project = make_project(p::join(dir, "project")), runtime = make_module_runtime(p::join(dir, "runtime"), false), leaked = make_module_runtime(p::join(dir, "leaked"), true);
    JAGE_CHECK(p::write_file(p::join(dir, "Game.dll"), std::vector<std::uint8_t>(1024, 9)));
    const auto attempt = [&](const std::string& rt, const std::string& out, bool server, std::string& error) {
        b::BuildOptions o;
        o.project = project;
        o.platform = b::host_platform();
        o.runtime = rt;
        o.out = p::join(dir, out);
        o.server = server;
        if (server) o.assemblies = {p::join(dir, "Game.dll")};
        b::BuildResult r;
        return listed_build(o, r, error);
    };
    const auto holds_mark = [&](const std::string& out) { return tree_holds(p::join(dir, out), "sea/sea_zones;"); };
    std::string error;
    JAGE_CHECK(attempt(runtime, "client", false, error) && !holds_mark("client") && !p::exists(p::join(dir, "client/server")));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    error.clear();
    JAGE_CHECK(attempt(runtime, "server", true, error) && holds_mark("server") && !p::exists(p::join(dir, "server/server")));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    error.clear();
    JAGE_CHECK(!attempt(leaked, "leaked-client", false, error) && error.find(" holds the server-only library sea/sea_zones") != error.npos);
    std::printf("    %s\n", error.empty() ? "no error" : error.c_str());
    // a runtime that names a server player and lost it builds no server
    error.clear();
    JAGE_CHECK(p::remove_directory(p::join(runtime, "server")) && !attempt(runtime, "lost", true, error) && error.find("names a server player and holds none") != error.npos);
}

JAGE_TEST(build_storefront, a_server_build_ships_package_server_libraries) {
    const jage::test::TempDir temp("build-package-server-library", false);
    const std::string dir = temp.path(), project = make_project(p::join(dir, "project"));
    const std::string kit = p::join(dir, "kit"), name = library_name("eos"), key = host_rid();
    name_libraries(project, key, {{library_name("client"), library_bytes(key)}});
    const std::vector<std::uint8_t> bytes = library_bytes(key);
    JAGE_CHECK(package_fixture::write(p::join(kit, "native/helper"), "helper"));
    JAGE_CHECK(package_fixture::write(p::join(kit, "native/" + name), std::string(bytes.begin(), bytes.end())));
    JAGE_CHECK(package_fixture::write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0.0","licence":"MIT","server_native_libraries":{")" + key + R"(":["native/)" + name + R"("]},"build_steps":[{"name":"helper","kind":"copy","class":"code","from":"native/helper","to":"helper","executable":true}]})"));
    const std::vector<std::string_view> add = {"add", "../kit", "--project", project};
    JAGE_CHECK(b::package_command(add) == 0);
    JAGE_CHECK(p::write_file(p::join(dir, "Game.dll"), std::vector<std::uint8_t>(1024, 9)));
    const b::BuildResult result = build(project, make_rid_runtime(p::join(dir, "runtime")), p::join(dir, "out"), {p::join(dir, "Game.dll")}, true);
    JAGE_CHECK(!result.executable.empty() && p::file_name(result.executable) != "helper");
    JAGE_CHECK(p::exists(p::join(result.layout, "helper")));
    JAGE_CHECK(!p::exists(p::join(result.layout, "csharp/" + name)));
    JAGE_CHECK(result.native_libraries.size() == 1 && result.native_libraries[0].bytes == bytes.size());
    JAGE_CHECK(p::exists(p::join(std::string(p::parent_path(result.executable)), name)));
    JAGE_CHECK(std::ranges::none_of(result.notes, [](const auto& note) { return note.find("without NativeAOT") != std::string::npos; }));
}

// A PE64 DLL of one section whose import directory names `imports` and whose delay-load directory names `delayed`.
std::vector<std::uint8_t> pe_importing(const std::vector<std::string>& imports, const std::vector<std::string>& delayed) {
    std::vector<std::uint8_t> b(0x400, 0);
    const auto put16 = [&](std::size_t at, std::uint32_t v) { b[at] = static_cast<std::uint8_t>(v); b[at + 1] = static_cast<std::uint8_t>(v >> 8); };
    b[0] = 'M';
    b[1] = 'Z';
    put32(b, 0x3C, 0x40);
    b[0x40] = 'P';
    b[0x41] = 'E';
    put16(0x44, 0x8664);
    put16(0x46, 1);
    put16(0x54, 240);
    put16(0x56, 0x2022);
    const std::size_t opt = 0x58, dirs = opt + 112, section = opt + 240;
    put16(opt, 0x20B);
    put32(b, opt + 108, 16);
    // the section: raw bytes at 0x200, mapped at 0x1000; descriptors first, the delay-load ones at 0x1100, the names from 0x1180
    put32(b, section + 8, 0x200);
    put32(b, section + 12, 0x1000);
    put32(b, section + 16, 0x200);
    put32(b, section + 20, 0x200);
    std::uint32_t name_rva = 0x1180;
    const auto name = [&](const std::string& dll) {
        const std::uint32_t at = name_rva;
        for (std::size_t i = 0; i < dll.size(); ++i) b[0x200 + (at - 0x1000) + i] = static_cast<std::uint8_t>(dll[i]);
        name_rva += static_cast<std::uint32_t>(dll.size() + 1);
        return at;
    };
    put32(b, dirs + 8, 0x1000);
    for (std::size_t i = 0; i < imports.size(); ++i) put32(b, 0x200 + 20 * i + 12, name(imports[i]));
    put32(b, dirs + 8 * 13, 0x1100);
    for (std::size_t i = 0; i < delayed.size(); ++i) {
        put32(b, 0x300 + 32 * i, 1);
        put32(b, 0x300 + 32 * i + 4, name(delayed[i]));
    }
    return b;
}

// The Visual C++ runtime a PE image imports or delay-loads, by its DLLs' names; the Universal CRT, the system's own msvcp_win and any other file name none.
JAGE_TEST(code, a_pe_image_names_the_visual_cpp_runtime_it_imports) {
    using L = std::vector<std::string>;
    JAGE_CHECK(b::vc_runtime_imports(pe_importing({"KERNEL32.dll", "VCRUNTIME140.dll", "vcruntime140_1.dll"}, {"MSVCP140.dll"})) == L({"VCRUNTIME140.dll", "vcruntime140_1.dll", "MSVCP140.dll"}));
    JAGE_CHECK(b::vc_runtime_imports(pe_importing({"concrt140.dll", "ucrtbased.dll"}, {})) == L({"concrt140.dll", "ucrtbased.dll"}));
    JAGE_CHECK(b::vc_runtime_imports(pe_importing({"KERNEL32.dll", "api-ms-win-crt-runtime-l1-1-0.dll", "ucrtbase.dll", "msvcp_win.dll"}, {"vcruntime.dll"})).empty());
    std::vector<std::uint8_t> cut = pe_importing({"VCRUNTIME140.dll"}, {});
    cut.resize(0x210);
    JAGE_CHECK(b::vc_runtime_imports(cut).empty() && b::vc_runtime_imports(library_bytes("osx-arm64")).empty() && b::vc_runtime_imports(library_bytes("win-x64")).empty());
}

// Acceptance (manual 28, "Windows: what a build ships"): a module or native library that imports the Visual C++ runtime as DLLs ships with a warning naming it.
JAGE_TEST(code, a_module_or_native_library_on_the_dll_runtime_ships_with_a_warning) {
    const jage::test::TempDir temp("build-vc-runtime", false);
    const std::string dir = temp.path(), project = make_project(p::join(dir, "game"));
    JAGE_CHECK(p::create_directories(p::join(project, "mods")));
    JAGE_CHECK(p::write_file(p::join(project, "mods/dynamic.dll"), pe_importing({"KERNEL32.dll", "VCRUNTIME140.dll"}, {"MSVCP140.dll"})));
    JAGE_CHECK(p::write_file(p::join(project, "mods/static.dll"), pe_importing({"KERNEL32.dll"}, {})));
    {
        jage::scene::Project pr;
        std::string error;
        JAGE_CHECK(pr.open(project, error));
        if (pr.settings().find("player") == nullptr) pr.settings().as_object().emplace_back("player", j::Value(j::Object{}));
        pr.settings().find("player")->as_object().emplace_back("modules", j::Value(j::Array{j::Value("mods/dynamic.dll"), j::Value("mods/static.dll")}));
        JAGE_CHECK(pr.save(error));
    }
    const bool windows = host_rid().starts_with("win");
    if (windows) name_libraries(project, host_rid(), {{"plugin.dll", pe_importing({"KERNEL32.dll", "MSVCP140.dll"}, {})}});
    const b::BuildResult r = build(project, make_rid_runtime(p::join(dir, "runtime")), p::join(dir, "out"));
    const auto said = [&](std::string_view what) { return std::ranges::count_if(r.warnings, [&](const std::string& w) { return w.find(what) != std::string::npos; }); };
    for (const std::string& w : r.warnings) std::printf("    warning: %s\n", w.c_str());
    JAGE_CHECK(said("/dynamic.dll imports VCRUNTIME140.dll, MSVCP140.dll: a machine without Microsoft's Visual C++ redistributable cannot load it") == 1);
    JAGE_CHECK(said("static.dll imports") == 0);
    JAGE_CHECK(said("the native library plugin.dll of player.native_libraries imports MSVCP140.dll: a machine without") == (windows ? 1 : 0));
}

// The default symbols folder keeps the newest kKeptSymbolBuilds builds: a build removes the earlier ones beyond them and says so; a folder named with --symbols keeps every one.
JAGE_TEST(code, the_default_symbols_folder_keeps_the_newest_builds) {
    const jage::test::TempDir temp("build-symbols-kept", false);
    const std::string dir = temp.path(), project = make_project(p::join(dir, "game")), runtime = make_runtime(p::join(dir, "runtime"));
    JAGE_CHECK(p::create_directories(p::join(runtime, "symbols")) && p::write_text(p::join(runtime, "symbols/jage-player.pdb"), "the player's symbols"));
    // nine earlier builds in the order of their ids, and a folder of another name, which stays
    const auto seed = [&](const std::string& symbols) {
        std::vector<std::string> ids;
        for (int i = 0; i < 9; ++i) {
            ids.push_back(std::string(63, '0') + static_cast<char>('1' + i));
            JAGE_CHECK(p::create_directories(p::join(symbols, ids.back())) && p::write_text(p::join(symbols, ids.back() + "/jage-player.pdb"), "an earlier build's"));
        }
        JAGE_CHECK(p::create_directories(p::join(symbols, "notes")));
        return ids;
    };
    const auto names = [](const std::string& symbols) {
        std::vector<p::FileInfo> entries;
        JAGE_CHECK(p::list_directory(symbols, entries));
        std::set<std::string> out;
        for (const p::FileInfo& e : entries) out.insert(e.name);
        return out;
    };
    const std::string symbols = p::join(dir, "builds/symbols");
    const std::vector<std::string> ids = seed(symbols);
    const b::BuildResult r = build(project, runtime, p::join(dir, "builds/out"));
    JAGE_CHECK(r.runtime_symbols.size() == 1 && r.runtime_symbols[0] == p::join(p::join(symbols, r.build_id), "jage-player.pdb") && p::exists(r.runtime_symbols[0]));
    std::set<std::string> want{"notes", r.build_id};
    want.insert(ids.begin() + 2, ids.end());
    JAGE_CHECK(names(symbols) == want);
    JAGE_CHECK(std::ranges::count_if(r.notes, [&](const std::string& n) { return n == "removed the symbols of 2 earlier builds from " + symbols + ", which keeps the newest 8 (--symbols <folder> keeps every build's)"; }) == 1);
    // the store a caller names keeps all ten
    const std::string store = p::join(dir, "store");
    (void)seed(store);
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = p::join(dir, "builds/named");
    o.runtime = runtime;
    o.symbols = store;
    b::BuildResult named;
    std::string error;
    JAGE_CHECK(listed_build(o, named, error));
    JAGE_CHECK(names(store).size() == 11 && names(store).contains(named.build_id) && named.notes.end() == std::ranges::find_if(named.notes, [](const std::string& n) { return n.starts_with("removed the symbols"); }));
}

// Acceptance: player.steam_app_id is validated, signed into a client manifest, refuses 480 in release, allows 480 in development, and is ignored on servers.
JAGE_TEST(code, steam_app_id_is_validated_signed_and_refuses_spacewar_in_release) {
    std::uint32_t id = 0;
    std::string error;
    JAGE_CHECK(b::steam_app_id(parse(R"({"player": {}})"), id, error) && id == 0);
    JAGE_CHECK(b::steam_app_id(parse(R"({"player": {"steam_app_id": 446170}})"), id, error) && id == 446170u);
    JAGE_CHECK(!b::steam_app_id(parse(R"({"player": {"steam_app_id": 0}})"), id, error));
    JAGE_CHECK(!b::steam_app_id(parse(R"({"player": {"steam_app_id": -1}})"), id, error));
    JAGE_CHECK(!b::steam_app_id(parse(R"({"player": {"steam_app_id": "446170"}})"), id, error));

    const jage::test::TempDir dir_tmp("build-steam-app-id", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_rid_runtime(p::join(dir, "runtime"));
    const auto set_steam_id = [&](const std::string& project, std::int64_t app_id) {
        jage::scene::Project pr;
        std::string err;
        JAGE_CHECK(pr.open(project, err));
        if (pr.settings().find("player") == nullptr) pr.settings().as_object().emplace_back("player", j::Value(j::Object{}));
        pr.settings().find("player")->as_object().emplace_back("steam_app_id", j::Value(app_id));
        JAGE_CHECK(pr.save(err));
    };

    // client build writes steam_app_id into the signed manifest and GameSetup reads it back
    const std::string p_ok = make_project(p::join(dir, "p-ok")), out_ok = p::join(dir, "out-ok");
    set_steam_id(p_ok, 446170);
    (void)build(p_ok, runtime, out_ok);
    b::Content c;
    b::GameSetup setup;
    JAGE_CHECK(c.begin_game(layout(out_ok), b::trusted_manifest_key(), p::join(dir, "state-ok"), setup, error));
    JAGE_CHECK(setup.steam_app_id == 446170u);

    // release build refuses Spacewar 480
    const std::string p_480 = make_project(p::join(dir, "p-480"));
    set_steam_id(p_480, 480);
    JAGE_CHECK(refused(p_480, runtime, p::join(dir, "out-480"), "480 (the Spacewar test id)"));

    // development build allows 480
    b::BuildOptions dev_opt;
    dev_opt.project = p_480;
    dev_opt.platform = b::host_platform();
    dev_opt.runtime = runtime;
    dev_opt.out = p::join(dir, "out-dev-480");
    dev_opt.development = true;
    b::BuildResult dev_res;
    JAGE_CHECK(b::build_project(dev_opt, dev_res, error));
    b::Content c_dev;
    b::GameSetup setup_dev;
    JAGE_CHECK(c_dev.begin_game(layout(dev_opt.out), b::trusted_manifest_key(), p::join(dir, "state-dev"), setup_dev, error));
    JAGE_CHECK(setup_dev.steam_app_id == 480u && setup_dev.development);

    // server build ignores player.steam_app_id and records a note
    JAGE_CHECK(p::write_file(p::join(dir, "Game.dll"), std::vector<std::uint8_t>(1024, 9)));
    const b::BuildResult srv = build(p_ok, runtime, p::join(dir, "out-srv"), {p::join(dir, "Game.dll")}, true);
    JAGE_CHECK(std::any_of(srv.notes.begin(), srv.notes.end(), [](const std::string& x) { return x.find("a server build does not enforce a Steam client app id") != std::string::npos; }));

    // a server build reads no Steam setting: a value a client build refuses passes with the same note
    const std::string p_bad = make_project(p::join(dir, "p-bad"));
    set_steam_id(p_bad, -7);
    JAGE_CHECK(refused(p_bad, runtime, p::join(dir, "out-bad"), "player.steam_app_id is a positive 32-bit Steam application id"));
    const b::BuildResult srv_bad = build(p_bad, runtime, p::join(dir, "out-srv-bad"), {p::join(dir, "Game.dll")}, true);
    JAGE_CHECK(std::any_of(srv_bad.notes.begin(), srv_bad.notes.end(), [](const std::string& x) { return x.find("a server build does not enforce a Steam client app id") != std::string::npos; }));

    // a client that places Steam's library and sets no id is told that it starts without the gate; with the id the note is gone
    std::vector<std::uint8_t> plugin;
    JAGE_CHECK(p::read_file(JAGE_TESTPLUGIN_FILE, plugin));
    const std::string steam_file = b::host_platform() == "windows" ? "steam_api64.dll" : b::host_platform() == "macos" ? "libsteam_api.dylib" : "libsteam_api.so";
    const auto ungated = [&](const b::BuildResult& r) {
        return std::any_of(r.notes.begin(), r.notes.end(), [&](const std::string& x) { return x == "the build places " + steam_file + " and the project sets no player.steam_app_id: this client starts without the Steam startup gate"; });
    };
    const std::string p_lib = make_project(p::join(dir, "p-lib"));
    name_libraries(p_lib, host_rid(), {{steam_file, plugin}});
    JAGE_CHECK(ungated(build(p_lib, runtime, p::join(dir, "out-lib"))));
    set_steam_id(p_lib, 446170);
    JAGE_CHECK(!ungated(build(p_lib, runtime, p::join(dir, "out-lib-id"))));
    JAGE_CHECK(!ungated(build(p_ok, runtime, p::join(dir, "out-ok-2"))));

    // desktop-only rule: applies to windows, macos, linux clients only; false for servers, android, ios, and external platforms
    JAGE_CHECK(b::steam_gate_applies("windows", false) && b::steam_gate_applies("macos", false) && b::steam_gate_applies("linux", false));
    JAGE_CHECK(!b::steam_gate_applies("windows", true) && !b::steam_gate_applies("macos", true) && !b::steam_gate_applies("linux", true));
    JAGE_CHECK(!b::steam_gate_applies("android", false) && !b::steam_gate_applies("ios", false) && !b::steam_gate_applies("external", false));

    // non-desktop client build (mobile/external) drops player.steam_app_id, emits the desktop-only note, and does not refuse 480
    struct NonDesktopExporter final : public b::Exporter {
        std::string_view name() const override { return "mobile"; }
        std::string_view display_name() const override { return "Mobile"; }
        std::string_view family() const override { return "mobile"; }
        bool server() const override { return false; }
    protected:
        struct Job final : public b::ExportJob {
            bool runtime_file(std::string_view rel, b::LayoutFile& f) const override {
                if (rel == "jage-player") { f.path = "jage-player"; f.executable = true; return true; }
                return b::ExportJob::runtime_file(rel, f);
            }
        };
        std::unique_ptr<b::ExportJob> make_job() const override { return std::make_unique<Job>(); }
    };
    static const NonDesktopExporter mob_exp;
    JAGE_CHECK(b::register_exporter(mob_exp));
    const std::string mob_rt = p::join(dir, "runtime-mob");
    JAGE_CHECK(p::create_directories(mob_rt));
    JAGE_CHECK(p::write_text(p::join(mob_rt, "runtime.json"), "{\"platform\": \"mobile\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(mob_rt, "jage-player"), "stand-in player"));
    JAGE_CHECK(p::write_text(p::join(mob_rt, "runtime-notices.json"), R"({"version": 1, "platform": "mobile", "entries": [{"name": "Mobile", "feature": "", "text": "notice\n"}]})"));
    b::BuildOptions mob_opt;
    mob_opt.project = p_ok;
    mob_opt.platform = "mobile";
    mob_opt.runtime = mob_rt;
    mob_opt.out = p::join(dir, "out-mob");
    b::BuildResult mob_res;
    jage::test::check(b::build_project(mob_opt, mob_res, error), error.c_str());
    b::Content c_mob;
    b::GameSetup setup_mob;
    JAGE_CHECK(c_mob.begin_game(mob_res.layout, b::trusted_manifest_key(), p::join(dir, "state-mob"), setup_mob, error));
    JAGE_CHECK(setup_mob.steam_app_id == 0u);
    JAGE_CHECK(std::any_of(mob_res.notes.begin(), mob_res.notes.end(), [](const std::string& x) {
        return x.find("player.steam_app_id is the desktop client's: a Mobile build does not enforce a Steam client app id") != std::string::npos;
    }));
    mob_opt.project = p_480;
    mob_opt.out = p::join(dir, "out-mob-480");
    b::BuildResult mob_480_res;
    JAGE_CHECK(b::build_project(mob_opt, mob_480_res, error));
    mob_opt.project = p_bad;
    mob_opt.out = p::join(dir, "out-mob-bad");
    b::BuildResult mob_bad_res;
    JAGE_CHECK(b::build_project(mob_opt, mob_bad_res, error));
    b::unregister_exporter("mobile");
    (void)p::remove_directory(dir);
}

// A client build packs a set per font with its table and list and warns once without a recorded list; a server has none.
JAGE_TEST(glyph_pages, a_client_build_packs_a_set_per_font_with_its_table_and_list) {
    const jage::test::TempDir dir_tmp_36("build-glyph-pages", false);
    const std::string& dir = dir_tmp_36.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    add_glyph_fixtures(project);
    const std::string out = p::join(dir, "out");
    const b::BuildResult r1 = build(project, runtime, out);
    std::size_t warned = 0;
    for (const std::string& w : r1.warnings) if (w.find("no recorded glyph list") != std::string::npos) {
        ++warned;
        JAGE_CHECK(w.find("assets/fonts/STIXGeneral.otf") != std::string::npos && w.find("Hebrew") == std::string::npos);
    }
    JAGE_CHECK(warned == 1 && r1.glyph_sets == 2 && r1.glyph_set_bytes > 0);
    // the pack's table, its sets and the list are what the stage derived: each set equal to one built now from the same list
    b::Content c;
    std::string error;
    JAGE_CHECK(c.open(out, key_of(out), error));
    std::vector<std::uint8_t> table_bytes, list_bytes;
    JAGE_CHECK(c.read(jage::assets::kGlyphTablePath, table_bytes, error) && c.read(jage::assets::kGlyphListPath, list_bytes, error));
    std::string project_table;
    JAGE_CHECK(p::read_text(p::join(project, jage::assets::kGlyphTablePath), project_table) && project_table == std::string(table_bytes.begin(), table_bytes.end()));
    jage::assets::GlyphTable table;
    JAGE_CHECK(jage::assets::parse_glyph_table(project_table, table, error) && table.sets.size() == 2 && table.sets[0].file == "assets/fonts/NotoSansHebrew.ttf");
    const std::vector<jage::assets::GlyphRun> runs = jage::ui::localization_glyph_runs(project);
    std::uint16_t sum_glyph = 0, stix_count = 0;
    std::uint64_t stix_id = 0;
    for (const jage::assets::GlyphTableEntry& e : table.sets) {
        std::vector<std::uint8_t> font_bytes, packed;
        jage::assets::Font font;
        JAGE_CHECK(p::read_file(p::join(project, e.file), font_bytes) && font.load(font_bytes, error) && jage::core::sha256(font_bytes) == e.font);
        JAGE_CHECK(c.read("cache/derived/" + e.key.hex().substr(0, 2) + "/" + e.key.hex(), packed, error));
        const bool whole = jage::assets::glyph_set_whole(font);
        const std::vector<std::uint16_t> list = jage::assets::glyph_set_list(font, jage::assets::glyph_font_id(e.font), whole, {}, runs);
        jage::assets::GlyphPageSet now;
        JAGE_CHECK(jage::assets::build_glyph_pages(font, e.font, 0, list, {}, now, error) && jage::assets::write_glyph_pages(now) == packed && e.glyphs == list.size());
        JAGE_CHECK(e.key == jage::assets::glyph_pages_key(e.font, 0, font.has_color(), list));
        std::printf("    %s: %u of %u glyphs (%s), %zu bytes in the pack\n", e.file.c_str(), e.glyphs, font.glyph_count(), whole ? "whole" : "the list", packed.size());
        if (e.file.ends_with("STIXGeneral.otf")) {
            JAGE_CHECK(!whole && now.find(font.glyph_index(0x2211)) != nullptr && now.find(font.glyph_index(0x221A)) != nullptr);
            sum_glyph = font.glyph_index(0x2295);  // drawn by a census, in no table and not in Latin-1
            stix_count = static_cast<std::uint16_t>(e.glyphs);
            stix_id = jage::assets::glyph_font_id(e.font);
            JAGE_CHECK(sum_glyph != 0 && now.find(sum_glyph) == nullptr);
        } else {
            JAGE_CHECK(whole && e.glyphs + 1 == std::uint32_t{font.glyph_count()});
        }
    }
    std::vector<jage::assets::GlyphUse> listed;
    JAGE_CHECK(jage::assets::read_glyph_list(list_bytes, listed, error) && listed.empty());
    // a recorded list: the large font's set grows by its glyph, a record of a font the project has not drops out, no warning
    const std::vector<jage::assets::GlyphUse> recorded{{stix_id, sum_glyph}, {stix_id ^ 1, 7}};
    std::vector<jage::assets::GlyphUse> sorted = recorded;
    std::sort(sorted.begin(), sorted.end());
    JAGE_CHECK(p::write_file(p::join(project, jage::assets::kGlyphListPath), jage::assets::write_glyph_list(sorted)));
    const b::BuildResult r2 = build(project, runtime, p::join(dir, "out2"));
    for (const std::string& w : r2.warnings) JAGE_CHECK(w.find("no recorded glyph list") == std::string::npos);
    JAGE_CHECK(p::read_file(p::join(project, jage::assets::kGlyphListPath), list_bytes) && jage::assets::read_glyph_list(list_bytes, listed, error));
    JAGE_CHECK((listed == std::vector<jage::assets::GlyphUse>{{stix_id, sum_glyph}}));
    JAGE_CHECK(p::read_text(p::join(project, jage::assets::kGlyphTablePath), project_table) && jage::assets::parse_glyph_table(project_table, table, error));
    JAGE_CHECK(table.sets.size() == 2 && table.sets[1].glyphs == stix_count + 1u);
    // a server ships no glyph pages
    const b::BuildResult server = build(project, runtime, p::join(dir, "server"), {}, true);
    JAGE_CHECK(server.glyph_sets == 0);
    (void)p::remove_directory(dir);
}

// Shipped default faces derive at 48 px/em with radius 6 while project font assets keep 32 px/em with radius 4.
JAGE_TEST(glyph_pages, default_faces_derive_at_forty_eight_px_and_project_faces_at_thirty_two) {
    const jage::test::TempDir dir_tmp("build-glyph-default-48", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string fonts_out = p::join(runtime, "fonts");
    JAGE_CHECK(p::create_directories(fonts_out));
    std::vector<std::uint8_t> noto_bytes;
    JAGE_CHECK(p::read_file(p::join(jage::ui::engine_font_directory(), "NotoSans-Regular.ttf"), noto_bytes));
    JAGE_CHECK(p::write_file(p::join(fonts_out, "NotoSans-Regular.ttf"), noto_bytes));
    const std::string project = make_project(p::join(dir, "project"));
    add_glyph_fixtures(project);
    b::detail::GlyphStageInput in;
    in.root = project;
    in.runtime = runtime;
    in.project_fonts = {"fonts/NotoSansHebrew.ttf"};
    b::detail::GlyphStageOutput out;
    std::string error;
    JAGE_CHECK(b::detail::glyph_stage(in, out, error));
    bool saw_default = false, saw_project = false;
    for (const jage::assets::GlyphTableEntry& e : out.table.sets) {
        const std::string rel = "cache/derived/" + e.key.hex().substr(0, 2) + "/" + e.key.hex();
        const auto it = std::find_if(out.sets.begin(), out.sets.end(), [&](const auto& pair) { return pair.first == rel; });
        JAGE_CHECK(it != out.sets.end());
        if (it == out.sets.end()) continue;
        jage::assets::GlyphPageSet set;
        JAGE_CHECK(jage::assets::read_glyph_pages(it->second, set, error));
        if (e.file == "fonts/NotoSans-Regular.ttf") {
            saw_default = true;
            JAGE_CHECK(set.sdf_size == jage::ui::kDefaultFaceSdfSize && set.radius == jage::ui::kDefaultFaceSdfRadius);
        } else if (e.file == "assets/fonts/NotoSansHebrew.ttf") {
            saw_project = true;
            JAGE_CHECK(set.sdf_size == jage::assets::kGlyphSdfSize && set.radius == jage::assets::kGlyphSdfRadius);
        }
    }
    JAGE_CHECK(saw_default && saw_project);
}

// A glyph list over the page caps builds: its first glyphs up to the caps, one Warning with both numbers, the same bytes twice.
JAGE_TEST(glyph_pages, a_list_over_the_page_cap_builds_with_one_warning_and_the_same_bytes) {
    const jage::test::TempDir dir_tmp_37("build-glyph-cap", false);
    const std::string& dir = dir_tmp_37.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    std::vector<std::uint8_t> sets[2];
    std::size_t warned[2] = {0, 0};
    std::uint32_t taken = 0;
    std::size_t listed = 0;
    std::string warning;
    for (int run = 0; run < 2; ++run) {
        const std::string project = make_project(p::join(dir, "project" + std::to_string(run)));
        add_glyph_fixtures(project);
        b::detail::GlyphStageInput in;
        in.root = project;
        in.runtime = runtime;
        in.project_fonts = {"fonts/NotoSansHebrew.ttf"};
        in.params.page_size = 64;  // a few glyphs a page: the cap is reached cheaply
        b::detail::GlyphStageOutput out;
        std::string error;
        JAGE_CHECK(b::detail::glyph_stage(in, out, error));
        for (const std::string& w : out.warnings) if (w.find("assets/fonts/NotoSansHebrew.ttf takes the first") != std::string::npos) { ++warned[run]; warning = w; }
        for (const jage::assets::GlyphTableEntry& e : out.table.sets) if (e.file == "assets/fonts/NotoSansHebrew.ttf") taken = e.glyphs;
        for (const auto& [path, bytes] : out.sets) sets[run].insert(sets[run].end(), bytes.begin(), bytes.end());
        if (run == 0) {
            jage::assets::Font f;
            std::vector<std::uint8_t> fb;
            JAGE_CHECK(p::read_file(p::join(project, "assets/fonts/NotoSansHebrew.ttf"), fb) && f.load(fb, error));
            listed = jage::assets::glyph_set_list(f, jage::assets::glyph_font_id(jage::core::sha256(fb)), true, {}, {}).size();
        }
    }
    const std::string numbers = "the first " + std::to_string(taken) + " of the " + std::to_string(listed) + " glyphs";
    std::printf("    %s\n    taken %u of %zu; warnings %zu and %zu; the two builds' sets %s\n", warning.c_str(), taken, listed, warned[0], warned[1], sets[0] == sets[1] ? "equal" : "differ");
    JAGE_CHECK(warned[0] == 1 && warned[1] == 1 && taken > 0 && taken < listed && warning.find(numbers) != std::string::npos && !sets[0].empty() && sets[0] == sets[1]);
    (void)p::remove_directory(dir);
}

// Derived sets whose in-memory pages pass the process budget emit one Warning naming the contributing faces and the sum without failing the build.
JAGE_TEST(glyph_pages, glyph_stage_warns_once_with_faces_and_sum_when_sets_pass_process_budget) {
    const jage::test::TempDir dir_tmp_38("build-glyph-budget", false);
    const std::string& dir = dir_tmp_38.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    add_glyph_fixtures(project);
    b::detail::GlyphStageInput in;
    in.root = project;
    in.runtime = runtime;
    in.project_fonts = {"fonts/NotoSansHebrew.ttf", "fonts/STIXGeneral.otf"};
    in.params.page_size = 64;  // each R8 page is 4,096 bytes
    in.process_budget = 2048;  // below a single page, so the stage's sets pass the budget
    b::detail::GlyphStageOutput out;
    std::string error;
    JAGE_CHECK(b::detail::glyph_stage(in, out, error));
    std::size_t budget_warnings = 0;
    std::string budget_warning;
    for (const std::string& w : out.warnings) {
        if (w.find("over the process budget") != std::string::npos) {
            ++budget_warnings;
            budget_warning = w;
        }
    }
    std::printf("    adopted_bytes=%llu budget=%zu warnings=%zu: %s\n",
                static_cast<unsigned long long>(out.adopted_bytes), in.process_budget, budget_warnings, budget_warning.c_str());
    JAGE_CHECK(out.adopted_bytes > in.process_budget);
    JAGE_CHECK(budget_warnings == 1);
    JAGE_CHECK(budget_warning.find("assets/fonts/NotoSansHebrew.ttf") != std::string::npos);
    JAGE_CHECK(budget_warning.find("assets/fonts/STIXGeneral.otf") != std::string::npos);
    JAGE_CHECK(budget_warning.find(std::to_string(out.adopted_bytes)) != std::string::npos);
    JAGE_CHECK(budget_warning.find(std::to_string(in.process_budget)) != std::string::npos);
    (void)p::remove_directory(dir);
}

namespace {

constexpr const char* kFontFiles[] = {"NotoSansSC-Regular.otf", "NotoSansJP-Regular.otf", "NotoSansTC-Regular.otf", "NotoSansKR-Regular.otf", "NotoSansThai-Regular.ttf",
                                      "Noto-COLRv1.ttf", "OFL-NotoSansCJK.txt", "OFL-NotoEmoji.txt", "OFL-NotoSansThai.txt", "Roboto-Regular.ttf", "LICENSE-Roboto.txt"};

// A stand-in runtime with the font library's files (stand-in bytes, or the library's own where `real` names them).
std::string make_font_runtime(const std::string& root, std::initializer_list<const char*> real = {}) {
    make_runtime(root);
    JAGE_CHECK(p::create_directories(p::join(root, "fonts")));
    for (const char* f : kFontFiles) {
        std::vector<std::uint8_t> bytes(64, 0x21);
        if (std::find_if(real.begin(), real.end(), [&](const char* r) { return std::string_view(r) == f; }) != real.end()) JAGE_CHECK(p::read_file(p::join(jage::ui::engine_font_directory(), f), bytes));
        JAGE_CHECK(p::write_file(p::join(root, "fonts/" + std::string(f)), bytes));
    }
    return root;
}

// A localisation source with one term per text, every language enabled.
void add_strings(const std::string& project, const std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>>& languages) {
    jage::text::LocalizationSource source;
    for (const auto& [code, terms] : languages) {
        (void)source.add_language(code);
        for (const auto& [key, value] : terms) {
            if (source.term(key) == nullptr) (void)source.define(key);
            source.table(code)->entry(key).value = value;
        }
    }
    std::string error;
    JAGE_CHECK(source.save(p::join(project, "localization"), error));
}

void set_font_setting(const std::string& project, std::string_view fonts_json) {
    jage::scene::Project settings;
    std::string error;
    JAGE_CHECK(settings.open(project, error));
    settings.settings().set("build", parse("{\"fonts\": " + std::string(fonts_json) + "}"));
    JAGE_CHECK(settings.save(error));
}

// The font library's files a build's layout holds, by name.
std::vector<std::string> shipped_fonts(const std::string& out) {
    std::vector<std::string> all, found;
    files_of(out, "", all);
    for (const std::string& f : all) {
        const std::size_t at = f.rfind("fonts/");
        if (at != std::string::npos && (at == 0 || f[at - 1] == '/')) found.push_back(f.substr(at + 6));
    }
    std::sort(found.begin(), found.end());
    return found;
}

std::string joined(const std::vector<std::string>& names) {
    std::string s;
    for (const std::string& n : names) s += (s.empty() ? "" : " ") + n;
    return s;
}

}  // namespace

// Acceptance: a Latin-only project ships NotoSansSC (its Latin face) and Roboto, and none of the CJK, Thai and emoji faces of other languages; a disabled ko ships no KR.
JAGE_TEST(fonts, a_latin_only_project_ships_no_fallback_face_of_another_language) {
    const jage::test::TempDir tmp("build-fonts-latin", false);
    const std::string& dir = tmp.path();
    const std::string runtime = make_font_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    add_strings(project, {{"en", {{"title", "Trade winds"}}}, {"de", {{"title", "Handelswinde"}}}, {"ko", {{"title", "\xEB\xAC\xB4\xEC\x97\xAD\xED\x92\x8D"}}}});
    {
        // a disabled language: the game never shows it, so it needs no face and its strings are not checked
        jage::text::LocalizationSource source;
        std::string error;
        JAGE_CHECK(source.load(p::join(project, "localization"), error));
        for (jage::text::LanguageDefinition& l : source.languages) if (l.code == "ko") l.enabled = false;
        JAGE_CHECK(source.save(p::join(project, "localization"), error));
    }
    const std::string out = p::join(dir, "out");
    const b::BuildResult r = build(project, runtime, out);
    const std::string shipped = joined(shipped_fonts(out));
    std::printf("    shipped: %s\n", shipped.c_str());
    for (const std::string& w : r.warnings) JAGE_CHECK(!w.starts_with("fonts: "));
    JAGE_CHECK(shipped == "LICENSE-Roboto.txt NotoSansSC-Regular.otf OFL-NotoSansCJK.txt Roboto-Regular.ttf");
    JAGE_CHECK(std::any_of(r.notes.begin(), r.notes.end(), [](const std::string& n) { return n.find("fonts: ships NotoSansSC-Regular.otf, NotoSans-Regular.ttf, NotoSans-Bold.ttf for the languages de, en; leaves out") == 0; }));
    (void)p::remove_directory(dir);
}

// Acceptance: Japanese among the localisation's languages ships NotoSansJP; build.fonts adds languages and the emoji face; typed text ships every face.
JAGE_TEST(fonts, a_project_with_japanese_ships_noto_sans_jp_and_the_setting_adds_faces) {
    // the codes as a table or a setting may write them: a region (ja-JP) and the underscore form (zh_TW)
    const jage::test::TempDir tmp("build-fonts-ja", false);
    const std::string& dir = tmp.path();
    const std::string runtime = make_font_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    add_strings(project, {{"en", {{"title", "Trade winds"}}}, {"ja-JP", {{"title", "\xE8\xB2\xBF\xE6\x98\x93\xE9\xA2\xA8"}}}});
    (void)build(project, runtime, p::join(dir, "ja"));
    std::string shipped = joined(shipped_fonts(p::join(dir, "ja")));
    std::printf("    ja: %s\n", shipped.c_str());
    JAGE_CHECK(shipped == "LICENSE-Roboto.txt NotoSansJP-Regular.otf NotoSansSC-Regular.otf OFL-NotoSansCJK.txt Roboto-Regular.ttf");
    set_font_setting(project, R"({"languages": ["zh_TW", "th"], "emoji": true})");
    const b::BuildResult set = build(project, runtime, p::join(dir, "set"));
    JAGE_CHECK(std::none_of(set.warnings.begin(), set.warnings.end(), [](const std::string& w) { return w.starts_with("build.fonts.languages"); }));
    shipped = joined(shipped_fonts(p::join(dir, "set")));
    std::printf("    ja-JP, zh_TW, th, emoji: %s\n", shipped.c_str());
    JAGE_CHECK(shipped == "LICENSE-Roboto.txt Noto-COLRv1.ttf NotoSansJP-Regular.otf NotoSansSC-Regular.otf NotoSansTC-Regular.otf NotoSansThai-Regular.ttf "
                          "OFL-NotoEmoji.txt OFL-NotoSansCJK.txt OFL-NotoSansThai.txt Roboto-Regular.ttf");
    // a code that names no face is a warning, the build goes on
    set_font_setting(project, R"({"languages": ["jp"]})");
    const b::BuildResult typo = build(project, runtime, p::join(dir, "typo"));
    JAGE_CHECK(std::count_if(typo.warnings.begin(), typo.warnings.end(), [](const std::string& w) { return w.starts_with("build.fonts.languages: \"jp\" adds no face"); }) == 1);
    set_font_setting(project, R"({"players_type_text": true})");
    (void)build(project, runtime, p::join(dir, "typed"));
    JAGE_CHECK(shipped_fonts(p::join(dir, "typed")).size() == std::size(kFontFiles));
    set_font_setting(project, R"({"languages": "ja"})");
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = p::join(dir, "refused");
    o.runtime = runtime;
    b::BuildResult refused;
    std::string error;
    JAGE_CHECK(!listed_build(o, refused, error) && error == "build.fonts.languages is not an array of language codes");
    (void)p::remove_directory(dir);
}

JAGE_TEST(fonts, a_runtime_that_names_the_engines_fonts_ships_the_same_files_as_one_that_holds_them) {
    const jage::test::TempDir tmp("build-fonts-engine", false);
    const std::string& dir = tmp.path();
    const std::string holds = make_runtime(p::join(dir, "holds")), names = make_runtime(p::join(dir, "names"));
    // what an installed engine's own runtime is: the player without the fonts, which the engine has once
    std::string json;
    JAGE_CHECK(p::read_text(p::join(names, "runtime.json"), json) && json.starts_with("{") && p::write_text(p::join(names, "runtime.json"), "{\"engine_files\": [\"fonts\"], " + json.substr(1)));
    JAGE_CHECK(p::create_directories(p::join(holds, "fonts")) && !p::exists(p::join(names, "fonts")));
    std::vector<p::FileInfo> library;
    JAGE_CHECK(p::list_directory(jage::ui::engine_font_directory(), library));
    // the editor's own Arabic text face is no game's
    for (const p::FileInfo& f : library)
        if (!f.directory && f.name.find("Naskh") == std::string::npos) JAGE_CHECK(p::copy_file(p::join(jage::ui::engine_font_directory(), f.name), p::join(holds, "fonts/" + f.name)));
    const std::string project = make_project(p::join(dir, "project"));
    add_strings(project, {{"en", {{"title", "Trade winds"}}}, {"ja", {{"title", "\xE8\xB2\xBF\xE6\x98\x93\xE9\xA2\xA8"}}}});
    (void)build(project, holds, p::join(dir, "from-runtime"));
    (void)build(project, names, p::join(dir, "from-engine"));
    const std::vector<std::string> one = shipped_fonts(p::join(dir, "from-runtime")), two = shipped_fonts(p::join(dir, "from-engine"));
    std::printf("    ships %s\n", joined(two).c_str());
    JAGE_CHECK(one == two && std::find(two.begin(), two.end(), "NotoSansJP-Regular.otf") != two.end());
    for (const std::string& f : two) {
        std::vector<std::uint8_t> a, c;
        JAGE_CHECK(p::read_file(p::join(layout(p::join(dir, "from-runtime")), "fonts/" + f), a) && p::read_file(p::join(layout(p::join(dir, "from-engine")), "fonts/" + f), c) && a == c);
    }
    // packed for the feed, a runtime's own fonts stay out: the engine that installs it has them
    if (json.find("\"commit\": \"unknown\"") == std::string::npos) {
        JAGE_CHECK(p::create_directories(p::join(names, "fonts")) && p::write_text(p::join(names, "fonts/NotoSans-Regular.ttf"), "latin"));
        b::ExportPackOptions o;
        o.runtime = names;
        o.out = p::join(dir, "names.jageexport");
        b::ExportPackResult packed;
        std::string error;
        const bool ok = b::pack_export(o, packed, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok && !packed.manifest.files.empty() && std::none_of(packed.manifest.files.begin(), packed.manifest.files.end(), [](const b::ExportFile& f) { return f.path.find("/fonts/") != std::string::npos; }));
    }
}

// A build for this system with an engine without its player part: an installed export package is taken before anything is fetched.
JAGE_TEST(export_package, a_build_takes_the_installed_package_of_this_system_before_it_fetches_the_player) {
    const jage::test::TempDir tmp("build-installed-player", false);
    const std::string runtime = make_runtime(tmp.child("runtime")), home = tmp.child("home");
    static std::atomic<int> asked{0};
    asked = 0;
    std::string before;
    const bool had = p::get_env("JAGE_EXPORT_HOME", before);
    JAGE_CHECK(p::set_env("JAGE_EXPORT_HOME", home));
    jage::core::set_engine_part_provider({[](std::string_view part) { return part == b::kPartPlayer; }, [](std::string_view, std::string& why) { ++asked; why = "this machine has no network"; return false; }});
    b::BuildOptions o;
    o.project = make_project(tmp.child("project"));
    o.platform = b::host_platform();
    o.out = tmp.child("out");
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!listed_build(o, r, error) && error == "this machine has no network" && asked == 1);
    b::ExportPackOptions po;
    po.runtime = runtime;
    po.out = tmp.child("player.jageexport");
    b::ExportPackResult packed;
    b::ExportInstallOptions io;
    io.from = po.out;
    b::InstalledExport x;
    if (b::engine_commit_name() != "unknown") {
        const bool ok = b::pack_export(po, packed, error) && b::install_export(io, x, error) && listed_build(o, r, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok && asked == 1);
    }
    jage::core::set_engine_part_provider({});
    if (had) (void)p::set_env("JAGE_EXPORT_HOME", before);
    else (void)p::unset_env("JAGE_EXPORT_HOME");
}

// A localised string with characters no shipped face holds warns with its key and code points, bounded; declaring them ends the warnings.
JAGE_TEST(fonts, a_string_no_shipped_font_covers_warns_with_its_key_and_code_points) {
    const jage::test::TempDir tmp("build-fonts-warn", false);
    const std::string& dir = tmp.path();
    const std::string runtime = make_font_runtime(p::join(dir, "runtime"), {"NotoSansSC-Regular.otf", "NotoSansKR-Regular.otf", "Noto-COLRv1.ttf"});
    const std::string project = make_project(p::join(dir, "project"));
    std::vector<std::pair<std::string, std::string>> terms = {{"greeting", "Hello \xED\x95\x9C\xEA\xB5\xAD"}, {"mood", "Fair winds \xF0\x9F\x98\x80"}, {"plain", "Fair winds, \xE8\xB2\xBF\xE6\x98\x93"}};
    for (int i = 0; i < 10; ++i) terms.emplace_back("z" + std::to_string(i), "\xED\x95\x9C");  // after the others: the bound cuts these
    add_strings(project, {{"en", terms}});
    const auto fonts_warnings = [](const b::BuildResult& r) {
        std::vector<std::string> w;
        for (const std::string& x : r.warnings) if (x.starts_with("fonts: ")) w.push_back(x);
        return w;
    };
    const std::vector<std::string> w = fonts_warnings(build(project, runtime, p::join(dir, "out")));
    for (const std::string& x : w) std::printf("    %s\n", x.c_str());
    JAGE_CHECK(w.size() == 9);
    JAGE_CHECK(std::any_of(w.begin(), w.end(), [](const std::string& x) { return x.starts_with("fonts: localization en greeting needs U+D55C, U+AD6D, which no shipped font holds"); }));
    JAGE_CHECK(std::any_of(w.begin(), w.end(), [](const std::string& x) { return x.starts_with("fonts: localization en mood needs U+1F600, which no shipped font holds"); }));
    JAGE_CHECK(std::none_of(w.begin(), w.end(), [](const std::string& x) { return x.find(" plain ") != std::string::npos; }));
    JAGE_CHECK(!w.empty() && w.back() == "fonts: 4 more localised strings need characters no shipped font holds");
    set_font_setting(project, R"({"languages": ["ko"], "emoji": true})");
    JAGE_CHECK(fonts_warnings(build(project, runtime, p::join(dir, "declared"))).empty());
    (void)p::remove_directory(dir);
}

// Latin-only builds cut NotoSansSC deterministically; zh and typed text ship the full face.
JAGE_TEST(fonts, a_latin_only_project_ships_a_subset_of_noto_sans_sc_and_zh_keeps_the_full_face) {
    JAGE_CHECK(jage::assets::font_subsetter_available());
    const jage::test::TempDir tmp("build-fonts-subset", false);
    const std::string& dir = tmp.path();
    const std::string runtime = make_font_runtime(p::join(dir, "runtime"), {"NotoSansSC-Regular.otf", "Roboto-Regular.ttf"});
    std::vector<std::uint8_t> full_bytes;
    JAGE_CHECK(p::read_file(p::join(runtime, "fonts/NotoSansSC-Regular.otf"), full_bytes) && full_bytes.size() > 5000000);
    // Latin-only project: ships the subset (fullwidth Latin dropped consistently with fullwidth digits/punctuation) and keeps whole SC census records
    const std::string latin = make_project(p::join(dir, "latin"));
    add_strings(latin, {{"en", {{"title", "JAGE test game"}, {"label", "Marker width"}}}, {"de", {{"title", "Handelswinde"}}}});
    jage::assets::Font full_font;
    std::string error;
    JAGE_CHECK(full_font.load(full_bytes, error));
    const std::uint64_t full_id = jage::assets::glyph_font_id(jage::core::sha256(full_bytes));
    const std::uint16_t full_a_gid = full_font.glyph_index('A');
    JAGE_CHECK(full_a_gid != 0);
    const std::string list_path = p::join(latin, std::string(jage::assets::kGlyphListPath));
    const std::vector<jage::assets::GlyphUse> initial_uses = {jage::assets::GlyphUse{full_id, full_a_gid}};
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(list_path))) &&
               p::write_file(list_path, jage::assets::write_glyph_list(initial_uses)));
    const b::BuildResult r1 = build(latin, runtime, p::join(dir, "out-latin-1"));
    const b::BuildResult r2 = build(latin, runtime, p::join(dir, "out-latin-2"));
    std::vector<std::uint8_t> cut1, cut2;
    JAGE_CHECK(p::read_file(p::join(layout(p::join(dir, "out-latin-1")), "fonts/NotoSansSC-Regular.otf"), cut1));
    JAGE_CHECK(p::read_file(p::join(layout(p::join(dir, "out-latin-2")), "fonts/NotoSansSC-Regular.otf"), cut2));
    JAGE_CHECK(cut1 == cut2 && cut1.size() < 512u * 1024u);
    jage::assets::Font cut_font;
    JAGE_CHECK(cut_font.load(cut1, error) && cut_font.glyph_count() < 2500);
    JAGE_CHECK(cut_font.glyph_index(0x4E2D) == 0 && cut_font.glyph_index(0xFF21) == 0 && cut_font.glyph_index('A') != 0 && cut_font.glyph_index(0x03A9) != 0 && cut_font.glyph_index(0x0414) != 0);
    // cache/glyphs.list retains the whole face's census record for jage play and the editor alongside the cut face's remapped record
    std::vector<std::uint8_t> list_after;
    std::vector<jage::assets::GlyphUse> uses_after;
    JAGE_CHECK(p::read_file(list_path, list_after) && jage::assets::read_glyph_list(list_after, uses_after, error));
    const std::uint64_t cut_id = jage::assets::glyph_font_id(jage::core::sha256(cut1));
    JAGE_CHECK(std::any_of(uses_after.begin(), uses_after.end(), [&](const jage::assets::GlyphUse& u) { return u.font == full_id && u.glyph == full_a_gid; }));
    JAGE_CHECK(std::any_of(uses_after.begin(), uses_after.end(), [&](const jage::assets::GlyphUse& u) { return u.font == cut_id; }));
    JAGE_CHECK(std::any_of(r1.notes.begin(), r1.notes.end(), [](const std::string& n) { return n.starts_with("fonts: cut NotoSansSC-Regular.otf from "); }));
    JAGE_CHECK(std::any_of(r2.notes.begin(), r2.notes.end(), [](const std::string& n) { return n.starts_with("fonts: cut NotoSansSC-Regular.otf from "); }));
    // zh-Hans project keeps the full SC face
    const std::string zh = make_project(p::join(dir, "zh"));
    add_strings(zh, {{"en", {{"title", "Trade winds"}}}, {"zh-Hans", {{"title", "\xE4\xB8\xAD\xE6\x96\x87"}}}});
    const b::BuildResult rzh = build(zh, runtime, p::join(dir, "out-zh"));
    std::vector<std::uint8_t> zh_bytes;
    JAGE_CHECK(p::read_file(p::join(layout(p::join(dir, "out-zh")), "fonts/NotoSansSC-Regular.otf"), zh_bytes) && zh_bytes == full_bytes);
    JAGE_CHECK(std::none_of(rzh.notes.begin(), rzh.notes.end(), [](const std::string& n) { return n.starts_with("fonts: cut NotoSansSC-Regular.otf"); }));
    // players_type_text keeps the full SC face
    set_font_setting(latin, R"({"players_type_text": true})");
    (void)build(latin, runtime, p::join(dir, "out-typed"));
    std::vector<std::uint8_t> typed_bytes;
    JAGE_CHECK(p::read_file(p::join(layout(p::join(dir, "out-typed")), "fonts/NotoSansSC-Regular.otf"), typed_bytes) && typed_bytes == full_bytes);
    (void)p::remove_directory(dir);
}

// The test game's HUD renders byte-identical with the shipped SC subset and with the full SC face.
JAGE_TEST(fonts, the_test_game_hud_renders_byte_identical_with_the_subset_and_full_sc) {
    const jage::test::TempDir tmp("build-fonts-hud", false);
    const std::string& dir = tmp.path();
    const std::string runtime = make_font_runtime(p::join(dir, "runtime"), {"NotoSansSC-Regular.otf", "Roboto-Regular.ttf"});
    const std::string project = make_project(p::join(dir, "project"));
    (void)build(project, runtime, p::join(dir, "out"));
    const std::string subset_dir = p::join(layout(p::join(dir, "out")), "fonts");
    const std::string full_dir = p::join(runtime, "fonts");
    auto subset_fonts = std::make_shared<jage::ui::FontSet>();
    auto full_fonts = std::make_shared<jage::ui::FontSet>();
    std::string error;
    JAGE_CHECK(jage::ui::load_default_fonts(*subset_fonts, error, subset_dir));
    JAGE_CHECK(jage::ui::load_default_fonts(*full_fonts, error, full_dir));
    jage::ui::add_noto_sc_latin_scripts(*subset_fonts);
    jage::ui::add_noto_sc_latin_scripts(*full_fonts);
    const std::string markup =
        R"(<UI><VisualElement name="hud" style="position: absolute; left: 12px; top: 12px; padding: 6px 10px; background-color: rgba(13, 15, 20, 0.75);">)"
        R"(<Label text="JAGE test game" style="color: #ffffff; font-size: 18px;"/>)"
        R"(<Label text="Marker width 100.0 mm" style="color: #e0e6f0; font-size: 14px;"/>)"
        R"(<Label text=")" "\xCE\x91\xCE\xB2\xCE\xB3 / \xD0\x94\xD0\xB6\xD0\xB8 42.5%" R"(" style="color: #cfd8e3; font-size: 14px;"/>)"
        R"(</VisualElement></UI>)";
    jage::ui::Document doc_sub, doc_full;
    JAGE_CHECK(doc_sub.load_markup(markup) && doc_full.load_markup(markup));
    jage::ui::Painter painter_sub(subset_fonts), painter_full(full_fonts);
    doc_sub.set_size(480, 160);
    doc_sub.set_measure(painter_sub.measure());
    doc_sub.update();
    doc_full.set_size(480, 160);
    doc_full.set_measure(painter_full.measure());
    doc_full.update();
    const jage::ui::Element* hud_sub = doc_sub.find("hud");
    const jage::ui::Element* hud_full = doc_full.find("hud");
    JAGE_CHECK(hud_sub != nullptr && hud_full != nullptr);
    JAGE_CHECK(hud_sub->box().rect.width > 80.f && hud_sub->box().rect.width == hud_full->box().rect.width && hud_sub->box().rect.height == hud_full->box().rect.height);
    jage::rhi::DeviceDesc dd;
    dd.validation = false;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null) {
        std::vector<std::uint8_t> rgba_sub, rgba_full;
        JAGE_CHECK(jage::ui::render_document_to_image(*dev, doc_sub, painter_sub, 480, 160, rgba_sub, error));
        JAGE_CHECK(jage::ui::render_document_to_image(*dev, doc_full, painter_full, 480, 160, rgba_full, error));
        JAGE_CHECK(rgba_sub.size() == 480u * 160u * 4u && rgba_sub == rgba_full);
        bool drew = false;
        for (std::size_t i = 0; i < rgba_sub.size(); i += 4)
            if (rgba_sub[i] > 250 && rgba_sub[i + 1] > 250 && rgba_sub[i + 2] > 250) { drew = true; break; }
        JAGE_CHECK(drew);
        dev->wait_idle();
    }
    (void)p::remove_directory(dir);
}

// The built player executable carries no HarfBuzz subsetter symbols.
JAGE_TEST(fonts, jage_player_runtime_binary_links_no_harfbuzz_symbols) {
    JAGE_CHECK(jage::assets::font_subsetter_available());
    const std::string build_root = p::normalize(p::join(p::executable_directory(), "../../.."));
    std::string player = p::join(build_root, "player/runtime/jage-player");
#if defined(_WIN32)
    player += ".exe";
#endif
    if (!p::exists(player)) return;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(player, bytes) && !bytes.empty());
    const std::string_view view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    JAGE_CHECK(view.find("hb_subset_or_fail") == std::string_view::npos);
    JAGE_CHECK(view.find("hb_subset_input_create_or_fail") == std::string_view::npos);
}

JAGE_TEST(game_packages, two_games_pack_shared_sources_identically_and_ship_without_the_package_folder) {
    const jage::test::TempDir temp("build-game-packages", false);
    const std::string kit = p::join(temp.path(), "kit");
    JAGE_CHECK(p::create_directories(p::join(kit, "assets/fonts")));
    JAGE_CHECK(p::create_directories(p::join(kit, "source")));
    JAGE_CHECK(p::write_text(p::join(kit, "source/Kit.csproj"), "<Project />"));
    JAGE_CHECK(p::write_text(p::join(kit, "assets/fonts/font.txt"), "shared font bytes"));
    JAGE_CHECK(p::write_text(p::join(kit, "assets/style.uss"), "Label { color: red; }"));
    JAGE_CHECK(p::write_text(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0","project":"source/Kit.csproj","assets":"assets","licence":"MIT"})"));
    const std::string runtime = make_runtime(p::join(temp.path(), "runtime"));
    std::vector<std::string> outputs;
    std::vector<std::uint8_t> first_pack;
    std::string error;
    for (const char* name : {"one", "two"}) {
        const std::string project = p::join(temp.path(), name);
        JAGE_CHECK(jage::scene::Project::create(project, name, error));
        std::string text;
        JAGE_CHECK(p::read_text(p::join(project, "project.json"), text));
        j::Value doc = parse(text);
        doc.set("packages", parse(R"([{"name":"kit","version":"1.0","prefix":"toolkit","path":"../kit"}])"));
        jage::scene::Project opened;
        JAGE_CHECK(opened.open(project, error));
        JAGE_CHECK(p::write_text(p::join(project, "project.json"), j::write(doc)));
        JAGE_CHECK(opened.save(error));
        JAGE_CHECK(p::read_text(p::join(project, "project.json"), text));
        JAGE_CHECK(parse(text).find("packages") != nullptr);
        JAGE_CHECK(p::write_text(p::join(project, "packs.json"), R"({"packs":[{"name":"kit","include":[{"folder":"toolkit"}]},{"name":"game","include":[{"all":true}],"exclude":[{"folder":"toolkit"}]}]})"));
        outputs.push_back(p::join(temp.path(), std::string(name) + "-out"));
        const b::BuildResult result = build(project, runtime, outputs.back(), {}, true);
        JAGE_CHECK(!result.build_id.empty());
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(b::layout_directory(outputs.back()), "packs/kit.jagepack"), bytes));
        if (first_pack.empty()) first_pack = bytes;
        else JAGE_CHECK(first_pack == bytes);
    }
    JAGE_CHECK(!first_pack.empty());
    JAGE_CHECK(p::remove_directory(kit));
    for (const auto& out : outputs) {
        b::Content content;
        JAGE_CHECK(content.open(out, b::SigningKey::development().public_hex(), error));
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(content.read("assets/toolkit/fonts/font.txt", bytes, error));
        JAGE_CHECK(std::string(bytes.begin(), bytes.end()) == "shared font bytes");
        const std::string mount = p::join(temp.path(), "mounted");
        content.mount(mount);
        { jage::assets::Database db(mount); JAGE_CHECK(db.open()); JAGE_CHECK(db.find_path("toolkit/fonts/font.txt") != nullptr); }
        p::unmount(mount);
        JAGE_CHECK(!p::exists(p::join(b::layout_directory(out), "PACKAGE_NOTICES.txt")));
    }
    // two games that lock one version of a feed package read it from one store entry and pack it to the same bytes
    namespace pf = package_fixture;
    const std::string feed = p::join(temp.path(), "feed"), home = p::join(temp.path(), "home");
    const pf::EnvVar home_var("JAGE_EXPORT_HOME", home), store_var("JAGE_PACKAGES_DIR", p::join(temp.path(), "store"));
    JAGE_CHECK(pf::publish(feed, {pf::pack(temp.path(), "tone", "1.0.0", "[]", "shared tone bytes")}, home));
    std::vector<std::uint8_t> first_store_pack;
    for (const char* name : {"three", "four"}) {
        const std::string project = p::join(temp.path(), name), out = p::join(temp.path(), std::string(name) + "-out");
        JAGE_CHECK(jage::scene::Project::create(project, name, error));
        JAGE_CHECK(p::write_text(p::join(project, "packs.json"), R"({"packs":[{"name":"tone","include":[{"folder":"tone"}]},{"name":"game","include":[{"all":true}],"exclude":[{"folder":"tone"}]}]})"));
        const std::vector<std::string_view> add = {"add", "tone", "--from", feed, "--project", project};
        JAGE_CHECK(b::package_command(add) == 0);
        std::vector<jage::assets::GamePackage> packages;
        JAGE_CHECK(jage::assets::read_packages(project, packages, error) && packages.size() == 1 && packages[0].source == "feed");
        (void)build(project, runtime, out, {}, true);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(b::layout_directory(out), "packs/tone.jagepack"), bytes) && !bytes.empty());
        if (first_store_pack.empty()) first_store_pack = bytes;
        else JAGE_CHECK(first_store_pack == bytes);
    }
}

// A package's notices reach PACKAGE_NOTICES.txt of the build under its name and version in closure order, and a package that names its
// platforms is refused by a build for another platform, naming the package and the platforms.
JAGE_TEST(game_packages, a_closures_notices_and_platforms_reach_the_build) {
    namespace pf = package_fixture;
    const jage::test::TempDir temp("build-game-packages-notices", false);
    const std::string dir = temp.path(), project = p::join(dir, "game"), runtime = make_runtime(p::join(dir, "runtime"));
    JAGE_CHECK(pf::write(p::join(dir, "base/package.json"), R"({"name":"base","version":"1.0.0","licence":"MIT","assets":"assets","notices":"NOTICES.txt"})"));
    JAGE_CHECK(pf::write(p::join(dir, "base/assets/base.txt"), "base") && pf::write(p::join(dir, "base/NOTICES.txt"), "Base font: OFL-1.1"));
    JAGE_CHECK(pf::write(p::join(dir, "kit/package.json"), R"({"name":"kit","version":"2.1.0","licence":"MIT","assets":"assets","notices":"legal/notices.txt","platforms":["android"],)"
                                                          R"("dependencies":[{"name":"base","range":{"from":"1.0.0","below":"2.0.0"}}]})"));
    JAGE_CHECK(pf::write(p::join(dir, "kit/assets/kit.txt"), "kit") && pf::write(p::join(dir, "kit/legal/notices.txt"), "Kit sound: CC-BY-4.0\r\nKit voice: CC0\r\n"));
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "Game", error));
    for (const char* folder : {"../base", "../kit"}) {
        const std::vector<std::string_view> add = {"add", folder, "--project", project};
        JAGE_CHECK(b::package_command(add) == 0);
    }
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = p::join(dir, "refused");
    o.runtime = runtime;
    o.server = true;
    b::BuildResult refused;
    JAGE_CHECK(!listed_build(o, refused, error) && error.find("package kit 2.1.0 runs on android (its platforms), not on " + b::host_platform()) != std::string::npos);
    JAGE_CHECK(!p::exists(o.out));
    JAGE_CHECK(pf::write(p::join(dir, "kit/package.json"), R"({"name":"kit","version":"2.1.0","licence":"MIT","assets":"assets","notices":"legal/notices.txt","platforms":["android",")" + b::host_platform() +
                                                          R"("],"dependencies":[{"name":"base","range":{"from":"1.0.0","below":"2.0.0"}}]})"));
    const std::string out = p::join(dir, "out");
    (void)build(project, runtime, out, {}, true);
    std::string notices;
    JAGE_CHECK(p::read_text(p::join(b::layout_directory(out), "PACKAGE_NOTICES.txt"), notices));
    const std::string rule = std::string(80, '=') + "\n";
    JAGE_CHECK(notices == rule + "base 1.0.0\nLicence: MIT\n" + rule + "\nBase font: OFL-1.1\n\n" + rule + "kit 2.1.0\nLicence: MIT\n" + rule + "\nKit sound: CC-BY-4.0\nKit voice: CC0\n");
}

JAGE_TEST(build_storefront, layouts_share_code_and_content_and_name_the_selected_store) {
    const jage::test::TempDir temp("build-storefront", false);
    const std::string dir = temp.path(), project = p::join(dir, "project"), runtime = make_runtime(p::join(dir, "runtime"));
    std::string error, text;
    JAGE_CHECK(jage::scene::Project::create(project, "Game", error));
    const std::string project_file = p::join(project, "project.json");
    JAGE_CHECK(p::read_text(project_file, text));
    j::Value doc = parse(text);
    doc.set("stores", j::Value(j::Object{{"steam", j::Value(j::Object{{"achievements", j::Value(j::Object{{"first", j::Value("S_FIRST")}})}})},
                                             {"epic", j::Value(j::Object{{"achievements", j::Value(j::Object{{"first", j::Value("E_FIRST")}})}})}}));
    auto* store = doc.find("stores")->find("epic");
    store->find("achievements")->set("find_secret_door", j::Value("ACH_7"));
    store->set("stats", j::Value(j::Object{{"tokens_collected", j::Value("TOKENS")}}));
    store->set("entitlements", j::Value(j::Object{{"secret_pass", j::Value("PASS")}}));
    JAGE_CHECK(p::write_text(project_file, j::write(doc) + "\n"));
    b::BuildOptions options;
    options.project = project;
    options.platform = b::host_platform();
    options.runtime = runtime;
    options.server = true;
    b::BuildResult steam, epic;
    j::Value unsafe = doc;
    const j::Value private_settings(j::Object{{"Client_Secret", j::Value("synthetic")}});
    unsafe.find("stores")->find("epic")->set("nested", j::Value(j::Array{j::Value(j::Object{{"stats", private_settings}})}));
    JAGE_CHECK(p::write_text(project_file, j::write(unsafe)));
    options.storefront = "epic";
    options.out = p::join(dir, "unsafe");
    b::BuildResult rejected;
    JAGE_CHECK(!listed_build(options, rejected, error) && error.find("Client_Secret") != std::string::npos && error.find("synthetic") == std::string::npos);
    JAGE_CHECK(!p::exists(p::join(options.out, "manifest.json")));
    JAGE_CHECK(p::write_text(project_file, j::write(doc)));
    error.clear();
    options.out = p::join(dir, "steam");
    options.storefront = "steam";
    const bool steam_built = listed_build(options, steam, error);
    JAGE_CHECK(steam_built);
    options.out = p::join(dir, "epic");
    options.storefront = "epic";
    const bool epic_built = listed_build(options, epic, error);
    JAGE_CHECK(epic_built);
    if (!steam_built || !epic_built) return;
    j::Value steam_manifest, epic_manifest;
    JAGE_CHECK(p::read_text(p::join(b::layout_directory(options.out), "manifest.json"), text));
    epic_manifest = parse(text);
    JAGE_CHECK(p::read_text(p::join(b::layout_directory(p::join(dir, "steam")), "manifest.json"), text));
    steam_manifest = parse(text);
    const j::Value* a = steam_manifest.find("identity"), *c = epic_manifest.find("identity");
    JAGE_CHECK(a->find("storefront")->as_string() == "steam" && c->find("storefront")->as_string() == "epic");
    JAGE_CHECK(a->find("code")->as_string() == c->find("code")->as_string());
    JAGE_CHECK(a->find("content")->as_string() == c->find("content")->as_string());
    JAGE_CHECK(steam_manifest.find("player")->find("store_settings")->find("achievements")->find("first")->as_string() == "S_FIRST");
    JAGE_CHECK(epic_manifest.find("player")->find("store_settings")->find("achievements")->find("first")->as_string() == "E_FIRST");
    const std::string release = p::join(dir, "release");
    const p::ProcessResult command = package_fixture::cli({"release", "epic", "--organization", "org", "--product", "product", "--artifact", "artifact", "--client", "client",
                                                            "--build", options.out, "--launch", "River.exe", "--args", "a\xe2\x80\x98-b\xe2\x80\x99", "--out", release}, {});
    JAGE_CHECK(command.exit_code == 0);
    JAGE_CHECK(p::read_text(p::join(release, "upload_epic.ps1"), text));
    JAGE_CHECK(text.contains("a\xe2\x80\x98\xe2\x80\x98-b\xe2\x80\x99\xe2\x80\x99"));
    JAGE_CHECK(text.find("-ClientSecretEnvVar=EPIC_BPT_CLIENT_SECRET") != std::string::npos && text.find("-mode=UploadBinary") != std::string::npos);
}

// An asset of a package the game reaches only through another one, a feed package of the store that also carries a built assembly and a
// tests project, is read under its prefix by the asset database of play and script test, and by the built player after the store is gone.
JAGE_TEST(game_packages, a_transitive_packages_asset_is_read_everywhere) {
    namespace pf = package_fixture;
    const jage::test::TempDir temp("build-game-packages-transitive", false);
    const std::string dir = temp.path(), feed = p::join(dir, "feed"), store = p::join(dir, "store"), kit = p::join(dir, "kit"), project = p::join(dir, "game");
    const pf::EnvVar home_var("JAGE_EXPORT_HOME", p::join(dir, "home")), store_var("JAGE_PACKAGES_DIR", store);
    const std::string core = p::join(dir, "src/sf-core");
    JAGE_CHECK(pf::write(p::join(core, "package.json"), R"({"name":"sf-core","version":"1.0.0","licence":"MIT","prefix":"core","assets":"assets","assemblies":["lib/Sf.Closed.dll"],)"
                                                        R"("tests":"tests/Core.Tests.csproj","engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}}})"));
    JAGE_CHECK(pf::write(p::join(core, "assets/fonts/note.txt"), "core note") && pf::write(p::join(core, "lib/Sf.Closed.dll"), "il"));
    JAGE_CHECK(pf::write(p::join(core, "tests/Core.Tests.csproj"), "<Project />"));
    b::PackagePackOptions o;
    o.folder = core;
    o.out = p::join(dir, "sf-core-1.0.0" + std::string(b::kArchiveNames.package_ending));
    o.signing_key = pf::development_seed("public");
    b::PackagePackResult packed;
    std::string error;
    JAGE_CHECK(b::pack_package(o, packed, error) && pf::publish(feed, {o.out}, p::join(dir, "home")));
    JAGE_CHECK(pf::write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0.0","licence":"MIT","assets":"assets","dependencies":[{"name":"sf-core","range":{"from":"1.0.0","below":"2.0.0"}}]})"));
    JAGE_CHECK(pf::write(p::join(kit, "assets/kit.txt"), "kit"));
    JAGE_CHECK(jage::scene::Project::create(project, "Game", error));
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), R"({"packs":[{"name":"packages","include":[{"folder":"core"},{"folder":"kit"}]},{"name":"game","include":[{"all":true}],"exclude":[{"folder":"core"},{"folder":"kit"}]}]})"));
    const std::vector<std::string_view> add = {"add", "../kit", "--from", feed, "--project", project};
    JAGE_CHECK(b::package_command(add) == 0);
    std::vector<jage::assets::GamePackage> packages;
    JAGE_CHECK(jage::assets::read_packages(project, packages, error) && packages.size() == 2);
    if (packages.size() != 2) return;
    JAGE_CHECK(packages[0].name == "sf-core" && !packages[0].direct && packages[0].source == "feed" && packages[1].name == "kit" && packages[1].direct);
    { jage::assets::Database db(project); JAGE_CHECK(db.open()); JAGE_CHECK(db.find_path("core/fonts/note.txt") != nullptr && db.find_path("kit/kit.txt") != nullptr); }
    const std::string out = p::join(dir, "out");
    const b::BuildResult result = build(project, make_runtime(p::join(dir, "runtime")), out, {}, true);
    JAGE_CHECK(!result.build_id.empty());
    JAGE_CHECK(p::remove_directory(store) && !p::exists(store));
    b::Content content;
    JAGE_CHECK(content.open(out, b::SigningKey::development().public_hex(), error));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(content.read("assets/core/fonts/note.txt", bytes, error) && std::string(bytes.begin(), bytes.end()) == "core note");
    // the built game's start knows the closure from its signed manifest: what Jage.Packages.Closure() names there
    {
        b::Content started;
        b::GameSetup setup;
        const bool began = started.begin_game(b::layout_directory(out), b::trusted_manifest_key(), p::join(dir, "state"), setup, error);
        if (!began) std::printf("    begin_game: %s\n", error.c_str());
        JAGE_CHECK(began && setup.packages == "sf-core 1.0.0 core\nkit 1.0.0 kit\n");
    }
    const std::string mount = p::join(dir, "mounted");
    content.mount(mount);
    { jage::assets::Database db(mount); JAGE_CHECK(db.open()); JAGE_CHECK(db.find_path("core/fonts/note.txt") != nullptr); }
    p::unmount(mount);
}

// A project with packages rows (one of them with android_java and without a prefix in its descriptor) builds
// as before with one warning; migrate gives the same package pack bytes; two numbers read as three; both members in one file are refused.
JAGE_TEST(package_project, a_project_of_before_reads_and_migrates_to_the_same_bytes) {
    const jage::test::TempDir temp("build-package-migrate", false);
    const auto text_of_file = [](const std::string& file) { std::string t; return p::read_text(file, t) ? t : std::string(); };
    const std::string kit = p::join(temp.path(), "kit"), tool = p::join(temp.path(), "Tool.Kit"), project = p::join(temp.path(), "app");
    for (const std::string& folder : {kit, tool}) {
        JAGE_CHECK(p::create_directories(p::join(folder, "assets/fonts")) && p::create_directories(p::join(folder, "source")));
        JAGE_CHECK(p::write_text(p::join(folder, folder == kit ? "source/Kit.csproj" : "source/ToolKit.csproj"), "<Project />"));
        JAGE_CHECK(p::write_text(p::join(folder, "assets/fonts/font.txt"), "shared font bytes of " + folder.substr(folder.rfind('/') + 1)));
    }
    JAGE_CHECK(p::write_text(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0","prefix":"toolkit","project":"source/Kit.csproj","assets":"assets","licence":"MIT"})"));
    JAGE_CHECK(p::create_directories(p::join(tool, "android/java")));
    JAGE_CHECK(p::write_text(p::join(tool, "package.json"), R"({"name":"toolkit","version":"2.0.0","project":"source/ToolKit.csproj","assets":"assets","licence":"proprietary","android_java":{"sources":["android/java"]}})"));
    std::string error, text;
    JAGE_CHECK(jage::scene::Project::create(project, "App", error));
    JAGE_CHECK(p::read_text(p::join(project, "project.json"), text));
    j::Value doc = parse(text);
    doc.set("packages", parse(R"([{"name":"kit","version":"1.0","prefix":"toolkit","path":"../kit"},{"name":"toolkit","version":"2.0.0","prefix":"tool","path":"../Tool.Kit"}])"));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), j::write(doc)));
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), R"({"packs":[{"name":"kit","include":[{"folder":"toolkit"},{"folder":"tool"}]},{"name":"game","include":[{"all":true}],"exclude":[{"folder":"toolkit"},{"folder":"tool"}]}]})"));
    JAGE_CHECK(p::write_text(p::join(project, "source/App.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <ItemGroup Label=\"JagePackages\">\n    <ProjectReference Include=\"../../kit/source/Kit.csproj\" />\n  </ItemGroup>\n</Project>\n"));

    std::vector<jage::assets::GamePackage> packages;
    JAGE_CHECK(jage::assets::read_packages(project, packages, error) && packages.size() == 2 && packages[0].version == "1.0.0" && packages[1].prefix == "tool");
    const std::vector<std::string> warnings = jage::assets::package_unknown_keys(project);
    JAGE_CHECK(std::ranges::count_if(warnings, [](const std::string& w) { return w.find("jage package migrate") != std::string::npos; }) == 1);
    const auto pack_of = [&](const std::string& out) {
        (void)build(project, make_runtime(p::join(temp.path(), "runtime")), out, {}, true);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(b::layout_directory(out), "packs/kit.jagepack"), bytes) && !bytes.empty());
        return bytes;
    };
    const std::vector<std::uint8_t> before = pack_of(p::join(temp.path(), "before"));

    const std::vector<std::string_view> migrate = {"migrate", "--project", project};
    JAGE_CHECK(b::package_command(migrate) == 0);
    const j::Value migrated = parse(text_of_file(p::join(project, "project.json")));
    JAGE_CHECK(migrated.find("packages") == nullptr && migrated.find("dependencies") != nullptr);
    JAGE_CHECK(j::write(*migrated.find("dependencies")) == j::write(parse(R"([{"name":"kit","path":"../kit"},{"name":"toolkit","path":"../Tool.Kit","prefix":"tool"}])")));
    JAGE_CHECK(text_of_file(p::join(project, "source/App.csproj")).find("JagePackages") == std::string::npos);
    JAGE_CHECK(p::exists(p::join(project, "packages.lock.json")));
    JAGE_CHECK(jage::assets::package_unknown_keys(project).empty());
    JAGE_CHECK(before == pack_of(p::join(temp.path(), "after")));

    j::Value both = migrated;
    both.set("packages", parse(R"([{"name":"kit","version":"1.0","prefix":"toolkit","path":"../kit"}])"));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), j::write(both)));
    JAGE_CHECK(!jage::assets::read_packages(project, packages, error) && error.find("both packages and dependencies") != std::string::npos);
}

// A mobile client's texture blobs follow their owner's pack: none from a pack that does not ship, an encrypted pack's in its own
// encrypted <pack>.textures-<format>, never in the clear in jage.textures-<format>.
JAGE_TEST(packs, a_mobile_clients_texture_blobs_follow_their_owner_pack) {
    for (const bool encrypted : {true, false}) {
        const jage::test::TempDir dir_tmp(encrypted ? "build-texture-owner-encrypted" : "build-texture-owner-unshipped", false);
        const std::string& dir = dir_tmp.path();
        const std::string runtime = make_runtime(p::join(dir, "runtime"));
        JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"family\": \"mobile\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
        const std::string art = encrypted ? R"({"name": "art", "include": [{"folder": "art"}], "encrypted": true})" : R"({"name": "art", "include": [{"folder": "art"}], "ship": false})";
        const std::string project = make_project(p::join(dir, "project"), R"({"format": "jage-packs", "version": 1, "packs": [
            {"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]}, {"name": "ui", "include": [{"folder": "ui"}]}, )" + art + "]}");
        b::BuildOptions o;
        o.project = project;
        o.platform = b::host_platform();
        o.out = p::join(dir, "out");
        o.runtime = runtime;
        b::PackKey key{};
        key.fill(0x5a);
        if (encrypted) o.pack_keys["art"] = key;
        b::BuildResult r;
        std::string error;
        JAGE_CHECK(listed_build(o, r, error));
        if (!error.empty()) std::printf("    build: %s\n", error.c_str());
        jage::core::json::Value m;
        std::string text;
        jage::core::json::ParseError perr;
        JAGE_CHECK(p::read_text(p::join(layout(o.out), "manifest.json"), text) && jage::core::json::parse(text, m, perr));
        const jage::core::json::Value* packs = m.find("packs");
        const jage::core::json::Value* content = m.find("content");
        JAGE_CHECK(packs != nullptr && content != nullptr && r.texture_packs.size() == 2);
        if (packs == nullptr || content == nullptr) continue;
        std::size_t in_clear = 0, in_own = 0, own_parts_encrypted = 0, own_parts = 0;
        for (const jage::core::json::Value& pk : packs->as_array()) {
            const std::string name = pk.find("name")->as_string();
            if (name.starts_with("art.textures-")) {
                ++own_parts;
                if (pk.find("encrypted")->as_bool()) ++own_parts_encrypted;
            }
        }
        for (const jage::core::json::Value& ce : content->as_array()) {
            if (!ce.find("path")->as_string().starts_with("cache/derived/")) continue;
            const std::string name = packs->as_array()[static_cast<std::size_t>(ce.find("pack")->as_int())].find("name")->as_string();
            if (name.starts_with("jage.textures-")) ++in_clear;
            if (name.starts_with("art.textures-")) ++in_own;
        }
        std::printf("    %s art: %zu blobs in the clear texture packs, %zu in art's own (%zu of %zu parts encrypted), reported %llu + %llu\n", encrypted ? "encrypted" : "unshipped", in_clear, in_own,
                    own_parts_encrypted, own_parts, static_cast<unsigned long long>(r.texture_packs[0].blobs), static_cast<unsigned long long>(r.texture_packs[1].blobs));
        // the fixture's material textures are all art's, so nothing of them ships in the clear
        JAGE_CHECK(in_clear == 0);
        if (encrypted) JAGE_CHECK(in_own > 0 && own_parts == 2 && own_parts_encrypted == 2 && r.texture_packs[0].blobs == r.texture_packs[1].blobs);
        else JAGE_CHECK(in_own == 0 && own_parts == 0 && r.texture_packs[0].blobs == 0 && r.texture_packs[1].blobs == 0);
    }
}

namespace {

// A 2D project: a sheet of four 16 x 16 frames (red, green, blue, white) that one atlas packs, a Single icon outside it, and a
// scene naming the sheet's second frame and the icon.
constexpr const char* kSheetId = "00000000000000d1";
constexpr const char* kIconId = "00000000000000d2";
constexpr const char* kAtlasId = "00000000000000d3";

std::string make_sprite_project(const std::string& root) {
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "Sprites", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sheet")) && p::create_directories(p::join(root, "assets/loose")));
    const auto fill = [](std::uint32_t w, std::vector<std::array<std::uint8_t, 3>> cells) {
        jage::assets::Image img;
        img.width = w; img.height = 16; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = true;
        img.pixels.assign(static_cast<std::size_t>(w) * 16u * 4u, 255);
        for (std::uint32_t y = 0; y < 16; ++y)
            for (std::uint32_t x = 0; x < w; ++x) std::memcpy(&img.pixels[(static_cast<std::size_t>(y) * w + x) * 4u], cells[x / 16].data(), 3);
        return jage::assets::encode_png(img);
    };
    JAGE_CHECK(p::write_file(p::join(root, "assets/sheet/frames.png"), fill(64, {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}})));
    JAGE_CHECK(p::write_file(p::join(root, "assets/loose/icon.png"), fill(16, {{255, 255, 0}})));
    JAGE_CHECK(p::write_text(p::join(root, "assets/sheet/frames.spriteatlas.json"), R"({"include": ["sheet"], "compression": "none", "filter_mode": "point"})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), std::string(R"({"version": 1, "default_licence": "proprietary", "entries": [)") +
        R"({"id": ")" + kSheetId + R"(", "path": "sheet/frames.png", "licence": "proprietary", "settings": {"sprite_mode": "multiple", "pixels_per_unit": 16, "filter_mode": "point", "sprites": [)" +
        R"({"name": "f0", "rect": [0, 0, 16, 16]}, {"name": "f1", "rect": [16, 0, 16, 16]}, {"name": "f2", "rect": [32, 0, 16, 16]}, {"name": "f3", "rect": [48, 0, 16, 16]}]}}, )" +
        R"({"id": ")" + kIconId + R"(", "path": "loose/icon.png", "licence": "proprietary", "settings": {"sprite_mode": "single", "pixels_per_unit": 16, "filter_mode": "point"}}, )" +
        R"({"id": ")" + kAtlasId + R"(", "path": "sheet/frames.spriteatlas.json", "licence": "proprietary", "settings": {}}]})"));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(root, "scenes/main"), issues));
    const std::string frame = jage::assets::AssetId::sub(jage::assets::AssetId::parse(kSheetId), jage::assets::sprite_subasset_name("f1")).str();
    auto& actor = doc.create("Frame", jage::scene::LocalId{});
    actor.components["SpriteAnimator"] = parse(R"({"clip":"idle"})");
    actor.components["SpriteRenderer"] = parse(R"({"sprite": ")" + frame + R"("})");
    doc.create("Idle", actor.id).components["SpriteFrame2D"] = parse(R"({"clip":"idle","sprite": ")" + frame + R"("})");
    doc.create("Tile", jage::scene::LocalId{}).components["TileRule2D"] = parse(R"({"symbol":"x","sprite": ")" + frame + R"("})");
    doc.create("Icon", jage::scene::LocalId{}).components["SpriteRenderer"] = parse(std::string(R"({"sprite": ")") + kIconId + R"("})");
    JAGE_CHECK(doc.save(p::join(root, "scenes/main"), issues));
    return root;
}

// The sprite's frame as a renderer draws it: the binder's page and binding, then one frame of an orthographic camera on it.
bool draw_sprite(jage::rhi::Device& dev, jage::assets::Database& db, std::uint64_t sprite, std::vector<std::uint8_t>& rgba, jage::renderer::SpriteBinding& binding, std::string& error,
                 jage::renderer::TextureStore::Decoded* decoded = nullptr, jage::renderer::TextureStore::Decoded* held = nullptr) {
    namespace rn = jage::renderer;
    rn::link_renderer_components();
    rn::Renderer renderer(dev);
    if (!renderer.init(error) || !rn::bind_sprite_asset(renderer, db, sprite, error)) return false;
    binding = *renderer.sprite_binding(sprite);
    jage::ecs::World world;
    const jage::ecs::TypeId sprite_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::SpriteRenderer>()};
    world.get<rn::SpriteRenderer>(world.create(sprite_types))->sprite.id = sprite;
    const jage::ecs::TypeId camera_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity camera = world.create(camera_types);
    world.get<jage::scene::Transform>(camera)->position = {0, 0, 5};
    rn::Camera* c = world.get<rn::Camera>(camera);
    c->orthographic = true; c->ortho_size = 1;
    c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1}; c->main = true; c->post_processing = false;
    world.advance_tick();
    rn::RenderSettings settings = rn::sprite_scene_settings();
    settings.width = settings.height = 64;
    const bool drawn = renderer.render_to_image(world, settings, rgba, error) && renderer.sprite_draws() == 1;
    if (decoded != nullptr) *decoded = renderer.textures().decoded_textures();
    if (held != nullptr) *held = renderer.textures().decoded_held();
    return drawn;
}

}  // namespace

// A built 2D project draws its atlas sprite from the build's sprite table as jage play draws it from the project, the atlas's member
// texture ships no source, and a fresh checkout builds the same table and sprite pack.
JAGE_TEST(sprites, a_built_player_draws_an_atlas_sprite_from_its_table) {
    const jage::test::TempDir dir_tmp("build-sprites", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_sprite_project(p::join(dir, "project"));
    const std::string out = p::join(dir, "out");
    const b::BuildResult r = build(project, runtime, out);
    std::printf("    sprites: profile %s, %llu atlases in %llu layers, %llu sprites, %llu member sources shipped, %llu bytes\n", r.sprite_profile.c_str(), static_cast<unsigned long long>(r.sprite_atlases),
                static_cast<unsigned long long>(r.sprite_layers), static_cast<unsigned long long>(r.sprites), static_cast<unsigned long long>(r.sprite_sources_shipped), static_cast<unsigned long long>(r.sprite_bytes));
    JAGE_CHECK(r.sprite_profile == "desktop" && r.sprite_atlases == 1 && r.sprite_layers == 1 && r.sprites == 5 && r.sprite_sources_shipped == 0 && r.sprite_bytes > 0 && r.by_path_blobs == 1);
    JAGE_CHECK(std::ranges::any_of(r.packs, [](const b::PackReport& pk) { return pk.name == b::kSpritePack; }));
    const jage::assets::AssetId frame = jage::assets::AssetId::sub(jage::assets::AssetId::parse(kSheetId), jage::assets::sprite_subasset_name("f1"));
    std::string error, project_table;
    {
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        std::vector<std::uint8_t> bytes;
        // the member's source stays home, the loose icon's ships, the table is the project's
        JAGE_CHECK(!c.read("assets/sheet/frames.png", bytes, error) && c.read("assets/loose/icon.png", bytes, error));
        JAGE_CHECK(c.read(std::string(jage::assets::kSpriteBuildTablePath), bytes, error) && p::read_text(p::join(project, jage::assets::kSpriteBuildTablePath), project_table) && project_table == std::string(bytes.begin(), bytes.end()));
        jage::assets::SpriteBuildTable table;
        JAGE_CHECK(jage::assets::parse_sprite_build_table(project_table, table, error) && table.atlases.size() == 1 && table.sprite(frame) != nullptr && table.sprite(jage::assets::AssetId::parse(kIconId)) != nullptr);
        if (table.sprites.size() == 5) JAGE_CHECK(table.sprite(jage::assets::AssetId::parse(kIconId))->single && table.sprite(jage::assets::AssetId::parse(kIconId))->has_texture_key);
    }
    // the built player binds the frame from its table and the blobs of its packs, and draws what the loose project draws
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("build-sprites", true);
    if (jage::test::require_graphics_device(dev, "a built sprite")) {
        std::vector<std::uint8_t> loose_rgba, built_rgba;
        jage::renderer::SpriteBinding loose_binding, built_binding;
        {
            jage::assets::Database db(project);
            JAGE_CHECK(db.open());
            JAGE_CHECK(draw_sprite(*dev, db, frame.value, loose_rgba, loose_binding, error));
        }
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        const std::string root = p::join(layout(out), "content");
        c.mount(root);
        {
            jage::assets::Database db(root);
            JAGE_CHECK(db.open() && !p::exists(p::join(root, "assets/sheet/frames.png")));
            JAGE_CHECK(draw_sprite(*dev, db, frame.value, built_rgba, built_binding, error));
            if (!error.empty()) std::printf("    %s\n", error.c_str());
            JAGE_CHECK(db.derivations().misses() == 0);
            // the stripped member loads by its id as a material-only texture does: the derivation of its own import settings
            const jage::assets::TextureTableView tv = jage::assets::project_texture_table(db.root(), db.manifest());
            const bool listed = tv.state == jage::assets::TextureTableState::Ready && tv.table->textures.contains("sheet/frames.png") && !tv.table->textures.at("sheet/frames.png").source &&
                                tv.table->textures.at("sheet/frames.png").has_by_path;
            jage::renderer::Renderer renderer(*dev);
            std::string load_error;
            JAGE_CHECK(renderer.init(load_error));
            const std::string reference = jage::renderer::bind_texture_asset(renderer, db, jage::assets::AssetId::parse(kSheetId).value, load_error);
            std::printf("    member by id: listed stripped with a by-path blob %d, reference '%s', error '%s'\n", listed ? 1 : 0, reference.c_str(), load_error.c_str());
            JAGE_CHECK(listed && reference == "sheet/frames.png" && load_error.empty());
        }
        const std::size_t centre = (32u * 64u + 32u) * 4u;
        if (built_rgba.size() > centre) std::printf("    built centre %u %u %u, layer %u at %u %u of %u\n", built_rgba[centre], built_rgba[centre + 1], built_rgba[centre + 2], built_binding.layer, built_binding.x, built_binding.y, built_binding.page_width);
        JAGE_CHECK(!built_rgba.empty() && built_rgba == loose_rgba);
        JAGE_CHECK(built_rgba.size() > centre && built_rgba[centre] < 40 && built_rgba[centre + 1] > 200 && built_rgba[centre + 2] < 40);
        JAGE_CHECK(built_binding.array && built_binding.x == loose_binding.x && built_binding.y == loose_binding.y && built_binding.layer == loose_binding.layer && built_binding.page_width == loose_binding.page_width);
    }
}

// A packaged build ships its .tileset.json asset and draws the referenced atlas sprite from the sprite table without shipping the atlas member PNG source.
JAGE_TEST(sprites, a_built_player_ships_a_tileset_without_keeping_atlas_member_source) {
    const jage::test::TempDir dir_tmp("build-tileset-pack", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_sprite_project(p::join(dir, "project"));
    const std::string frame = jage::assets::AssetId::sub(jage::assets::AssetId::parse(kSheetId), jage::assets::sprite_subasset_name("f1")).str();
    constexpr const char* kTilesetId = "4444444444444444";
    JAGE_CHECK(p::create_directories(p::join(project, "assets/tilesets")));
    JAGE_CHECK(p::write_text(p::join(project, "assets/tilesets/room.tileset.json"),
        std::string(R"({"format":"jage-tileset","version":1,"name":"Room","columns":4,"tiles":[{"id":1,"name":"ground","sprite":")") + frame + R"(","solid":true,"shape":"full","order":0}]})"));
    std::string man;
    JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), man));
    const std::size_t close = man.rfind("]}");
    JAGE_CHECK(close != std::string::npos);
    if (close != std::string::npos) {
        man.insert(close, std::string(R"(, {"id": ")") + kTilesetId + R"(", "path": "tilesets/room.tileset.json", "licence": "proprietary"})");
        JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), man));
    }
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(project, "scenes/main"), issues));
    auto& lay = doc.create("Tiles", jage::scene::LocalId{});
    lay.components["TileLayer2D"] = parse(std::string(R"({"$v":2,"tile_set":")") + kTilesetId + R"(","cell_size":1.0,"radius":1})");
    auto& ch = doc.create("Chunk", lay.id);
    ch.components["TileChunk2D"] = parse(R"({"$v":2,"x":0,"y":0,"cells":"","rows":["1 1 1 1 . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . .",". . . . . . . . . . . . . . . ."]})");
    JAGE_CHECK(doc.save(p::join(project, "scenes/main"), issues));

    const std::string out = p::join(dir, "out");
    const b::BuildResult r = build(project, runtime, out);
    JAGE_CHECK(r.sprite_atlases == 1 && r.sprite_sources_shipped == 0);
    std::string error;
    b::Content c;
    JAGE_CHECK(c.open(out, key_of(out), error));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(!c.read("assets/sheet/frames.png", bytes, error));
    JAGE_CHECK(c.read("assets/tilesets/room.tileset.json", bytes, error));
    j::Value ts_doc;
    j::ParseError pe;
    JAGE_CHECK(j::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), ts_doc, pe));
    const j::Value* tiles = ts_doc.find("tiles");
    JAGE_CHECK(tiles != nullptr && tiles->type() == j::Type::Array && tiles->as_array().size() == 1 &&
               tiles->as_array()[0].find("sprite")->as_string() == frame);
}

// A mobile client derives its sprite pages once per listed texture format into that format's texture pack, with a sprite table per
// format; each texture table resolves the stripped atlas member by path, and a device without ASTC samples the ETC2 pages natively.
JAGE_TEST(sprites, a_mobile_client_carries_sprite_pages_per_format_and_each_table_resolves_a_stripped_member) {
    namespace a = jage::assets;
    const jage::test::TempDir dir_tmp("build-sprites-formats", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"family\": \"mobile\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    const std::string project = make_sprite_project(p::join(dir, "project"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/sheet/frames.spriteatlas.json"), R"({"include": ["sheet"], "compression": "normal", "filter_mode": "point"})"));
    // the sheet's own derivation in a block format too, so its by-path blob differs per format
    std::string manifest_text;
    JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), manifest_text));
    const std::string sheet_settings = R"("sprite_mode": "multiple", )";
    const std::size_t at = manifest_text.find(sheet_settings);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) manifest_text.insert(at + sheet_settings.size(), R"("compression": "normal", )");
    const std::string icon_settings = R"("sprite_mode": "single", )";
    const std::size_t icon_at = manifest_text.find(icon_settings);
    JAGE_CHECK(icon_at != std::string::npos);
    if (icon_at != std::string::npos) manifest_text.insert(icon_at + icon_settings.size(), R"("compression": "normal", )");
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), manifest_text));
    const std::string out = p::join(dir, "out");
    const b::BuildResult r = build(project, runtime, out);
    JAGE_CHECK(r.texture_packs.size() == 2 && !std::ranges::any_of(r.packs, [](const b::PackReport& pk) { return pk.name == b::kSpritePack; }));
    if (r.texture_packs.size() != 2) return;
    const a::AssetId frame = a::AssetId::sub(a::AssetId::parse(kSheetId), a::sprite_subasset_name("f1"));
    a::TexturePacks packs;
    std::string error, text;
    jage::core::json::Value m;
    jage::core::json::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text) && jage::core::json::parse(text, m, perr));
    const jage::core::json::Value* manifest_packs = m.find("packs");
    const jage::core::json::Value* content = m.find("content");
    JAGE_CHECK(manifest_packs != nullptr && content != nullptr);
    if (manifest_packs == nullptr || content == nullptr) return;
    const auto pack_of = [&](const std::string& path) {
        for (const jage::core::json::Value& ce : content->as_array())
            if (ce.find("path")->as_string() == path) return manifest_packs->as_array()[static_cast<std::size_t>(ce.find("pack")->as_int())].find("name")->as_string();
        return std::string();
    };
    const auto blob_path = [](const jage::core::Sha256& key) { const std::string hex = key.hex(); return "cache/derived/" + hex.substr(0, 2) + "/" + hex; };
    // how the pack stores a content path: deflated or not
    const auto deflated = [&](const std::string& path) {
        for (const jage::core::json::Value& ce : content->as_array()) {
            if (ce.find("path")->as_string() != path) continue;
            b::Pack pk;
            std::string perror;
            const std::string file = manifest_packs->as_array()[static_cast<std::size_t>(ce.find("pack")->as_int())].find("file")->as_string();
            if (!pk.open(p::join(layout(out), file), perror)) return false;
            for (const b::PackEntry& e : pk.entries()) if (e.hash.hex() == ce.find("hash")->as_string()) return e.compression == b::Compression::Deflate;
        }
        return false;
    };
    std::set<std::string> atlas_keys;
    {
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        for (const std::string& format : packs.formats) {
            std::vector<std::uint8_t> bytes;
            const std::string sprite_table = a::sprite_format_table_path(packs, format), texture_table = a::texture_format_table_path(packs, format), pack = a::texture_format_pack(format);
            a::SpriteBuildTable st;
            a::TextureTable tt;
            const bool sprites_read = c.read(sprite_table, bytes, error) && a::parse_sprite_build_table(std::string(bytes.begin(), bytes.end()), st, error);
            const bool textures_read = c.read(texture_table, bytes, error) && a::parse_texture_table(std::string(bytes.begin(), bytes.end()), tt, error);
            const auto member = tt.textures.find("sheet/frames.png");
            const bool resolves = member != tt.textures.end() && !member->second.source && member->second.has_by_path && pack_of(blob_path(member->second.by_path)) == pack;
            const bool atlas_in_pack = sprites_read && st.atlases.size() == 1 && pack_of(blob_path(st.atlases[0].key)) == pack;
            const bool atlas_deflated = atlas_in_pack && deflated(blob_path(st.atlases[0].key)), member_deflated = resolves && deflated(blob_path(member->second.by_path));
            std::printf("    %s: sprite table %s profile %s, atlas in %s %d; texture table %s, member stripped with a by-path blob in its pack %d; deflated: atlas %d, member %d\n", format.c_str(),
                        sprite_table.c_str(), sprites_read ? st.profile.c_str() : "-", pack.c_str(), atlas_in_pack ? 1 : 0, texture_table.c_str(), resolves ? 1 : 0, atlas_deflated ? 1 : 0, member_deflated ? 1 : 0);
            JAGE_CHECK(sprites_read && st.profile == a::texture_format_profile(format) && atlas_in_pack && st.sprite(frame) != nullptr);
            JAGE_CHECK(textures_read && resolves);
            JAGE_CHECK(atlas_deflated && member_deflated);
            if (atlas_in_pack) atlas_keys.insert(st.atlases[0].key.hex());
        }
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(!c.read("assets/sheet/frames.png", bytes, error));
    }
    JAGE_CHECK(atlas_keys.size() == 2);
    // the test turns the families off on the device and picks the pack itself, as the player's start does with --capability-off
    b::Content c;
    JAGE_CHECK(c.open(out, key_of(out), error));
    const std::string root = p::join(layout(out), "content");
    c.mount(root);
    const std::size_t centre = (32u * 64u + 32u) * 4u;
    {
        // both off: the first pack's sprite page decodes on the CPU, and the count the player warns with holds it
        std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("build-sprites-formats-decoded", true);
        if (!jage::test::require_graphics_device(dev, "a built sprite per format")) return;
        dev->turn_format_family_off(jage::rhi::kFormatFamilyAstc | jage::rhi::kFormatFamilyEtc2);
        const jage::renderer::TexturePackChoice pick = jage::renderer::choose_texture_pack(packs, *dev);
        JAGE_CHECK(pick.format == "astc" && pick.decodes);
        a::set_active_texture_table(pick.table);
        a::Database db(root);
        JAGE_CHECK(db.open());
        std::vector<std::uint8_t> rgba;
        jage::renderer::SpriteBinding binding;
        jage::renderer::TextureStore::Decoded decoded, held;
        const bool drawn = draw_sprite(*dev, db, frame.value, rgba, binding, error, &decoded, &held);
        std::printf("    both off: pack %s, sprite profile %s, drawn %d, renderer decoded %u (%llu bytes), the player's count %u (%llu bytes held)\n", pick.format.c_str(),
                    jage::renderer::sprite_bind_profile(db).c_str(), drawn ? 1 : 0, decoded.textures, static_cast<unsigned long long>(decoded.bytes), held.textures, static_cast<unsigned long long>(held.bytes));
        JAGE_CHECK(drawn && jage::renderer::sprite_bind_profile(db) == "mobile-astc" && decoded.textures == 1 && decoded.bytes > 0);
        JAGE_CHECK(held.textures == 1 && held.bytes == decoded.bytes);
        JAGE_CHECK(rgba.size() > centre && rgba[centre] < 60 && rgba[centre + 1] > 180 && rgba[centre + 2] < 60);
    }
    // ASTC off: the start takes the ETC2 pack, binds the frame from its pages and the member by path, and decodes nothing
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("build-sprites-formats", true);
    if (!jage::test::require_graphics_device(dev, "a built sprite per format")) { a::set_active_texture_table(""); return; }
    dev->turn_format_family_off(jage::rhi::kFormatFamilyAstc);
    if (!dev->supports_format(jage::rhi::Format::Etc2Rgb8Srgb, jage::rhi::TextureUsage::Sampled)) { std::printf("    the device samples no ETC2: the native ETC2 start skipped\n"); a::set_active_texture_table(""); return; }
    const jage::renderer::TexturePackChoice pick = jage::renderer::choose_texture_pack(packs, *dev);
    JAGE_CHECK(pick.format == "etc2" && !pick.decodes);
    a::set_active_texture_table(pick.table);
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        std::vector<std::uint8_t> rgba;
        jage::renderer::SpriteBinding binding;
        jage::renderer::TextureStore::Decoded decoded;
        const bool drawn = draw_sprite(*dev, db, frame.value, rgba, binding, error, &decoded);
        jage::renderer::Renderer renderer(*dev);
        std::string load_error;
        JAGE_CHECK(renderer.init(load_error));
        const std::string reference = jage::renderer::bind_texture_asset(renderer, db, a::AssetId::parse(kSheetId).value, load_error);
        const jage::renderer::TextureStore::Decoded member_held = renderer.textures().decoded_held();
        const jage::rhi::Format member_format = renderer.textures().format(reference);
        std::printf("    astc off: pack %s, sprite profile %s, drawn %d, decoded %u (%llu bytes), member by id '%s' error '%s' as %s, decoded %u\n", pick.format.c_str(), jage::renderer::sprite_bind_profile(db).c_str(),
                    drawn ? 1 : 0, decoded.textures, static_cast<unsigned long long>(decoded.bytes), reference.c_str(), load_error.c_str(), std::string(jage::rhi::format_name(member_format)).c_str(), member_held.textures);
        JAGE_CHECK(drawn && jage::renderer::sprite_bind_profile(db) == "mobile-etc2" && decoded.textures == 0 && db.derivations().misses() == 0);
        JAGE_CHECK(rgba.size() > centre && rgba[centre] < 60 && rgba[centre + 1] > 180 && rgba[centre + 2] < 60);
        JAGE_CHECK(reference == "sheet/frames.png" && load_error.empty());
        JAGE_CHECK(member_held.textures == 0 && jage::rhi::format_is_etc2(member_format));
    }
    {
        // the streamer's bind ahead (Sprites.Preload) reads the deflated ETC2 page from the pack as the binder does
        const bool jobs_here = !jage::jobs::started();
        if (jobs_here) jage::jobs::start();
        jage::scene::Project mounted;
        JAGE_CHECK(mounted.open(root, error));
        jage::renderer::Renderer renderer(*dev);
        JAGE_CHECK(renderer.init(error));
        jage::renderer::StreamedAssets sa(renderer, mounted);
        JAGE_CHECK(sa.start(error));
        const std::uint64_t ahead[] = {frame.value};
        sa.bind_ahead(1, ahead);
        const std::int64_t t0 = p::monotonic_ns();
        while (sa.assets_pending() != 0 && p::monotonic_ns() - t0 < 30'000'000'000LL) {
            sa.upload();
            p::sleep_ns(1'000'000);
        }
        sa.upload();
        const jage::renderer::StreamedAssets::AheadState state = sa.ahead_state(1);
        const jage::renderer::SpriteBinding* bound = renderer.sprite_binding(frame.value);
        std::printf("    preload through the streamer: pending %u, failed %u, bound %d, decoded %u\n", state.pending, state.failed, bound != nullptr ? 1 : 0, renderer.textures().decoded_held().textures);
        JAGE_CHECK(state.pending == 0 && state.failed == 0 && bound != nullptr && renderer.textures().decoded_held().textures == 0);
        if (jobs_here) jage::jobs::stop();
    }
    a::set_active_texture_table("");
}

JAGE_TEST(sprites, a_mobile_client_ships_one_copy_of_an_uncompressed_atlas_page_across_formats) {
    namespace a = jage::assets;
    const jage::test::TempDir dir_tmp("build-sprites-uncompressed", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"family\": \"mobile\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    // make_sprite_project defaults to point/none on the atlas, sheet and loose icon
    const std::string project = make_sprite_project(p::join(dir, "project"));
    const std::string out = p::join(dir, "out");
    const b::BuildResult r = build(project, runtime, out);
    JAGE_CHECK(r.texture_packs.size() == 2);
    JAGE_CHECK(std::ranges::any_of(r.packs, [](const b::PackReport& pk) { return pk.name == b::kSpritePack; }));
    JAGE_CHECK(!std::ranges::any_of(r.packs, [](const b::PackReport& pk) { return pk.name.starts_with("jage.textures-"); }));
    std::string error, text;
    jage::core::json::Value m;
    jage::core::json::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text) && jage::core::json::parse(text, m, perr));
    const jage::core::json::Value* manifest_packs = m.find("packs");
    const jage::core::json::Value* content = m.find("content");
    JAGE_CHECK(manifest_packs != nullptr && content != nullptr);
    if (manifest_packs == nullptr || content == nullptr) return;
    const auto blob_path = [](const jage::core::Sha256& key) { const std::string hex = key.hex(); return "cache/derived/" + hex.substr(0, 2) + "/" + hex; };
    const auto content_packs = [&](const std::string& path) {
        std::vector<std::string> names;
        for (const jage::core::json::Value& ce : content->as_array()) {
            if (ce.find("path")->as_string() != path) continue;
            const jage::core::json::Value& pk = manifest_packs->as_array()[static_cast<std::size_t>(ce.find("pack")->as_int())];
            names.push_back(pk.find("name")->as_string());
        }
        return names;
    };
    const auto pack_has_format = [&](std::string_view name) {
        for (const jage::core::json::Value& pk : manifest_packs->as_array())
            if (pk.find("name")->as_string() == name) return pk.find("texture_format") != nullptr;
        return false;
    };
    JAGE_CHECK(!pack_has_format(b::kSpritePack));
    const auto deflated = [&](const std::string& path) {
        for (const jage::core::json::Value& ce : content->as_array()) {
            if (ce.find("path")->as_string() != path) continue;
            b::Pack pk;
            std::string perror;
            const std::string file = manifest_packs->as_array()[static_cast<std::size_t>(ce.find("pack")->as_int())].find("file")->as_string();
            if (!pk.open(p::join(layout(out), file), perror)) return false;
            for (const b::PackEntry& e : pk.entries()) if (e.hash.hex() == ce.find("hash")->as_string()) return e.compression == b::Compression::Deflate;
        }
        return false;
    };
    const a::TexturePacks packs;
    const a::AssetId frame = a::AssetId::sub(a::AssetId::parse(kSheetId), a::sprite_subasset_name("f1"));
    std::set<std::string> atlas_keys, loose_keys, member_keys;
    std::string atlas_blob, member_blob;
    {
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        for (const std::string& format : packs.formats) {
            std::vector<std::uint8_t> bytes;
            a::SpriteBuildTable st;
            a::TextureTable tt;
            const std::string sprite_table = a::sprite_format_table_path(packs, format);
            const std::string texture_table = a::texture_format_table_path(packs, format);
            JAGE_CHECK(c.read(sprite_table, bytes, error) && a::parse_sprite_build_table(std::string(bytes.begin(), bytes.end()), st, error));
            JAGE_CHECK(st.profile == a::texture_format_profile(format) && st.atlases.size() == 1);
            if (!st.atlases.empty()) {
                atlas_keys.insert(st.atlases.front().key.hex());
                atlas_blob = blob_path(st.atlases.front().key);
            }
            for (const a::SpriteBuildSprite& sp : st.sprites)
                if (!sp.atlas.valid() && sp.has_texture_key) loose_keys.insert(sp.texture_key.hex());
            JAGE_CHECK(c.read(texture_table, bytes, error) && a::parse_texture_table(std::string(bytes.begin(), bytes.end()), tt, error));
            const auto member = tt.textures.find("sheet/frames.png");
            JAGE_CHECK(member != tt.textures.end() && !member->second.source && member->second.has_by_path);
            if (member != tt.textures.end() && member->second.has_by_path) {
                member_keys.insert(member->second.by_path.hex());
                member_blob = blob_path(member->second.by_path);
            }
        }
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(!c.read("assets/sheet/frames.png", bytes, error));
    }
    JAGE_CHECK(atlas_keys.size() == 1 && !loose_keys.empty() && !member_keys.empty());
    // jage.sprites stores 3 deduplicated deflated packages: one atlas page, one loose sprite, one member by-path blob
    const auto sprite_pack_report = std::ranges::find_if(r.packs, [](const b::PackReport& pk) { return pk.name == b::kSpritePack; });
    JAGE_CHECK(sprite_pack_report != r.packs.end() && sprite_pack_report->packages == 3);
    JAGE_CHECK(content_packs(atlas_blob) == std::vector<std::string>({b::kSpritePack}) && deflated(atlas_blob));
    for (const std::string& hex : loose_keys) {
        const std::string path = "cache/derived/" + hex.substr(0, 2) + "/" + hex;
        JAGE_CHECK(content_packs(path) == std::vector<std::string>({b::kSpritePack}) && deflated(path));
    }
    for (const std::string& hex : member_keys) {
        const std::string path = "cache/derived/" + hex.substr(0, 2) + "/" + hex;
        JAGE_CHECK(content_packs(path) == std::vector<std::string>({b::kSpritePack}) && deflated(path));
    }
    // inflate_ahead requested for the mobile texture pack also inflates uncompressed atlas pages in jage.sprites and never by-path blobs
    {
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        c.inflate_ahead(a::texture_format_pack(packs.formats.front()), a::sprite_format_table_path(packs, packs.formats.front()));
        const std::int64_t t0 = p::monotonic_ns();
        while (c.inflate_ahead_counters().inflated < 1 && p::monotonic_ns() - t0 < 10'000'000'000LL) p::sleep_ns(1'000'000);
        std::vector<std::uint8_t> page_bytes, member_bytes;
        JAGE_CHECK(c.read(atlas_blob, page_bytes, error) && !page_bytes.empty());
        JAGE_CHECK(c.read(member_blob, member_bytes, error) && !member_bytes.empty());
        c.end_inflate_ahead();
        const b::InflateAheadCounters k = c.inflate_ahead_counters();
        JAGE_CHECK(k.queued == 1 && k.inflated == 1 && k.taken == 1 && k.dropped == 0 && k.on_read == 1);
    }
    // bind and draw under ASTC, ETC2, and both formats off: zero CPU decodes since the shared page is RGBA8
    b::Content c;
    JAGE_CHECK(c.open(out, key_of(out), error));
    const std::string root = p::join(layout(out), "content");
    c.mount(root);
    const std::size_t centre = (32u * 64u + 32u) * 4u;
    for (const std::uint32_t off : {0u, jage::rhi::kFormatFamilyAstc, jage::rhi::kFormatFamilyAstc | jage::rhi::kFormatFamilyEtc2}) {
        std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("build-sprites-uncompressed-draw", true);
        if (!jage::test::require_graphics_device(dev, "a shared uncompressed sprite page")) break;
        if (off != 0) dev->turn_format_family_off(off);
        const jage::renderer::TexturePackChoice pick = jage::renderer::choose_texture_pack(packs, *dev);
        a::set_active_texture_table(pick.table);
        a::Database db(root);
        JAGE_CHECK(db.open());
        std::vector<std::uint8_t> rgba;
        jage::renderer::SpriteBinding binding;
        jage::renderer::TextureStore::Decoded decoded, held;
        const bool drawn = draw_sprite(*dev, db, frame.value, rgba, binding, error, &decoded, &held);
        JAGE_CHECK(drawn && decoded.textures == 0 && held.textures == 0 && db.derivations().misses() == 0);
        JAGE_CHECK(rgba.size() > centre && rgba[centre] < 60 && rgba[centre + 1] > 180 && rgba[centre + 2] < 60);
    }
    a::set_active_texture_table("");
    // an encrypted owner pack ships one encrypted copy of the uncompressed blobs in <pack>.sprites
    {
        const jage::test::TempDir enc_tmp("build-sprites-uncompressed-enc", false);
        const std::string enc_proj = make_sprite_project(p::join(enc_tmp.path(), "project"));
        JAGE_CHECK(p::write_text(p::join(enc_proj, "packs.json"), R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]}, {"name": "art", "include": [{"folder": "sheet"}, {"folder": "loose"}], "encrypted": true}]})"));
        b::BuildOptions o;
        o.project = enc_proj;
        o.platform = b::host_platform();
        o.out = p::join(enc_tmp.path(), "out");
        o.runtime = runtime;
        b::PackKey key{};
        key.fill(static_cast<std::uint8_t>('a'));
        o.pack_keys["art"] = key;
        b::BuildResult er;
        JAGE_CHECK(listed_build(o, er, error));
        JAGE_CHECK(std::ranges::any_of(er.packs, [](const b::PackReport& pk) { return pk.name == "art.sprites" && pk.encrypted && pk.packages == 3; }));
        JAGE_CHECK(!std::ranges::any_of(er.packs, [](const b::PackReport& pk) { return pk.name.starts_with("art.textures-") || pk.name.starts_with("jage.textures-") || pk.name == b::kSpritePack; }));
        b::Content locked, keyed;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(locked.open(o.out, key_of(o.out), error) && !locked.read(atlas_blob, bytes, error) && error.find("encrypted") != std::string::npos);
        JAGE_CHECK(keyed.open(o.out, key_of(o.out), error));
        keyed.set_key("art", key);
        JAGE_CHECK(keyed.read(atlas_blob, bytes, error) && !bytes.empty());
    }
}

namespace {

// The sprite project, sheet and icon in a block format, the icon's blue `icon_blue`, under `packs_json`, built for the desktop or
// as a mobile client; the packs art, jage, story and ui have their keys.
bool build_sprite_packs(const std::string& dir, bool mobile, const std::string& packs_json, std::string& out, std::string& error, std::uint8_t icon_blue = 0) {
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    if (mobile) JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"family\": \"mobile\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    const std::string project = make_sprite_project(p::join(dir, "project"));
    if (icon_blue != 0) {
        jage::assets::Image icon;
        icon.width = icon.height = 16; icon.format = jage::assets::PixelFormat::RGBA8; icon.srgb = true;
        icon.pixels.assign(16u * 16u * 4u, 255);
        for (std::size_t i = 2; i < icon.pixels.size(); i += 4) icon.pixels[i] = icon_blue;
        JAGE_CHECK(p::write_file(p::join(project, "assets/loose/icon.png"), jage::assets::encode_png(icon)));
    }
    JAGE_CHECK(p::write_text(p::join(project, "assets/sheet/frames.spriteatlas.json"), R"({"include": ["sheet"], "compression": "normal", "filter_mode": "point"})"));
    std::string manifest_text;
    JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), manifest_text));
    const std::string sheet_settings = R"("sprite_mode": "multiple", )";
    const std::size_t at = manifest_text.find(sheet_settings);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) manifest_text.insert(at + sheet_settings.size(), R"("compression": "normal", )");
    const std::string icon_settings = R"("sprite_mode": "single", )";
    const std::size_t icon_at = manifest_text.find(icon_settings);
    JAGE_CHECK(icon_at != std::string::npos);
    if (icon_at != std::string::npos) manifest_text.insert(icon_at + icon_settings.size(), R"("compression": "normal", )");
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), manifest_text));
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), packs_json));
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = out = p::join(dir, "out");
    o.runtime = runtime;
    for (const char* name : {"art", "jage", "story", "ui"}) {
        b::PackKey key{};
        key.fill(static_cast<std::uint8_t>(name[0]));
        o.pack_keys[name] = key;
    }
    b::BuildResult r;
    return listed_build(o, r, error);
}

struct ShippedBlob {
    std::string what, path, pack;
    bool encrypted = false;
};

// Every sprite page and the sheet's by-path blob of a build, each with the pack the manifest puts it in.
std::vector<ShippedBlob> sprite_blobs_of(const std::string& out, bool mobile) {
    std::vector<ShippedBlob> found;
    std::string error, text;
    jage::core::json::Value m;
    jage::core::json::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text) && jage::core::json::parse(text, m, perr));
    const jage::core::json::Value* packs = m.find("packs");
    const jage::core::json::Value* content = m.find("content");
    JAGE_CHECK(packs != nullptr && content != nullptr);
    if (packs == nullptr || content == nullptr) return found;
    const auto add = [&](std::string what, const jage::core::Sha256& key) {
        const std::string hex = key.hex();
        ShippedBlob blob{std::move(what), "cache/derived/" + hex.substr(0, 2) + "/" + hex, "(none)", false};
        for (const jage::core::json::Value& ce : content->as_array()) {
            if (ce.find("path")->as_string() != blob.path) continue;
            const jage::core::json::Value& pk = packs->as_array()[static_cast<std::size_t>(ce.find("pack")->as_int())];
            blob.pack = pk.find("name")->as_string();
            blob.encrypted = pk.find("encrypted")->as_bool();
        }
        found.push_back(std::move(blob));
    };
    b::Content c;
    JAGE_CHECK(c.open(out, key_of(out), error));
    const jage::assets::TexturePacks formats;
    const std::vector<std::string> names = mobile ? formats.formats : std::vector<std::string>{"desktop"};
    for (const std::string& name : names) {
        std::vector<std::uint8_t> bytes;
        jage::assets::SpriteBuildTable st;
        jage::assets::TextureTable tt;
        const std::string sprite_table = mobile ? jage::assets::sprite_format_table_path(formats, name) : std::string(jage::assets::kSpriteBuildTablePath);
        const std::string texture_table = mobile ? jage::assets::texture_format_table_path(formats, name) : std::string(jage::assets::kTextureTablePath);
        JAGE_CHECK(c.read(sprite_table, bytes, error) && jage::assets::parse_sprite_build_table(std::string(bytes.begin(), bytes.end()), st, error));
        for (const jage::assets::SpriteBuildAtlas& atlas : st.atlases) add(name + " page", atlas.key);
        for (const jage::assets::SpriteBuildSprite& s : st.sprites) if (!s.atlas.valid() && s.has_texture_key) add(name + " loose sprite", s.texture_key);
        JAGE_CHECK(c.read(texture_table, bytes, error) && jage::assets::parse_texture_table(std::string(bytes.begin(), bytes.end()), tt, error));
        if (const auto member = tt.textures.find("sheet/frames.png"); member != tt.textures.end() && member->second.has_by_path) add(name + " member by-path blob", member->second.by_path);
    }
    for (const ShippedBlob& f : found) std::printf("      %s %s in pack %s, encrypted %d\n", f.what.c_str(), f.path.c_str(), f.pack.c_str(), f.encrypted ? 1 : 0);
    return found;
}

// `jage packs validate <project> --platform <host>`: 0 for a valid layout.
int validate_packs(const std::string& project) {
    const jage::core::Command* cmd = jage::core::find_command("packs");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return -1;
    const std::string platform = b::host_platform();
    const std::string_view args[] = {"validate", project, "--platform", platform};
    return jage::core::run_command(*cmd, args);
}

}  // namespace

// An atlas page carries its members' pixels, so an atlas and its members sit in clear packs or in one encrypted pack, and no member
// sits in a pack that does not ship where the atlas does; otherwise the build fails naming the atlas, both packs and the two fixes.
JAGE_TEST(packs, an_atlas_whose_members_sit_in_a_pack_of_other_rules_fails_the_build_naming_both_packs) {
    struct Case {
        const char* name;
        bool mobile;
        const char* member_pack;  // the sheet's pack; the atlas document sits in ui
        const char* ui_rules;
        const char* expected;
    };
    const Case cases[] = {
        {"encrypted-member", true, R"({"name": "art", "include": [{"list": ["sheet/frames.png"]}], "encrypted": true})", "", "in pack ui, which is clear, but packs assets/sheet/frames.png of the encrypted pack art"},
        {"encrypted-atlas", false, R"({"name": "art", "include": [{"list": ["sheet/frames.png"]}]})", R"(, "encrypted": true)", "in the encrypted pack ui, but packs assets/sheet/frames.png of pack art, which is clear"},
        {"two-keys", false, R"({"name": "story", "include": [{"list": ["sheet/frames.png"]}], "encrypted": true})", R"(, "encrypted": true)", "in the encrypted pack ui, but packs assets/sheet/frames.png of the encrypted pack story"},
        {"unshipped-member", false, R"({"name": "art", "include": [{"list": ["sheet/frames.png"]}], "ship": false})", "", "in pack ui, but packs assets/sheet/frames.png of pack art, which does not ship on "},
    };
    for (const Case& k : cases) {
        const jage::test::TempDir dir_tmp(std::string("build-atlas-packs-") + k.name, false);
        const std::string packs_json = std::string(R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]}, )") +
                                       k.member_pack + R"(, {"name": "ui", "include": [{"folder": "sheet"}, {"folder": "loose"}], "exclude": [{"list": ["sheet/frames.png"]}])" + k.ui_rules + "}]}";
        std::string out, error;
        const bool built = build_sprite_packs(dir_tmp.path(), k.mobile, packs_json, out, error);
        std::printf("    %s: built %d, error '%s'\n", k.name, built ? 1 : 0, error.c_str());
        if (built) (void)sprite_blobs_of(out, k.mobile);
        JAGE_CHECK(!built);
        JAGE_CHECK(validate_packs(p::join(dir_tmp.path(), "project")) == 1);
        JAGE_CHECK(error.find("\n  sprite atlas assets/sheet/frames.spriteatlas.json is ") != std::string::npos && error.find(k.expected) != std::string::npos);
        JAGE_CHECK(error.find("put the atlas into the pack of its members, or split it") != std::string::npos);
    }
    // an atlas or member that is no item of the build is an issue, not a page in the clear pack
    b::PacksDocument doc;
    doc.packs.push_back(b::PackDecl{});
    doc.packs.back().name = "ui";
    doc.packs.back().include.push_back(b::PackRule{b::PackRule::By::All, {}});
    for (const char* present : {"sheet/frames.spriteatlas.json", "sheet/frames.png"}) {
        std::vector<b::PackItem> items(1);
        items[0].key = std::string("asset:") + present;
        items[0].folder = present;
        b::Assignment a = b::assign_packs(doc, items, b::host_platform());
        JAGE_CHECK(a.issues.empty());
        b::check_atlas_packs(doc, items, b::AtlasMembers{{"sheet/frames.png", "sheet/frames.spriteatlas.json"}}, b::host_platform(), a);
        std::printf("    only %s: %s\n", present, a.issues.empty() ? "no issue" : a.issues.front().c_str());
        JAGE_CHECK(a.issues.size() == 1 && a.issues.front().starts_with("sprite atlas assets/sheet/frames.spriteatlas.json packs assets/sheet/frames.png, and the ") && a.issues.front().ends_with(" is no item of the build: its page has no pack"));
    }
}

// A pack named jage would share the engine's packs jage.sprites and jage.textures-<format> with its encrypted blobs, and one named
// <pack>-<n> the file of another pack's part n; packs.json, jage packs validate and the build refuse both naming the pack.
JAGE_TEST(packs, a_pack_named_jage_or_like_a_part_of_another_pack_is_refused) {
    const auto layout = [](std::string_view name) {
        return R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]}, {"name": ")" + std::string(name) +
               R"(", "include": [{"folder": "sheet"}], "encrypted": true}, {"name": "ui", "include": [{"folder": "loose"}]}]})";
    };
    // an icon whose clear blob sorts after the encrypted page, so it is the last blob of the shared group
    std::uint8_t blue = 0;
    for (std::uint8_t v = 1; v <= 32 && blue == 0; ++v) {
        const jage::test::TempDir dir_tmp("build-pack-name-probe", false);
        std::string out, error;
        const bool built = build_sprite_packs(dir_tmp.path(), false, layout("story"), out, error, v);
        JAGE_CHECK(built);
        if (!built) break;
        std::string page, loose;
        for (const ShippedBlob& f : sprite_blobs_of(out, false)) {
            if (f.what.ends_with("page")) page = f.path;
            if (f.what.ends_with("loose sprite")) loose = f.path;
        }
        if (!page.empty() && loose > page) blue = v;
    }
    std::printf("    icon blue %d sorts its clear blob after the page\n", blue);
    JAGE_CHECK(blue != 0);
    const jage::test::TempDir dir_tmp("build-pack-name-jage", false);
    std::string out, error;
    const bool built = build_sprite_packs(dir_tmp.path(), false, layout("jage"), out, error, blue);
    std::printf("    jage: built %d, error '%s'\n", built ? 1 : 0, error.c_str());
    if (built) for (const ShippedBlob& f : sprite_blobs_of(out, false)) JAGE_CHECK(!f.what.ends_with("page") || f.encrypted);
    JAGE_CHECK(!built && error.find("pack jage: ") != std::string::npos && error.find("jage.sprites") != std::string::npos);
    JAGE_CHECK(validate_packs(p::join(dir_tmp.path(), "project")) == 1);
    const jage::test::TempDir story_tmp("build-pack-name-story", false);
    JAGE_CHECK(build_sprite_packs(story_tmp.path(), false, layout("story"), out, error, blue) && validate_packs(p::join(story_tmp.path(), "project")) == 0);
    struct Case {
        const char* packs;
        const char* refused;  // empty: accepted
    };
    const Case cases[] = {
        {R"([{"name": "jage", "include": [{"all": true}]}])", "pack jage: "},
        {R"([{"name": "art", "include": [{"all": true}]}, {"name": "art-2", "include": [{"all": true}]}])", "pack art-2: "},
        {R"([{"name": "art-12", "include": [{"all": true}]}, {"name": "art", "include": [{"all": true}]}])", "pack art-12: "},
        {R"([{"name": "art", "include": [{"all": true}]}, {"name": "art-1", "include": [{"all": true}]}, {"name": "art-02", "include": [{"all": true}]}, {"name": "jage-art", "include": [{"all": true}]}, {"name": "ui-2", "include": [{"all": true}]}])", ""},
    };
    for (const Case& k : cases) {
        jage::core::json::Value v;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(std::string(R"({"format": "jage-packs", "version": 1, "packs": )") + k.packs + "}", v, perr));
        b::PacksDocument doc;
        std::vector<std::string> issues;
        const bool ok = b::parse_packs(v, doc, issues);
        std::printf("    %s: %s\n", k.packs, issues.empty() ? "accepted" : issues.front().c_str());
        if (*k.refused == 0) JAGE_CHECK(ok && issues.empty());
        else JAGE_CHECK(!ok && issues.size() == 1 && issues.front().starts_with(k.refused));
    }
}

// An atlas, its member and a loose sprite texture in one encrypted pack ship every page and blob only in that pack's encrypted parts,
// readable with its key alone; an atlas and its member in a pack that does not ship ship neither page nor blob.
JAGE_TEST(sprites, an_atlas_and_its_members_in_one_encrypted_pack_ship_pages_and_by_path_blobs_under_its_key) {
    struct Case {
        const char* name;
        bool mobile, ship;
    };
    for (const Case k : {Case{"desktop", false, true}, Case{"mobile", true, true}, Case{"unshipped", false, false}}) {
        const jage::test::TempDir dir_tmp(std::string("build-atlas-encrypted-") + k.name, false);
        const std::string packs_json = k.ship ? R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]},
            {"name": "art", "include": [{"folder": "sheet"}, {"folder": "loose"}], "encrypted": true}]})"
                                              : R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]},
            {"name": "art", "include": [{"folder": "sheet"}], "ship": false}, {"name": "ui", "include": [{"folder": "loose"}]}]})";
        std::string out, error;
        const bool built = build_sprite_packs(dir_tmp.path(), k.mobile, packs_json, out, error);
        std::printf("    %s: built %d %s\n", k.name, built ? 1 : 0, error.c_str());
        JAGE_CHECK(built);
        if (!built) continue;
        const std::vector<ShippedBlob> blobs = sprite_blobs_of(out, k.mobile);
        const auto count = [&](std::string_view what) { return static_cast<std::size_t>(std::ranges::count_if(blobs, [&](const ShippedBlob& f) { return f.what.ends_with(what); })); };
        const std::size_t formats = k.mobile ? 2u : 1u;
        JAGE_CHECK(count("page") == formats && count("by-path blob") == formats && count("loose sprite") == formats && blobs.size() == 3u * formats);
        if (!k.ship) {
            for (const ShippedBlob& f : blobs) JAGE_CHECK(f.what.ends_with("loose sprite") ? f.pack == b::kSpritePack && !f.encrypted : f.pack == "(none)");
            continue;
        }
        for (const ShippedBlob& f : blobs) JAGE_CHECK(f.encrypted && f.pack.starts_with("art"));
        if (!k.mobile) for (const ShippedBlob& f : blobs) JAGE_CHECK(f.what.ends_with("by-path blob") || f.pack == "art.sprites");
        if (blobs.empty()) continue;
        b::Content locked, keyed;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(locked.open(out, key_of(out), error) && !locked.read(blobs.front().path, bytes, error) && error.find("encrypted") != std::string::npos);
        b::PackKey key{};
        key.fill(static_cast<std::uint8_t>('a'));
        JAGE_CHECK(keyed.open(out, key_of(out), error));
        keyed.set_key("art", key);
        for (const ShippedBlob& f : blobs) JAGE_CHECK(keyed.read(f.path, bytes, error) && !bytes.empty());
    }
}

// A UI stylesheet that names an atlas member's sprite by its id, or a renamed sprite by its alias id, ships the member's source in a
// built game (manual 28, "Sprite atlases"), so the sprite: image source draws there; without the stylesheet the source stays home.
JAGE_TEST(sprites, a_stylesheet_naming_a_sprite_by_id_or_alias_ships_its_sheet) {
    const jage::test::TempDir dir_tmp("build-sprites-uss", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const jage::assets::AssetId sheet = jage::assets::AssetId::parse(kSheetId);
    const std::string f1 = jage::assets::AssetId::sub(sheet, jage::assets::sprite_subasset_name("f1")).str();
    const std::string renamed = jage::assets::AssetId::sub(sheet, jage::assets::sprite_subasset_name("old_f1")).str();
    const char* names[] = {"id", "alias"};
    bool shipped[2] = {false, false};
    for (int k = 0; k < 2; ++k) {
        const std::string project = make_sprite_project(p::join(dir, std::string(names[k]) + "/project"));
        std::string manifest_text;
        JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), manifest_text));
        j::Value manifest = parse(manifest_text);
        j::Array entries = manifest.find("entries")->as_array();
        entries[0].set("aliases", parse(R"([{"name": ")" + jage::assets::sprite_subasset_name("old_f1") + R"(", "id": ")" + renamed + R"(", "of": ")" + jage::assets::sprite_subasset_name("f1") + R"("}])"));
        entries.push_back(parse(R"({"id": "00000000000000d4", "path": "ui/menu.uss", "licence": "proprietary", "settings": {}})"));
        manifest.set("entries", j::Value(std::move(entries)));
        JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), j::write(manifest)));
        JAGE_CHECK(p::create_directories(p::join(project, "assets/ui")));
        JAGE_CHECK(p::write_text(p::join(project, "assets/ui/menu.uss"), ".panel { background-image: url('sprite:" + (k == 0 ? f1 : renamed) + "'); }\n"));
        const std::string out = p::join(dir, std::string(names[k]) + "/out");
        const b::BuildResult r = build(project, runtime, out);
        b::Content c;
        std::string error;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(c.open(out, key_of(out), error));
        shipped[k] = c.read("assets/sheet/frames.png", bytes, error);
        std::printf("    by %s: the sheet's source %s, %llu member sources shipped\n", names[k], shipped[k] ? "ships" : "stays home", static_cast<unsigned long long>(r.sprite_sources_shipped));
    }
    JAGE_CHECK(shipped[0] && shipped[1]);
}

// A stylesheet keeps a texture's source by a whole file name only: Button_frames.png keeps no frames.png, a bare frames.png does.
JAGE_TEST(sprites, a_stylesheet_keeps_a_textures_source_by_a_whole_file_name_only) {
    const jage::test::TempDir dir_tmp("build-uss-bare-name", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const char* sheets[] = {".panel { background-image: url(\"ui/Button_frames.png\"); }\n", ".panel { background-image: url(\"ui/Button_frames.png\"); }\n.b { background-image: url('frames.png'); }\n"};
    bool shipped[2] = {true, false};
    for (int k = 0; k < 2; ++k) {
        const std::string project = make_sprite_project(p::join(dir, std::to_string(k) + "/project"));
        std::string manifest_text;
        JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), manifest_text));
        j::Value manifest = parse(manifest_text);
        j::Array entries = manifest.find("entries")->as_array();
        entries.push_back(parse(R"({"id": "00000000000000d4", "path": "ui/menu.uss", "licence": "proprietary", "settings": {}})"));
        manifest.set("entries", j::Value(std::move(entries)));
        JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), j::write(manifest)));
        JAGE_CHECK(p::create_directories(p::join(project, "assets/ui")));
        JAGE_CHECK(p::write_text(p::join(project, "assets/ui/menu.uss"), sheets[k]));
        const std::string out = p::join(dir, std::to_string(k) + "/out");
        build(project, runtime, out);
        b::Content c;
        std::string error;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(c.open(out, key_of(out), error));
        shipped[k] = c.read("assets/sheet/frames.png", bytes, error);
        std::printf("    %s: the source ships %s (%zu bytes)\n", k == 0 ? "Button_frames.png" : "bare frames.png", shipped[k] ? "yes" : "no", shipped[k] ? bytes.size() : std::size_t{0});
    }
    JAGE_CHECK(!shipped[0] && shipped[1]);
}

// Two clean checkouts of a 2D project build the same sprite table, sprite pack and texture table, with zero patch delta.
JAGE_TEST(determinism, a_sprite_project_has_zero_delta) {
    const jage::test::TempDir dir_tmp("build-sprites-det", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string first = make_sprite_project(p::join(dir, "a/project"));
    const std::string second = p::join(dir, "elsewhere/b/project");
    copy_checkout(first, second);
    const b::BuildResult r1 = build(first, runtime, p::join(dir, "out1"));
    const b::BuildResult r2 = build(second, runtime, p::join(dir, "out2"));
    std::string t1, t2, x1, x2;
    std::vector<std::uint8_t> pack1, pack2;
    JAGE_CHECK(p::read_text(p::join(first, jage::assets::kSpriteBuildTablePath), t1) && p::read_text(p::join(second, jage::assets::kSpriteBuildTablePath), t2));
    JAGE_CHECK(p::read_text(p::join(first, jage::assets::kTextureTablePath), x1) && p::read_text(p::join(second, jage::assets::kTextureTablePath), x2));
    JAGE_CHECK(p::read_file(p::join(layout(p::join(dir, "out1")), "packs/jage.sprites.jagepack"), pack1) && p::read_file(p::join(layout(p::join(dir, "out2")), "packs/jage.sprites.jagepack"), pack2));
    const b::PatchReport pr = estimate(p::join(dir, "out1"), p::join(dir, "out2"));
    std::printf("    sprite table %zu bytes, texture table %zu bytes, sprite pack %zu bytes; patch download %llu\n", t1.size(), x1.size(), pack1.size(), static_cast<unsigned long long>(pr.download));
    JAGE_CHECK(!r1.build_id.empty() && r1.build_id == r2.build_id && r1.sprites == 5 && r2.sprites == 5);
    JAGE_CHECK(!t1.empty() && t1 == t2 && x1 == x2 && x1.find("sheet/frames.png") != std::string::npos && !pack1.empty() && pack1 == pack2);
    JAGE_CHECK(pr.download == 0 && pr.files.empty() && pr.changed_packages.empty());
}

// Two clean checkouts of that project built for a mobile runtime write the same sprite and texture tables and texture packs per format, with zero patch delta.
JAGE_TEST(determinism, a_mobile_sprite_project_has_zero_delta) {
    namespace a = jage::assets;
    const jage::test::TempDir dir_tmp("build-sprites-det-mobile", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"family\": \"mobile\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    const std::string first = make_sprite_project(p::join(dir, "a/project"));
    JAGE_CHECK(p::write_text(p::join(first, "assets/sheet/frames.spriteatlas.json"), R"({"include": ["sheet"], "compression": "normal", "filter_mode": "point"})"));
    const std::string second = p::join(dir, "elsewhere/b/project");
    copy_checkout(first, second);
    const b::BuildResult r1 = build(first, runtime, p::join(dir, "out1"));
    const b::BuildResult r2 = build(second, runtime, p::join(dir, "out2"));
    JAGE_CHECK(r1.texture_packs.size() == 2 && r2.texture_packs.size() == 2);
    a::TexturePacks packs;
    std::size_t same = 0, files = 0;
    for (const std::string& format : packs.formats) {
        const std::string sprite_table = a::sprite_format_table_path(packs, format), texture_table = a::texture_format_table_path(packs, format);
        const std::string pack = "packs/" + a::texture_format_pack(format) + ".jagepack";
        std::string s1, s2, t1, t2;
        std::vector<std::uint8_t> pack1, pack2;
        const bool read = p::read_text(p::join(first, sprite_table), s1) && p::read_text(p::join(second, sprite_table), s2) && p::read_text(p::join(first, texture_table), t1) &&
                          p::read_text(p::join(second, texture_table), t2) && p::read_file(p::join(layout(p::join(dir, "out1")), pack), pack1) && p::read_file(p::join(layout(p::join(dir, "out2")), pack), pack2);
        const bool equal = read && !s1.empty() && s1 == s2 && t1 == t2 && t1.find("sheet/frames.png") != std::string::npos && !pack1.empty() && pack1 == pack2;
        std::printf("    %s: sprite table %s %zu bytes, texture table %s %zu bytes, %s %zu bytes, equal %d\n", format.c_str(), sprite_table.c_str(), s1.size(), texture_table.c_str(), t1.size(), pack.c_str(), pack1.size(), equal ? 1 : 0);
        JAGE_CHECK(read && equal);
        files += 3;
        if (equal) same += 3;
    }
    const b::PatchReport pr = estimate(p::join(dir, "out1"), p::join(dir, "out2"));
    std::printf("    %zu of %zu files the same; patch download %llu\n", same, files, static_cast<unsigned long long>(pr.download));
    JAGE_CHECK(files == 6 && same == files);
    JAGE_CHECK(!r1.build_id.empty() && r1.build_id == r2.build_id && r1.sprites == 5 && r2.sprites == 5);
    JAGE_CHECK(pr.download == 0 && pr.files.empty() && pr.changed_packages.empty());
}

// Bytes no pack compresses or joins: a package that a gap of the list cannot hold.
std::vector<std::uint8_t> loose_bytes(std::uint32_t seed, std::size_t n) {
    std::vector<std::uint8_t> out(n);
    for (std::uint8_t& x : out) { seed = seed * 1664525u + 1013904223u; x = static_cast<std::uint8_t>(seed >> 24); }
    return out;
}

// Puts `member` with these asset paths into a scene or prefab folder's scene.json.
void name_assets(const std::string& folder, std::string_view member, const std::vector<std::string>& paths) {
    std::string text;
    JAGE_CHECK(p::read_text(p::join(folder, "scene.json"), text));
    std::string list;
    for (const std::string& a : paths) list += (list.empty() ? "\"" : ", \"") + a + "\"";
    const std::size_t at = text.rfind('}');
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) text.insert(at, ", \"" + std::string(member) + "\": [" + list + "]");
    JAGE_CHECK(p::write_text(p::join(folder, "scene.json"), text));
}

// A build's list against its own packs: how many bytes of the package a content path names are listed, and its stored size.
struct Listing {
    std::vector<b::StartRead> reads;
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> covered;  // by content path
    std::vector<std::string> pack_names;
    bool whole(const std::string& path) const { const auto it = covered.find(path); return it != covered.end() && it->second.second != 0 && it->second.first == it->second.second; }
    bool untouched(const std::string& path) const { const auto it = covered.find(path); return it != covered.end() && it->second.second != 0 && it->second.first == 0; }
};
Listing listing_of(const std::string& out) {
    Listing l;
    std::string text, error;
    j::Value m;
    j::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text) && j::parse(text, m, perr));
    const j::Value *packs = m.find("packs"), *content = m.find("content");
    if (packs == nullptr || content == nullptr) { JAGE_CHECK(false); return l; }
    std::vector<b::Pack> open(packs->as_array().size());
    std::vector<std::uint64_t> sizes;
    for (std::size_t i = 0; i < open.size(); ++i) {
        JAGE_CHECK(open[i].open(p::join(layout(out), packs->as_array()[i].find("file")->as_string()), error));
        sizes.push_back(open[i].size());
        l.pack_names.push_back(packs->as_array()[i].find("name")->as_string());
    }
    std::size_t skipped = 0;
    l.reads = b::detail::read_start_reads(m.find("start_reads"), sizes, skipped);
    JAGE_CHECK(m.find("start_reads") != nullptr && skipped == 0);
    for (const j::Value& c : content->as_array()) {
        const auto pack = static_cast<std::size_t>(c.find("pack")->as_int());
        for (const b::PackEntry& e : open[pack].entries()) {
            if (e.hash.hex() != c.find("hash")->as_string()) continue;
            std::uint64_t n = 0;
            for (const b::StartRead& r : l.reads) {
                if (r.pack != pack) continue;
                const std::uint64_t from = std::max(r.offset, e.offset), to = std::min(r.offset + r.size, e.offset + e.stored);
                if (to > from) n += to - from;
            }
            l.covered[c.find("path")->as_string()] = {n, e.stored};
        }
    }
    return l;
}

// The boot scene with its prefab and what a document of its names, another scene and an asset nobody names, each asset too large for a gap of the list.
std::string make_start_project(const std::string& root) {
    (void)make_project(root);
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(project.open(root, error) && project.add_document("arena", "scene", false, false, &error) && project.add_document("lamp", "prefab", false, false, &error));
    std::uint32_t seed = 1;
    for (const char* f : {"a_start", "b_arena", "c_prefab", "d_arena", "e_deep", "f_nobody"}) JAGE_CHECK(p::write_file(p::join(root, "assets/art/" + std::string(f) + ".bytes"), loose_bytes(seed++, 200'000)));
    JAGE_CHECK(p::write_text(p::join(root, "assets/art/list.json"), R"({"next": "art/e_deep.bytes"})" "\n"));
    JAGE_CHECK(project.save(error));
    std::vector<jage::scene::Issue> issues;
    for (const char* folder : {"scenes/arena", "prefabs/lamp"}) {
        jage::scene::Document d;
        (void)d.load(p::join(root, folder), issues);
        d.create("Root", jage::scene::LocalId{});
        JAGE_CHECK(d.save(p::join(root, folder), issues));
    }
    jage::scene::Document scene;
    JAGE_CHECK(scene.load(p::join(root, "scenes/main"), issues));
    auto lamp = std::make_unique<jage::scene::PrefabInstance>();
    lamp->path = "prefabs/lamp";
    scene.create("Lamp", jage::scene::LocalId{}).prefab = std::move(lamp);
    JAGE_CHECK(scene.save(p::join(root, "scenes/main"), issues));
    name_assets(p::join(root, "scenes/main"), "opens", {"art/a_start.bytes", "art/list.json"});
    name_assets(p::join(root, "prefabs/lamp"), "holds", {"art/c_prefab.bytes"});
    name_assets(p::join(root, "scenes/arena"), "opens", {"art/b_arena.bytes", "art/d_arena.bytes"});
    return root;
}

JAGE_TEST(determinism, pack_bytes_and_build_id_ignore_cache_history) {
    const jage::test::TempDir tmp("block-history");
    const auto warm = make_project(tmp.child("warm/project"));
    const auto cold = tmp.child("cold/project");
    const auto runtime = make_runtime(tmp.child("runtime"));
    for (const char* folder : {"kept", "named"}) {
        const auto dir = p::join(warm, std::string("assets/") + folder);
        JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(dir, "z.bytes"), "last"));
        list_sources(warm);
        const auto earlier = p::join(dir, "a.bytes");
        JAGE_CHECK(p::write_text(earlier, "first"));
        list_sources(warm);
        JAGE_CHECK(p::remove_file(earlier));
        list_sources(warm);
        JAGE_CHECK(p::write_text(earlier, "first"));
    }
    JAGE_CHECK(p::write_text(p::join(warm, "assets/menu.xml"), R"(<menu a="named/a.bytes" z="named/z.bytes"/>)"));
    name_assets(p::join(warm, "scenes/main"), "menu", {"menu.xml"});
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(warm, error));
    project.settings().set("build", parse(R"({"keep_assets":["kept/"]})"));
    JAGE_CHECK(project.save(error));
    list_sources(warm);
    copy_checkout(warm, cold);
    const auto left = tmp.child("from-history"), right = tmp.child("fresh");
    const auto a = build(warm, runtime, left);
    const auto bld = build(cold, runtime, right);
    JAGE_CHECK(!a.build_id.empty() && a.build_id == bld.build_id && estimate(left, right).download == 0);
    for (const char* name : {"kept", "named"}) {
        const auto file = std::string("packs/") + name + ".jagepack";
        std::vector<std::uint8_t> x, y;
        JAGE_CHECK(p::read_file(p::join(layout(left), file), x) && p::read_file(p::join(layout(right), file), y) && x == y);
        b::Pack pack;
        JAGE_CHECK(pack.open_bytes(x, error));
        const auto* first = pack.find(jage::core::sha256(std::string_view("first")));
        const auto* last = pack.find(jage::core::sha256(std::string_view("last")));
        JAGE_CHECK(first && last && first->offset < last->offset);
    }
}

JAGE_TEST(packs, two_scenes_share_a_block_in_first_need_order) {
    const jage::test::TempDir tmp("two-starts");
    const auto root = make_start_project(p::join(tmp.path(), "project"));
    const auto runtime = make_runtime(p::join(tmp.path(), "runtime"));
    const auto out = p::join(tmp.path(), "out");
    JAGE_CHECK(p::create_directories(p::join(root, "assets/pieces")));
    std::uint32_t seed = 12;
    for (const char* name : {"b", "m", "z"})
        JAGE_CHECK(p::write_file(p::join(root, std::string("assets/pieces/") + name + ".bytes"), loose_bytes(seed++, 300000)));
    name_assets(p::join(root, "scenes/main"), "pieces", {"pieces/z.bytes", "pieces/b.bytes", "pieces/m.bytes"});
    name_assets(p::join(root, "scenes/arena"), "pieces", {"pieces/z.bytes", "pieces/b.bytes"});
    (void)build(root, runtime, out);
    b::ChunkIndex index;
    std::string error;
    JAGE_CHECK(b::index_build(out, 0, index, error));
    const auto release = b::index_json(index);
    std::map<std::string, std::int64_t> block, offset;
    for (const auto& entry : release.find("content")->as_array()) {
        const auto& path = entry.find("path")->as_string();
        if (!path.starts_with("assets/pieces/")) continue;
        offset[path] = entry.find("offset")->as_int();
        if (const auto* number = entry.find("block")) block[path] = number->as_int();
    }
    const std::string z = "assets/pieces/z.bytes", b_path = "assets/pieces/b.bytes", m = "assets/pieces/m.bytes";
    JAGE_CHECK(offset.size() == 3 && offset[z] < offset[b_path] && offset[b_path] < offset[m]);
    JAGE_CHECK(block.size() == 3 && block[z] > 0 && block[z] == block[b_path] && block[z] != block[m]);
}

JAGE_TEST(incremental, an_earlier_name_in_another_pack_keeps_the_same_order_key) {
    const jage::test::TempDir tmp("build-local-rank", false);
    const auto root = make_project(p::join(tmp.path(), "project"));
    const auto runtime = make_runtime(p::join(tmp.path(), "runtime"));
    const auto out = p::join(tmp.path(), "out");
    const auto folder = p::join(root, "scenes/main");
    const auto scene = p::join(folder, "scene.json");
    std::string original;
    JAGE_CHECK(p::read_text(scene, original));
    name_assets(folder, "opens", {"ui/a.png", "ui/b.png"});
    (void)build(root, runtime, out);
    const auto ui = p::join(layout(out), "packs/ui.jagepack");
    std::vector<std::uint8_t> first, second;
    JAGE_CHECK(p::read_file(ui, first));
    JAGE_CHECK(p::write_file(p::join(root, "assets/art/early.bytes"), loose_bytes(3, 54)));
    JAGE_CHECK(p::write_text(scene, original));
    name_assets(folder, "opens", {"art/early.bytes", "ui/a.png", "ui/b.png"});
    const auto next = build(root, runtime, out);
    JAGE_CHECK(std::ranges::any_of(next.packs, [](const b::PackReport& pack) { return pack.name == "ui" && pack.reused; }));
    JAGE_CHECK(p::read_file(ui, second) && first == second);
    b::ChunkIndex index;
    std::string error;
    JAGE_CHECK(b::index_build(out, 0, index, error));
    const auto release = b::index_json(index);
    JAGE_CHECK(std::ranges::any_of(release.find("content")->as_array(), [](const auto& entry) {
        return entry.find("path")->as_string() == "assets/ui/b.png" && entry.find("block") && entry.find("block")->as_int() > 0;
    }));
}

JAGE_TEST(packs, the_build_command_reports_reads_and_the_download_for_a_new_order) {
    const jage::test::TempDir tmp("block-report");
    const auto root = make_project(p::join(tmp.path(), "project"));
    const auto runtime = make_runtime(p::join(tmp.path(), "runtime"));
    const auto base = p::join(tmp.path(), "base"), out = p::join(tmp.path(), "out");
    (void)build(root, runtime, base);
    const std::string platform = b::host_platform();
    std::vector<std::string_view> args{"build", root, "--platform", platform, "--out", out, "--runtime", runtime, "--base", base, "--reblock"};
    p::ProcessResult text;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, text) && text.exit_code == 0);
    JAGE_CHECK(text.stdout_text.contains("largest start") && text.stdout_text.contains("bytes needed") &&
               text.stdout_text.contains("download with new blocks: ") && text.stdout_text.contains("MiB"));
    args.push_back("--json");
    p::ProcessResult json;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, json) && json.exit_code == 0);
    j::Value report;
    j::ParseError error;
    JAGE_CHECK(j::parse(json.stdout_text, report, error));
    const auto* blocks = report.find("blocks");
    JAGE_CHECK(blocks && blocks->find("count") && blocks->find("min_bytes") && blocks->find("max_bytes") &&
               blocks->find("reads_before") && blocks->find("reads_after") && blocks->find("needed_bytes") && blocks->find("extra_bytes"));
    JAGE_CHECK(report.find("patch") && report.find("patch")->find("download"));
    args.insert(args.end(), {"--store", "1", "--sequence", "9"});
    p::ProcessResult over;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, over) && over.exit_code == 1);
    JAGE_CHECK(j::parse(over.stdout_text, report, error) && report.find("patch") && report.find("patch")->find("within_budget") &&
               !report.find("patch")->find("within_budget")->as_bool());
}

JAGE_TEST(incremental, pack_ranks_ignore_unrelated_user_numbers) {
    std::vector<b::detail::BlockSource> sources{{"a", "1", 10, {{{1}}, 2}}, {"b", "2", 10, {{{3}}, 5}}};
    const auto key = b::detail::order_key(sources, {});
    for (auto& source : sources) {
        source.need.users.bits.insert(source.need.users.bits.begin(), 0);
        ++source.need.order;
    }
    JAGE_CHECK(b::detail::order_key(sources, {}) == key);
    sources[0].need.users.insert(65);
    JAGE_CHECK(b::detail::order_key(sources, {}) != key);
}

JAGE_TEST(packs, three_prefabs_of_the_same_two_scenes_supply_one_block) {
    b::detail::LoadUses uses;
    for (const char* start : {"scene:one", "scene:two"}) {
        uses.root(start, start);
        for (const char* name : {"oak", "ash", "elm"}) {
            const auto prefab = std::string("prefab:") + name;
            uses.root(prefab, prefab);
            uses.name(start, prefab);
            uses.name(prefab, name);
        }
    }
    uses.root("loose", "prefab:loose");
    uses.name("loose", "loose-part");
    uses.root("ash", "sequence:ash");
    uses.root("elm", "localization:elm");
    uses.spread();
    std::vector<b::detail::BlockSource> parts;
    for (const char* name : {"oak", "ash", "elm"}) {
        JAGE_CHECK(uses.items[name].users.count() == 2);
        parts.push_back({name, name, 32, uses.items[name]});
    }
    const auto order = b::detail::place_blocks(parts, {}, {4096, 4096, 0, b::kMiB});
    JAGE_CHECK(order.size() == 3 && order[0].block == order[1].block && order[1].block == order[2].block);
    JAGE_CHECK(uses.items["loose-part"].users.contains(uses.ids.at("prefab:loose")));
}

JAGE_TEST(packs, block_ranges_trim_the_ends_and_join_gaps_through_256_kib) {
    constexpr std::uint64_t gap = 256 * 1024;
    std::vector<b::PackEntry> parts(6);
    std::uint64_t end = 10;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i == 3) end += gap;
        if (i == 4) end += gap + 1;
        parts[i].offset = end;
        parts[i].stored = 4;
        end += 4;
    }
    const b::PackBlock block{10, end - 10, parts};
    const auto runs = block.ranges(std::array<std::uint8_t, 6>{0, 1, 1, 1, 1, 0});
    JAGE_CHECK(runs.size() == 2 && runs.front().offset == 14 && runs.front().size == 12 + gap &&
               runs.back().offset == parts[4].offset && runs.back().size == 4);
    const auto one = block.ranges(std::array<std::uint8_t, 6>{0, 0, 0, 1, 0, 0});
    JAGE_CHECK(one.size() == 1 && one.front().offset == parts[3].offset && one.front().size == 4);
    JAGE_CHECK(block.ranges(std::array<std::uint8_t, 6>{}).empty() && block.ranges({}).empty());
}

JAGE_TEST(packs, a_shared_dependency_counts_once_and_a_hole_counts_only_when_read) {
    b::detail::LoadUses uses;
    uses.root("chunk", "chunk:map/0");
    uses.root("room", "scene:room");
    uses.name("chunk", "prefab");
    uses.name("room", "prefab");
    uses.name("prefab", "list");
    uses.name("list", "image");
    uses.name("list", "prefab");
    uses.name("room", "sound");
    uses.name("chunk", "other");
    uses.spread();
    uses.file("a", "image");
    uses.file("b", "other");
    uses.file("c", "sound");
    JAGE_CHECK(uses.files["a"].users.count() == 2 && uses.files["a"].users.contains(uses.ids.at("scene:room")) && uses.files["a"].users.contains(uses.ids.at("chunk:map/0")));
    std::vector<std::vector<b::PackEntry>> packs(1);
    j::Array content;
    for (const char* path : {"a", "b", "c"}) {
        const auto hash = jage::core::sha256(std::string_view(path));
        packs.front().push_back({hash, packs.front().size() * 4, 4, 4, b::Compression::None, false, 1});
        content.emplace_back(j::Object{{"path", j::Value(path)}, {"pack", j::Value(0)}, {"hash", j::Value(hash.hex())}});
    }
    const auto dense = b::detail::measure_blocks(uses, content, packs, {});
    JAGE_CHECK(dense.count == 1 && dense.smallest == 12 && dense.largest == 12 && dense.before == 2 && dense.after == 1 && dense.needed == 8 && dense.extra == 4);
    packs.front().back().offset = 4 + 256 * 1024;
    const auto limit = b::detail::measure_blocks(uses, content, packs, {});
    JAGE_CHECK(limit.before == 2 && limit.after == 1 && limit.needed == 8 && limit.extra == 256 * 1024);
    ++packs.front().back().offset;
    const auto sparse = b::detail::measure_blocks(uses, content, packs, {});
    JAGE_CHECK(sparse.before == 2 && sparse.after == 2 && sparse.needed == 8 && sparse.extra == 0);
}

JAGE_TEST(packs, a_head_and_a_sealed_body_verify_independently_of_their_neighbours) {
    const auto a = loose_bytes(1, 4096), bdy = loose_bytes(2, 132), small = loose_bytes(3, 32);
    b::PackKey key{};
    const b::PackageInput head{jage::core::sha256(small), small, b::Compression::None, nullptr, 1};
    const std::vector<b::PackageInput> inputs{
        {jage::core::sha256(a), a, b::Compression::Deflate, nullptr, 2, 0, &head},
        {jage::core::sha256(bdy), bdy, b::Compression::None, nullptr, 2}};
    std::vector<b::PackEntry> entries;
    auto bytes = b::write_pack(inputs, 4096, &key, entries);
    std::string error;
    b::Pack pack;
    JAGE_CHECK(pack.open_bytes(bytes, error) && pack.version() == 4);
    const auto* body = pack.find(inputs.front().hash);
    const auto* coarse = body ? pack.head(*body) : nullptr;
    JAGE_CHECK(coarse && coarse->block == 1 && coarse->offset == 0 && coarse->stored == small.size() + 16);
    if (!coarse) return;
    std::vector<std::uint8_t> plain;
    JAGE_CHECK(pack.block(*coarse).parts.size() == 1 && pack.read(*coarse, &key, plain, error) && plain == small);
    const auto block = pack.block(*body);
    JAGE_CHECK(block.parts.size() == 2 && block.offset == body->offset);
    if (block.parts.size() != 2) return;
    const auto range = std::span<const std::uint8_t>(bytes).subspan(block.offset, block.size);
    std::vector<std::uint8_t> read(range.begin(), range.end());
    read.back() ^= 1;
    const auto first = std::span<const std::uint8_t>(read).first(body->stored);
    JAGE_CHECK(!pack.read_part(*body, first, nullptr, plain, error));
    JAGE_CHECK(!pack.read_part(*body, first.first(first.size() - 1), &key, plain, error));
    JAGE_CHECK(pack.read_part(*body, first, &key, plain, error) && plain == a);
    const auto& last = block.parts.back();
    JAGE_CHECK(!pack.read_part(last, std::span<const std::uint8_t>(read).last(last.stored), &key, plain, error));
    JAGE_CHECK(pack.read_packages() == 2 && !pack.head(last));
    const auto table = pack.table_offset();
    bytes[table + 2 * 64 + 58] = 0;
    const auto hash = jage::core::sha256(std::span<const std::uint8_t>(bytes).subspan(table, bytes.size() - table - 64));
    std::memcpy(bytes.data() + bytes.size() - 32, hash.bytes.data(), 32);
    b::Pack malformed;
    JAGE_CHECK(!malformed.open_bytes(bytes, error) && error.find("head") != std::string::npos);
    const b::PackageInput lone{inputs.front().hash, a};
    const auto old = b::write_pack(std::span(&lone, 1), 4096, nullptr, entries);
    b::Pack legacy;
    JAGE_CHECK(legacy.open_bytes(old, error) && legacy.version() == 3 && legacy.block(legacy.entries().front()).parts.size() == 1);
}

JAGE_TEST(packs, small_groups_choose_the_closest_fit_and_keep_an_unrelated_singleton) {
    using namespace b::detail;
    const BlockLayout rule{4096, 4096, 0, 64 * b::kMiB};
    std::vector<BlockSource> parts{
        {"a", "1", 300000, {{{7}}}}, {"b", "2", 300000, {{{27}}}},
        {"c", "3", 32, {{{3}}}}, {"d", "4", 32, {{{97}}}},
        {"e", "5", 9 * b::kMiB, {{{7}}}}, {"f", "6", 16, {{{7}}}}};
    const auto all = place_blocks(parts, {}, rule);
    std::map<std::size_t, std::uint32_t> blocks;
    for (const auto& entry : all) blocks[entry.source] = entry.block;
    JAGE_CHECK(all.size() == 6 && blocks[2] == blocks[0] && blocks[2] != blocks[1] && blocks[3] != blocks[0] && blocks[3] != blocks[1]);
    JAGE_CHECK(blocks[4] != blocks[0] && blocks[4] != blocks[5]);
    const Previous prior{{"a", {1, 3, 0, 300000}}, {"removed", {1, 3, 303104, 4096}}, {"c", {1, 3, 307200, 32}}};
    parts[5].need.users = parts[0].need.users;
    const auto saved = place_blocks(parts, prior, rule);
    JAGE_CHECK(saved.size() == 6 && saved[0].source == 0 && saved[1].source == 2 && saved[1].offset == 307200 && saved[2].source == 5 && saved[2].block == 3);
}

JAGE_TEST(packs, fallback_users_share_a_part_only_when_no_start_reaches_it) {
    b::detail::LoadUses uses;
    uses.root("common-part", "scene:start");
    for (const char* name : {"localization:one", "localization:two", "sequence:title", "prefab:menu"}) {
        uses.root("loose", name);
        uses.root("common-part", name);
    }
    uses.name("loose", "child");
    uses.spread();
    JAGE_CHECK(uses.items["loose"].users.count() == 4 && uses.items["child"].users.count() == 4);
    JAGE_CHECK(uses.items["common-part"].users.count() == 1 && uses.items["common-part"].users.contains(uses.ids.at("scene:start")));
}

JAGE_TEST(packs, additions_use_only_the_remaining_aligned_gap_and_keep_the_next_offset) {
    using namespace b::detail;
    const BlockLayout rule{4096, 4096, 0, 16384};
    const Previous prior{{"a", {1, 1, 0, 100}}, {"z", {1, 2, 4096, 100}}};
    std::vector<BlockSource> parts{{"a", "1", 100, {{{1}}}}, {"b", "2", 3996, {{{1}}}}, {"z", "3", 100, {{{2}}}}};
    const auto fits = place_blocks(parts, prior, rule);
    JAGE_CHECK(fits.size() == 3 && fits[1].source == 1 && fits[1].offset == 100 && fits[1].block == 1 && fits[2].offset == 4096);
    ++parts[1].stored;
    const auto spill = place_blocks(parts, prior, rule);
    JAGE_CHECK(spill.size() == 3 && spill[1].source == 2 && spill[1].offset == 4096 && spill[1].block == 2 &&
               spill[2].source == 1 && spill[2].offset >= 4196 && spill[2].block > 2);
}

JAGE_TEST(packs, a_first_survivor_falls_back_to_zero_when_its_table_would_exceed_the_file_limit) {
    using namespace b::detail;
    const BlockLayout rule{4096, 4096, 0, 8192};
    const Previous prior{{"a", {1, 7, 4096, 100}}};
    const auto kept = place_blocks({{"a", "1", 100, {}}}, prior, rule);
    JAGE_CHECK(kept.size() == 1 && kept.front().part == 1 && kept.front().offset == 0 && kept.front().block == 7);
}

JAGE_TEST(packs, an_older_index_supplies_offsets_and_an_unusable_release_warns_by_name) {
    const jage::test::TempDir tmp("release-slots");
    b::ChunkIndex old;
    old.chunk = b::kMiB;
    old.content = {{"a", "1", "packs/data.jagepack", 4, 500}, {"z", "2", "packs/data.jagepack", 4, 20}};
    auto json = b::index_json(old);
    for (auto& row : json.find("content")->as_array()) {
        row.erase("block");
        row.erase("stored");
    }
    const auto base = tmp.child("index.json");
    JAGE_CHECK(p::write_text(base, j::write(json)));
    std::string error;
    b::ChunkIndex index;
    JAGE_CHECK(b::detail::release_order(base, index, error));
    const auto order = b::detail::place_blocks({{"a", "1", 4, {}}, {"z", "2", 4, {}}},
        b::detail::previous_order(index, "data"), {4096, 4096, 0, b::kMiB});
    JAGE_CHECK(order.size() == 2 && order[0].source == 1 && order[0].offset == 20 && order[1].source == 0 && order[1].offset == 500);
    json.find("content")->as_array().back().erase("offset");
    JAGE_CHECK(p::write_text(base, j::write(json)));
    b::BuildOptions options;
    options.project = make_project(tmp.child("project"));
    options.platform = b::host_platform();
    options.runtime = make_runtime(tmp.child("runtime"));
    options.out = tmp.child("out");
    options.base = base;
    b::BuildResult result;
    JAGE_CHECK(listed_build(options, result, error));
    JAGE_CHECK(std::ranges::any_of(result.warnings, [&](const auto& w) { return w.contains(base) && w.contains("offset"); }));
    JAGE_CHECK(p::write_text(base, "{"));
    const std::vector<std::string_view> args{"build", options.project, "--platform", options.platform, "--out", options.out,
                                              "--runtime", options.runtime, "--base", base, "--json"};
    p::ProcessResult run;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, run) && run.exit_code == 2);
    const auto report = parse(run.stdout_text);
    JAGE_CHECK(report.find("build") && !report.find("patch") && report.find("warnings") &&
               std::ranges::any_of(report.find("warnings")->as_array(), [&](const auto& w) {
                   return w.as_string().contains(base) && w.as_string().contains("patch estimate unavailable");
               }));
    const auto folder = tmp.child("old");
    JAGE_CHECK(p::create_directories(folder));
    JAGE_CHECK(!b::detail::release_order(folder, index, error) && error.contains("manifest.json"));
    JAGE_CHECK(p::write_text(p::join(folder, "manifest.json"), R"({"packs":[{"file":"lost.jagepack"}]})"));
    JAGE_CHECK(!b::detail::release_order(folder, index, error) && error.contains("lost.jagepack"));
}

JAGE_TEST(packs, five_scenes_share_one_copy_and_a_release_appends_in_one_block) {
    const jage::test::TempDir tmp("build-five-starts", false);
    const auto& dir = tmp.path();
    const auto root = make_project(p::join(dir, "project"));
    const auto runtime = make_runtime(p::join(dir, "runtime"));
    const auto first = p::join(dir, "first"), second = p::join(dir, "second");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(project.open(root, error) && p::create_directories(p::join(root, "assets/shared")));
    const auto put = [&](const std::string& name, std::uint32_t seed) {
        JAGE_CHECK(p::write_file(p::join(root, "assets/shared/" + name + ".bytes"), loose_bytes(seed, 150000)));
    };
    put("z", 1);
    put("b", 2);
    put("alias", 2);
    for (std::uint32_t i = 0; i < 5; ++i) {
        const auto name = i == 0 ? std::string("main") : "room" + std::to_string(i);
        const auto folder = p::join(root, "scenes/" + name);
        if (i) {
            JAGE_CHECK(project.add_document(name, "scene", false, false, &error));
            jage::scene::Document scene;
            std::vector<jage::scene::Issue> issues;
            (void)scene.load(folder, issues);
            scene.create("Root", jage::scene::LocalId{});
            JAGE_CHECK(scene.save(folder, issues));
        }
        put(name, 3 + i);
        name_assets(folder, "parts", {"shared/z.bytes", "shared/b.bytes", "shared/alias.bytes", "shared/" + name + ".bytes"});
    }
    JAGE_CHECK(project.save(error));
    const auto a = build(root, runtime, first);
    const auto copy = build(root, runtime, second);
    JAGE_CHECK(a.blocks.count && a.blocks.before > a.blocks.after && a.blocks.needed >= 450000);
    JAGE_CHECK(a.build_id == copy.build_id && estimate(first, second).download == 0);
    const auto path = [](const std::string& out) { return p::join(layout(out), "packs/shared.jagepack"); };
    std::vector<std::uint8_t> raw, other;
    JAGE_CHECK(p::read_file(path(first), raw) && p::read_file(path(second), other) && raw == other);
    b::Pack pack;
    JAGE_CHECK(pack.open_bytes(raw, error) && pack.entries().size() == 7);
    std::set<std::uint32_t> seen;
    std::size_t served = 0;
    for (const auto& e : pack.entries()) {
        if (!seen.insert(e.block).second) continue;
        const auto block = pack.block(e);
        const auto once = std::span<const std::uint8_t>(raw).subspan(block.offset, block.size);
        for (const auto& part : block.parts) {
            std::vector<std::uint8_t> plain;
            JAGE_CHECK(pack.read_part(part, once.subspan(part.offset - block.offset, part.stored), nullptr, plain, error));
            ++served;
        }
    }
    JAGE_CHECK(served == 7 && seen.size() == 6 && pack.read_packages() == served);
    const auto* earliest = pack.find(jage::core::sha256(loose_bytes(1, 150000)));
    JAGE_CHECK(earliest && pack.block(*earliest).parts.front().hash == earliest->hash);
    std::printf("    largest start %llu reads before, %llu after, %llu useful bytes, %llu extra\n",
                static_cast<unsigned long long>(a.blocks.before), static_cast<unsigned long long>(a.blocks.after),
                static_cast<unsigned long long>(a.blocks.needed), static_cast<unsigned long long>(a.blocks.extra));
    b::ChunkIndex index;
    const auto file = p::join(dir, "release.json");
    JAGE_CHECK(b::index_build(first, 0, index, error) && p::write_text(file, j::write(b::index_json(index))));
    auto invalid = b::index_json(index);
    if (!invalid.find("content")->as_array().empty()) {
        auto& row = invalid.find("content")->as_array().front();
        row.set("offset", j::Value(b::kGiB));
        b::ChunkIndex refused;
        JAGE_CHECK(!b::index_from_json(invalid, refused, error) && error.contains("block range"));
        error.clear();
    }
    put("aa", 99);
    for (const char* name : {"main", "room1", "room2", "room3", "room4"})
        name_assets(p::join(root, std::string("scenes/") + name), "added", {"shared/aa.bytes"});
    b::BuildOptions options;
    options.project = root;
    options.out = p::join(dir, "next");
    options.runtime = runtime;
    options.platform = b::host_platform();
    options.base = file;
    b::BuildResult result;
    JAGE_CHECK(listed_build(options, result, error));
    b::Pack next;
    JAGE_CHECK(next.open(path(options.out), error) && next.entries().size() == 8);
    const auto* added = next.find(jage::core::sha256(loose_bytes(99, 150000)));
    JAGE_CHECK(added && !seen.contains(added->block) && next.block(*added).parts.size() == 1);
    for (const auto& e : pack.entries()) {
        const auto* kept = next.find(e.hash);
        JAGE_CHECK(kept && kept->block == e.block && kept->offset == e.offset && std::ranges::equal(pack.stored(e), next.stored(*kept)));
        JAGE_CHECK(added && added->offset >= e.offset + e.stored);
    }
    const auto delta = estimate(first, options.out);
    const auto change = std::ranges::find_if(delta.files, [](const auto& f) { return f.path.ends_with("packs/shared.jagepack"); });
    JAGE_CHECK(change != delta.files.end() && change->download > 0 && change->download <= delta.chunk + next.table_bytes());
    if (change != delta.files.end()) std::printf("    shared pack download %llu bytes, patch %llu bytes\n",
        static_cast<unsigned long long>(change->download), static_cast<unsigned long long>(delta.download));
}

JAGE_TEST(packs, recorded_loads_only_fill_gaps_in_the_project_lists) {
    const jage::test::TempDir tmp("build-recorded-paths", false);
    const auto root = make_start_project(p::join(tmp.path(), "project"));
    const auto file = p::join(root, "loads.json");
    const std::vector<std::string> paths{"art/f_nobody.bytes", "art/a_start.bytes", "art/e_deep.bytes", "art/c_prefab.bytes", "art/f_nobody.bytes"};
    std::string error, text;
    b::testing::list_sources(root);
    JAGE_CHECK(b::write_recorded_loads(root, paths, file, error) && p::read_text(file, text));
    JAGE_CHECK(j::write(parse(text)) == j::write(parse(R"(["assets/art/f_nobody.bytes"])")));
    jage::scene::Project project;
    JAGE_CHECK(project.open(root, error));
    for (auto& entry : project.documents()) if (entry.name == "arena") {
        entry.ship = false;
        entry.ship_development = true;
    }
    name_assets(p::join(root, "scenes/arena"), "preview", {"art/f_nobody.bytes"});
    JAGE_CHECK(project.save(error));
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings;
    const auto ships = [&] {
        return std::ranges::any_of(items, [](const auto& item) { return item.key == "asset:art/f_nobody.bytes"; });
    };
    JAGE_CHECK(b::write_recorded_loads(root, paths, file, error) && p::read_text(file, text));
    JAGE_CHECK(j::write(parse(text)) == j::write(parse(R"(["assets/art/f_nobody.bytes"])")));
    JAGE_CHECK(listed_collect(root, items, warnings, error) && !ships());
    project.settings().set("build", parse(R"({"recorded_loads":"loads.json"})"));
    JAGE_CHECK(std::ranges::none_of(project.unknown_keys(), [](const auto& key) { return key.contains("recorded_loads"); }));
    JAGE_CHECK(project.save(error));
    items.clear();
    JAGE_CHECK(listed_collect(root, items, warnings, error) && ships());
    JAGE_CHECK(p::write_text(file, R"(["../outside"])") && !listed_collect(root, items, warnings, error) && error.contains("recorded_loads"));
}

bool lists_the_boot_scene(const Listing& l) {
    bool ok = true;
    for (const char* path : {"project.json", "scenes/main/scene.json", "prefabs/lamp/scene.json", "assets/art/a_start.bytes", "assets/art/c_prefab.bytes", "assets/art/list.json", "assets/art/e_deep.bytes"})
        if (!l.whole(path)) { std::printf("    not listed: %s\n", path); ok = false; }
    for (const char* path : {"assets/art/b_arena.bytes", "assets/art/d_arena.bytes", "assets/art/f_nobody.bytes"})
        if (!l.untouched(path)) { std::printf("    listed: %s\n", path); ok = false; }
    return ok;
}

// The list names the packages of the boot scene and nothing of another scene, a build over an older one lists its own packs, and every machine writes the same list.
JAGE_TEST(packs, the_start_reads_listed_are_those_of_the_boot_scene) {
    const jage::test::TempDir dir_tmp("build-start-reads", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_start_project(p::join(dir, "project")), out = p::join(dir, "out");
    (void)build(project, runtime, out);
    const Listing first = listing_of(out);
    std::uint64_t bytes = 0;
    for (const b::StartRead& r : first.reads) bytes += r.size;
    std::printf("    %zu ranges, %llu bytes, %zu packs\n", first.reads.size(), static_cast<unsigned long long>(bytes), first.pack_names.size());
    JAGE_CHECK(lists_the_boot_scene(first));
    // the next release: the first asset of the pack grew, so every package behind it moved
    JAGE_CHECK(p::write_file(p::join(project, "assets/art/a_start.bytes"), loose_bytes(99, 300'000)));
    const b::BuildResult next = build(project, runtime, out);
    const Listing second = listing_of(out);
    JAGE_CHECK(std::ranges::any_of(next.packs, [](const b::PackReport& r) { return r.reused; }) && second.reads != first.reads && lists_the_boot_scene(second));
    const std::string copy = p::join(dir, "elsewhere/project");
    copy_checkout(project, copy);
    (void)build(copy, runtime, p::join(dir, "clean"));
    JAGE_CHECK(listing_of(p::join(dir, "clean")).reads == second.reads);
    // a server ships the picture its boot scene names and never opens it
    jage::assets::Image face;
    face.width = 256; face.height = 256; face.format = jage::assets::PixelFormat::RGBA8; face.srgb = true;
    face.pixels = loose_bytes(7, 256 * 256 * 4);
    JAGE_CHECK(p::write_file(p::join(project, "assets/art/g_face.png"), jage::assets::encode_png(face)));
    name_assets(p::join(project, "scenes/main"), "shows", {"art/g_face.png"});
    (void)build(project, runtime, p::join(dir, "server"), {}, true);
    const Listing server = listing_of(p::join(dir, "server"));
    JAGE_CHECK(lists_the_boot_scene(server) && server.untouched("assets/art/g_face.png"));
}

// The thread asks for the listed ranges in pieces and for nothing else, a pack that is not there costs only its own, and an end before the start asks for nothing.
JAGE_TEST(mount, a_start_asks_for_its_listed_ranges_and_skips_a_pack_that_is_not_there) {
    const jage::test::TempDir dir_tmp("build-read-ahead", false);
    const std::string& dir = dir_tmp.path();
    const std::string project = make_start_project(p::join(dir, "project")), out = p::join(dir, "out");
    JAGE_CHECK(p::write_file(p::join(project, "assets/art/a_start.bytes"), loose_bytes(7, static_cast<std::size_t>(2 * b::kReadAheadPiece + 5))));
    JAGE_CHECK(p::write_file(p::join(project, "assets/ui/menu.bytes"), loose_bytes(8, 200'000)));
    name_assets(p::join(project, "scenes/main"), "menu", {"ui/menu.bytes"});
    (void)build(project, make_runtime(p::join(dir, "runtime")), out);
    const Listing l = listing_of(out);
    std::uint64_t listed = 0;
    for (const b::StartRead& r : l.reads) listed += r.size;
    std::mutex mutex;
    std::vector<b::StartRead> asked;
    const auto observe = [&](const b::StartRead& r) { const std::lock_guard lock(mutex); asked.push_back(r); };
    b::detail::set_read_ahead_hook(observe);
    const auto joined = [&] {
        const std::lock_guard lock(mutex);
        std::vector<b::StartRead> out_;
        for (const b::StartRead& r : asked) {
            if (!out_.empty() && out_.back().pack == r.pack && out_.back().offset + out_.back().size == r.offset) out_.back().size += r.size;
            else out_.push_back(r);
        }
        return out_;
    };
    const auto until_done = [](const b::Content& c) {
        const std::int64_t t0 = p::monotonic_ns();
        while (!c.read_ahead_counters().done && p::monotonic_ns() - t0 < 30'000'000'000LL) p::sleep_ns(1'000'000);
        return c.read_ahead_counters().done;
    };
    std::string error;
    {
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(layout(out), key_of(out), p::join(dir, "state"), setup, error));
        JAGE_CHECK(std::ranges::equal(c.start_reads(), l.reads));
        c.read_ahead();
        JAGE_CHECK(until_done(c));
        const b::ReadAheadCounters k = c.read_ahead_counters();
        std::printf("    %llu ranges in %zu pieces, %llu of %llu bytes\n", static_cast<unsigned long long>(k.ranges), asked.size(), static_cast<unsigned long long>(k.read_bytes), static_cast<unsigned long long>(k.listed_bytes));
        JAGE_CHECK(joined() == l.reads && asked.size() > l.reads.size() && std::ranges::all_of(asked, [](const b::StartRead& r) { return r.size <= b::kReadAheadPiece; }));
        JAGE_CHECK(k.ranges == l.reads.size() && k.listed_bytes == listed && k.read_bytes == listed && k.skipped == 0);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(c.finish_game(setup, error) && c.read("assets/art/c_prefab.bytes", bytes, error) && bytes == loose_bytes(3, 200'000));
    }
    {
        asked.clear();
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(layout(out), key_of(out), p::join(dir, "state"), setup, error));
        c.end_read_ahead();
        c.read_ahead();
        JAGE_CHECK(until_done(c) && asked.empty() && c.read_ahead_counters().read_bytes == 0);
    }
    const auto art = static_cast<std::uint64_t>(std::ranges::find(l.pack_names, "art") - l.pack_names.begin());
    std::vector<b::StartRead> expected;
    std::uint64_t room = 0;
    for (const b::StartRead& r : l.reads) {
        if (r.pack == art) continue;
        expected.push_back(r);
        room += r.size;
    }
    JAGE_CHECK(room < listed && !expected.empty() && expected.back().pack > art);
    b::detail::set_read_ahead_hook(observe, room);
    const std::string file = p::join(layout(out), "packs/art.jagepack");
    for (const bool missing : {true, false}) {
        JAGE_CHECK(missing ? p::remove_file(file) : p::write_text(file, "short"));
        asked.clear();
        b::Content c;
        b::GameSetup setup;
        JAGE_CHECK(c.begin_game(layout(out), key_of(out), p::join(dir, "state"), setup, error));
        c.read_ahead();
        JAGE_CHECK(until_done(c));
        const auto read = c.read_ahead_counters().read_bytes;
        std::printf("    %s pack: %llu of %llu available bytes read ahead\n", missing ? "missing" : "short", static_cast<unsigned long long>(read), static_cast<unsigned long long>(room));
        JAGE_CHECK(read == room && joined() == expected);
    }
    b::detail::set_read_ahead_hook(nullptr);
}

// An entry outside its pack, over another, out of order or past a limit is left out, the others stay, and a start with such a list opens as every other.
JAGE_TEST(trust, a_bad_entry_of_the_start_reads_is_skipped_and_the_rest_stays) {
    const auto read = [](std::string_view text, std::vector<std::uint64_t> sizes, std::size_t& skipped) {
        const j::Value v = parse(text);
        return b::detail::read_start_reads(&v, sizes, skipped);
    };
    std::size_t skipped = 0;
    const std::vector<b::StartRead> kept = read(R"([[0,0,100],[0,50,100],[0,200,100],[2,0,1],[0,150,10],[0,900,101],[0,900,100],[1,"x",1],[1,-5,3],7,[1,500,1],[1,0,0],[1,4.5,1],[1,0,9223372036854775807],[1,0],[1,400,100]])", {1000, 500}, skipped);
    JAGE_CHECK(kept == (std::vector<b::StartRead>{{0, 0, 100}, {0, 200, 100}, {0, 900, 100}, {1, 400, 100}}) && skipped == 12);
    JAGE_CHECK(read("{}", {1000}, skipped).empty() && skipped == 1);
    JAGE_CHECK(b::detail::read_start_reads(nullptr, {}, skipped).empty() && skipped == 0);
    const std::string gib = std::to_string(b::kReadAheadBytes);
    JAGE_CHECK(read("[[0,0," + gib + "],[0," + gib + ",1]]", {4 * b::kReadAheadBytes}, skipped).size() == 1 && skipped == 1);
    std::vector<b::StartRead> many;
    std::string text;
    for (std::uint64_t i = 0; i < 3000; ++i) {
        many.push_back({0, (2999 - i) * 300'000, 1000});
        text += (text.empty() ? "[[0," : ",[0,") + std::to_string(i * 2) + ",1]";
    }
    JAGE_CHECK(read(text + "]", {6000}, skipped).size() == b::kStartReadsMax && skipped == 3000 - b::kStartReadsMax);
    // the build's side: any order, near ranges joined, a list too long joined over wider gaps, and what it writes reads back whole
    const std::uint64_t gap = b::detail::kStartReadGap;
    JAGE_CHECK(b::detail::join_start_reads({{1, 0, 5}, {0, 10 + gap, 5}, {0, 0, 10}, {0, 4, 2}, {0, 16 + 2 * gap, 1}}) == (std::vector<b::StartRead>{{0, 0, 15 + gap}, {0, 16 + 2 * gap, 1}, {1, 0, 5}}));
    const std::vector<b::StartRead> joined = b::detail::join_start_reads(many);
    const std::uint64_t end = 2999 * 300'000 + 1000;
    const j::Value written = b::detail::start_reads_json(joined);
    const std::vector<std::uint64_t> size{end};
    JAGE_CHECK(!joined.empty() && joined.size() <= b::kStartReadsMax && joined.front().offset == 0 && joined.back().offset + joined.back().size == end && b::detail::read_start_reads(&written, size, skipped) == joined && skipped == 0);

    const jage::test::TempDir dir_tmp("build-bad-start-reads", false);
    const std::string& dir = dir_tmp.path();
    const std::string out = p::join(dir, "out");
    (void)build(make_project(p::join(dir, "project")), make_runtime(p::join(dir, "runtime")), out);
    std::string manifest, error;
    j::Value m;
    j::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), manifest) && j::parse(manifest, m, perr));
    m.set("start_reads", parse("[[0,0,10],[0,5,10],[99,0,1]]"));
    manifest = j::write(m) + "\n";
    JAGE_CHECK(p::write_text(p::join(layout(out), "manifest.json"), manifest) &&
               p::write_text(p::join(layout(out), "manifest.sig"), b::SigningKey::development().sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(manifest.data()), manifest.size())) + "\n"));
    b::Content c;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(c.open(out, key_of(out), error) && c.start_reads().size() == 1 && c.read_ahead_counters().skipped == 2 && c.read("project.json", bytes, error));
}

// A mobile client's two atlas pages inflated ahead read as a plain read does, in the thread's order or against it; the stripped
// members' by-path blobs stay in the pack until their own read, so a run that binds the pages and nothing else drops none.
JAGE_TEST(mount, a_pack_inflates_its_sprite_pages_ahead_and_never_a_by_path_blob) {
    namespace a = jage::assets;
    const jage::test::TempDir dir_tmp("build-inflate-ahead", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"family\": \"mobile\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    const std::string project = make_sprite_project(p::join(dir, "project"));
    // a second atlas holds the icon, so the pack carries two pages and two by-path blobs
    JAGE_CHECK(p::write_text(p::join(project, "assets/sheet/frames.spriteatlas.json"), R"({"include": ["sheet"], "compression": "normal", "filter_mode": "point"})"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/loose/icons.spriteatlas.json"), R"({"include": ["loose"], "compression": "normal", "filter_mode": "point"})"));
    std::string manifest_text;
    JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), manifest_text));
    for (const std::string_view marker : {std::string_view(R"("sprite_mode": "multiple", )"), std::string_view(R"("sprite_mode": "single", )")}) {
        const std::size_t pos = manifest_text.find(marker);
        JAGE_CHECK(pos != std::string::npos);
        if (pos != std::string::npos) manifest_text.insert(pos + marker.size(), R"("compression": "normal", )");
    }
    const std::string last = R"(, "settings": {}}]})";
    const std::size_t at = manifest_text.rfind(last);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) manifest_text.insert(at + last.size() - 2, R"(, {"id": "00000000000000d4", "path": "loose/icons.spriteatlas.json", "licence": "proprietary", "settings": {}})");
    JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), manifest_text));
    const std::string out = p::join(dir, "out");
    const b::BuildResult r = build(project, runtime, out);
    JAGE_CHECK(r.texture_packs.size() == 2);
    const a::TexturePacks formats;
    const std::string pack = a::texture_format_pack(formats.formats.front());
    const std::string sprite_table = a::sprite_format_table_path(formats, formats.formats.front()), texture_table = a::texture_format_table_path(formats, formats.formats.front());
    std::string text, error;
    jage::core::json::Value m;
    jage::core::json::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text) && jage::core::json::parse(text, m, perr));
    const jage::core::json::Value* packs = m.find("packs");
    const jage::core::json::Value* content = m.find("content");
    if (packs == nullptr || content == nullptr) { JAGE_CHECK(false); return; }
    std::int64_t pack_index = -1;
    for (std::size_t i = 0; i < packs->as_array().size(); ++i)
        if (packs->as_array()[i].find("name")->as_string() == pack) pack_index = static_cast<std::int64_t>(i);
    b::Pack pk;
    JAGE_CHECK(pack_index >= 0 && pk.open(p::join(layout(out), packs->as_array()[static_cast<std::size_t>(pack_index)].find("file")->as_string()), error));
    // the pages and the by-path blobs: their pack offset, whether the pack deflates them, and what a read without the ahead hands over
    struct Package { std::uint64_t offset = 0; bool deflated = false; std::string path, hash; std::vector<std::uint8_t> plain; };
    std::vector<Package> pages, members;
    std::size_t deflated_in_pack = 0;
    for (const b::PackEntry& e : pk.entries()) deflated_in_pack += e.compression == b::Compression::Deflate ? 1 : 0;
    {
        b::Content plain;
        JAGE_CHECK(plain.open(out, key_of(out), error));
        const auto blob = [&](const jage::core::Sha256& key) {
            Package d;
            d.path = "cache/derived/" + key.hex().substr(0, 2) + "/" + key.hex();
            for (const jage::core::json::Value& ce : content->as_array()) {
                if (ce.find("path")->as_string() != d.path || ce.find("pack")->as_int() != pack_index) continue;
                for (const b::PackEntry& e : pk.entries())
                    if (e.hash.hex() == ce.find("hash")->as_string()) { d.offset = e.offset; d.deflated = e.compression == b::Compression::Deflate; d.hash = e.hash.hex(); }
            }
            JAGE_CHECK(plain.read(d.path, d.plain, error) && !d.plain.empty());
            return d;
        };
        std::vector<std::uint8_t> bytes;
        a::SpriteBuildTable st;
        a::TextureTable tt;
        JAGE_CHECK(plain.read(sprite_table, bytes, error) && a::parse_sprite_build_table(std::string(bytes.begin(), bytes.end()), st, error));
        JAGE_CHECK(plain.read(texture_table, bytes, error) && a::parse_texture_table(std::string(bytes.begin(), bytes.end()), tt, error));
        for (const a::SpriteBuildAtlas& at_ : st.atlases) pages.push_back(blob(at_.key));
        for (const auto& [path, t] : tt.textures)
            if (!t.source && t.has_by_path) members.push_back(blob(t.by_path));
    }
    std::sort(pages.begin(), pages.end(), [](const Package& x, const Package& y) { return x.offset < y.offset; });
    const auto all_deflated = [](const std::vector<Package>& v) { return std::ranges::all_of(v, [](const Package& d) { return d.deflated && !d.hash.empty(); }); };
    std::printf("    %s: %zu deflated packages, %zu atlas pages, %zu by-path blobs of stripped members\n", pack.c_str(), deflated_in_pack, pages.size(), members.size());
    JAGE_CHECK(pages.size() == 2 && members.size() == 2 && all_deflated(pages) && all_deflated(members) && deflated_in_pack == 4);
    if (pages.size() != 2 || members.size() != 2) return;
    struct Gate {
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<std::string> arrived, finished;
        bool go = false;
    };
    const auto reads_back = [](b::Content& c, const Package& d) {
        std::vector<std::uint8_t> bytes;
        std::string read_error;
        return c.read(d.path, bytes, read_error) && bytes == d.plain;
    };
    const auto hold_first = [](Gate& gate) {
        b::detail::set_inflate_ahead_hook([&gate](const jage::core::Sha256& h) {
            std::unique_lock lock(gate.mutex);
            gate.arrived.push_back(h.hex());
            gate.cv.notify_all();
            if (gate.arrived.size() == 1) (void)gate.cv.wait_for(lock, std::chrono::seconds(30), [&] { return gate.go; });
            gate.finished.push_back(h.hex());
        });
    };
    const auto arrived = [](Gate& gate) {
        std::unique_lock lock(gate.mutex);
        return gate.cv.wait_for(lock, std::chrono::seconds(30), [&] { return !gate.arrived.empty(); });
    };
    const auto release = [](Gate& gate) {
        const std::lock_guard lock(gate.mutex);
        gate.go = true;
        gate.cv.notify_all();
    };
    const auto until = [](b::Content& c, const auto& done) {
        const std::int64_t t0 = p::monotonic_ns();
        while (!done(c.inflate_ahead_counters()) && p::monotonic_ns() - t0 < 30'000'000'000LL) p::sleep_ns(1'000'000);
        return done(c.inflate_ahead_counters());
    };
    const auto print = [](const char* what, bool same, const b::InflateAheadCounters& k) {
        std::printf("    %s: same %d, queued %llu, inflated %llu, taken %llu, waited %llu, dropped %llu, on read %llu\n", what, same ? 1 : 0, static_cast<unsigned long long>(k.queued),
                    static_cast<unsigned long long>(k.inflated), static_cast<unsigned long long>(k.taken), static_cast<unsigned long long>(k.waited), static_cast<unsigned long long>(k.dropped),
                    static_cast<unsigned long long>(k.on_read));
    };
    {
        // as a run binds: the first page read while the thread inflates it (the read waits), the second once it is inflated; then the
        // end, and the by-path blobs read by themselves afterwards
        Gate gate;
        hold_first(gate);
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        c.inflate_ahead(pack, sprite_table);
        JAGE_CHECK(arrived(gate));
        std::thread releaser([&gate, &c, &until, &release] {
            (void)until(c, [](const b::InflateAheadCounters& k) { return k.waited == 1; });
            release(gate);
        });
        bool same = reads_back(c, pages[0]);
        releaser.join();
        JAGE_CHECK(until(c, [](const b::InflateAheadCounters& k) { return k.inflated == 2; }));
        same = reads_back(c, pages[1]) && same;
        c.end_inflate_ahead();
        for (const Package& d : members) same = reads_back(c, d) && same;
        const b::InflateAheadCounters k = c.inflate_ahead_counters();
        print("pages bound in the thread's order", same, k);
        const std::vector<std::string> order{pages[0].hash, pages[1].hash};
        JAGE_CHECK(same && gate.finished == order);
        JAGE_CHECK(k.queued == 2 && k.inflated == 2 && k.taken == 2 && k.waited == 1 && k.dropped == 0 && k.on_read == 2 && k.failed == 0);
        b::detail::set_inflate_ahead_hook(nullptr);
    }
    {
        // the second page read while the thread holds the first: that read inflates it and the thread skips it
        Gate gate;
        hold_first(gate);
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        c.inflate_ahead(pack, sprite_table);
        JAGE_CHECK(arrived(gate));
        bool same = reads_back(c, pages[1]);
        release(gate);
        JAGE_CHECK(until(c, [](const b::InflateAheadCounters& k) { return k.inflated == 1; }));
        same = reads_back(c, pages[0]) && same;
        c.end_inflate_ahead();
        const b::InflateAheadCounters k = c.inflate_ahead_counters();
        print("the thread's last page read first", same, k);
        JAGE_CHECK(same && gate.finished == std::vector<std::string>{pages[0].hash});
        JAGE_CHECK(k.queued == 2 && k.inflated == 1 && k.taken == 1 && k.waited == 0 && k.dropped == 0 && k.on_read == 1);
        b::detail::set_inflate_ahead_hook(nullptr);
    }
    {
        // the end frees the page no read took: its later read inflates by itself
        b::Content c;
        JAGE_CHECK(c.open(out, key_of(out), error));
        c.inflate_ahead(pack, sprite_table);
        JAGE_CHECK(until(c, [](const b::InflateAheadCounters& k) { return k.inflated == 2; }));
        bool same = reads_back(c, pages[0]);
        c.end_inflate_ahead();
        same = reads_back(c, pages[1]) && same;
        const b::InflateAheadCounters k = c.inflate_ahead_counters();
        print("ended with a page untaken", same, k);
        JAGE_CHECK(same && k.taken == 1 && k.dropped == 1 && k.on_read == 1);
    }
}

namespace {

// The project of make_project under `packs_json`, built for the desktop or as a mobile client with keys for art, story and ui.
bool build_owned_packs(const std::string& dir, const std::string& project, bool mobile, const std::string& packs_json, std::string& out, std::string& error, b::BuildResult* result = nullptr, bool server = false) {
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    if (mobile) JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"family\": \"mobile\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), packs_json));
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.out = out = p::join(dir, "out");
    o.runtime = runtime;
    o.server = server;
    for (const char* name : {"art", "story", "ui"}) {
        b::PackKey key{};
        key.fill(static_cast<std::uint8_t>(name[0]));
        o.pack_keys[name] = key;
    }
    b::BuildResult r;
    const bool ok = listed_build(o, r, error);
    if (result != nullptr) *result = std::move(r);
    return ok;
}

// The pack the manifest of a build puts `path` in: "(none)" when no pack holds it.
ShippedBlob shipped(const std::string& out, std::string what, const std::string& path) {
    ShippedBlob blob{std::move(what), path, "(none)", false};
    std::string text;
    j::Value m;
    j::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text) && j::parse(text, m, perr));
    const j::Value* packs = m.find("packs");
    const j::Value* content = m.find("content");
    if (packs == nullptr || content == nullptr) return blob;
    for (const j::Value& ce : content->as_array()) {
        if (ce.find("path")->as_string() != path) continue;
        const j::Value& pk = packs->as_array()[static_cast<std::size_t>(ce.find("pack")->as_int())];
        blob.pack = pk.find("name")->as_string();
        blob.encrypted = pk.find("encrypted")->as_bool();
    }
    std::printf("      %s %s in pack %s, encrypted %d\n", blob.what.c_str(), blob.path.c_str(), blob.pack.c_str(), blob.encrypted ? 1 : 0);
    return blob;
}

std::string derived_path(const jage::core::Sha256& key) { return "cache/derived/" + key.hex().substr(0, 2) + "/" + key.hex(); }

// The texture table of a build's project (`format` empty: the desktop's).
jage::assets::TextureTable texture_table_of(const std::string& project, std::string_view format = {}) {
    jage::assets::TextureTable t;
    std::string text, error;
    const std::string rel = format.empty() ? std::string(jage::assets::kTextureTablePath) : jage::assets::texture_format_table_path(jage::assets::TexturePacks{}, format);
    JAGE_CHECK(p::read_text(p::join(project, rel), text) && jage::assets::parse_texture_table(text, t, error));
    return t;
}

constexpr const char* kPacksHead = R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]}, )";

// Where the volume compares names with ASCII case folded, a reference in another case reads the file.
#if defined(_WIN32) || defined(__APPLE__)
constexpr bool kFoldsCase = true;
#else
constexpr bool kFoldsCase = false;
#endif

std::string lower_path(std::string path) {
    path = p::normalize(path);
    for (char& ch : path) ch = ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
    return path;
}

// The external-image glTF fixture with its image at `uri` and no metallic-roughness map.
void write_gltf(const std::string& project, const std::string& rel, const std::string& uri) {
    std::string gltf;
    JAGE_CHECK(p::read_text(p::join(project, "assets/art/ext_materials.gltf"), gltf));
    for (std::size_t at = gltf.find("\"metallicRoughnessTexture\""); at != std::string::npos; at = gltf.find("\"metallicRoughnessTexture\"")) gltf.replace(at, 26, "\"unreadTexture\"");
    const std::size_t at = gltf.find("\"crate_albedo.png\"");
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) gltf.replace(at + 1, 16, uri);
    JAGE_CHECK(p::write_text(p::join(project, "assets/" + rel), gltf));
}

// A project whose folder secret is the encrypted pack story, with images a clear consumer names in other spellings.
std::string secret_project(const std::string& root) {
    const std::string project = make_project(root);
    JAGE_CHECK(p::create_directories(p::join(project, "assets/secret")));
    std::uint32_t seed = 51;
    for (const char* f : {"tex.png", "tex3.png", "tex4.png", "leaf@2x.png", ".hidden.png"}) JAGE_CHECK(p::write_file(p::join(project, std::string("assets/secret/") + f), noise_png(seed++, 32)));
    return project;
}
constexpr const char* kSecretPacks = R"({"format": "jage-packs", "version": 1, "packs": [{"name": "base", "include": [{"type": ["project", "scene", "prefab"]}]}, {"name": "art", "include": [{"folder": "art"}, {"folder": "ui"}]}, {"name": "story", "include": [{"folder": "secret"}], "encrypted": true}]})";

}  // namespace

// A clear material or model naming an encrypted image in another spelling gets its blob sealed in the image's pack, never in the clear;
// a file that reads but is no item of the build fails the build and the check naming the file and its consumer.
JAGE_TEST(packs, a_reference_in_another_spelling_ships_sealed_with_its_file_or_fails_naming_it) {
    {
        const jage::test::TempDir dir_tmp("build-spelling-sealed", false);
        const std::string project = secret_project(p::join(dir_tmp.path(), "project"));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/dot.material.json"), R"({"format": "jage-material", "version": 1, "shader": "Lit", "textures": {"_BaseMap": "art/../secret/tex4.png"}})"));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/wrong.material.json"), R"({"format": "jage-material", "version": 1, "shader": "Lit", "textures": {"_BaseMap": "Secret/Tex.png"}})"));
        write_gltf(project, "art/wrong.gltf", "../secret/TEX3.png");
        std::string out, error;
        const bool built = build_owned_packs(dir_tmp.path(), project, false, kSecretPacks, out, error);
        std::printf("    built %d %s\n", built ? 1 : 0, error.c_str());
        JAGE_CHECK(built || (!kFoldsCase && error.find("wrong.gltf") != std::string::npos));
        if (built) {
            const jage::assets::TextureTable t = texture_table_of(project);
            std::size_t sealed = 0;
            for (const auto& [path, entry] : t.textures) {
                if (!lower_path(path).starts_with("secret/")) continue;
                for (const jage::core::Sha256& key : entry.keys) {
                    const ShippedBlob blob = shipped(out, path, derived_path(key));
                    JAGE_CHECK(blob.pack == "story" && blob.encrypted);
                    ++sealed;
                }
            }
            std::size_t maps = 0;
            if (const auto model = t.model_textures.find("art/wrong.gltf"); model != t.model_textures.end())
                for (const auto& [slot, key] : model->second) {
                    const ShippedBlob blob = shipped(out, slot, derived_path(key));
                    JAGE_CHECK(blob.pack == "story" && blob.encrypted);
                    ++maps;
                }
            std::printf("    %zu texture blobs and %zu model maps of story's images, all sealed in story\n", sealed, maps);
            JAGE_CHECK(sealed >= (kFoldsCase ? 2u : 1u) && (!kFoldsCase || maps >= 2));
        }
    }
    {
        // a dot file is no record: the material's texture reads a file that is no item
        const jage::test::TempDir dir_tmp("build-spelling-unmatched", false);
        const std::string project = secret_project(p::join(dir_tmp.path(), "project"));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/hidden.material.json"), R"({"format": "jage-material", "version": 1, "shader": "Lit", "textures": {"_BaseMap": "secret/.hidden.png"}})"));
        std::string out, error;
        const bool built = build_owned_packs(dir_tmp.path(), project, false, kSecretPacks, out, error);
        std::printf("    unmatched: built %d, error '%s'\n", built ? 1 : 0, error.c_str());
        JAGE_CHECK(!built && error.find("art/hidden.material.json") != std::string::npos && error.find("reads assets/secret/.hidden.png, which matches no item of the build") != std::string::npos);
        JAGE_CHECK(validate_packs(project) == 1);
    }
    // an impostor carries the pixels of what its material names, in any spelling and with an @ in an image's name
    for (const std::string& reference : {std::string("art/../secret/tex4.png"), std::string("art/leaf.gltf#color:../secret/leaf@2x.png")}) {
        const jage::test::TempDir dir_tmp("build-spelling-impostor", false);
        const std::string project = secret_project(p::join(dir_tmp.path(), "project"));
        write_gltf(project, "art/leaf.gltf", "../secret/leaf@2x.png");
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(p::join(project, "scenes/main"), issues));
        for (const jage::scene::LocalId id : doc.all())
            if (jage::scene::Entity* e = doc.find(id); e != nullptr && e->name == "Crate") e->components["Impostor"] = parse(R"({"layout": "Hemisphere", "frames": 4, "frame_size": 32})");
        JAGE_CHECK(doc.save(p::join(project, "scenes/main"), issues));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/crate.material.json"), R"({"format": "jage-material", "version": 1, "shader": "Lit", "textures": {"_BaseMap": ")" + reference + R"("}})"));
        std::string out, error;
        b::BuildResult r;
        const bool built = build_owned_packs(dir_tmp.path(), project, false, kSecretPacks, out, error, &r);
        const std::string image = reference.find('#') != std::string::npos ? "assets/secret/leaf@2x.png" : "assets/secret/tex4.png";
        std::printf("    impostor of %s: built %d, %zu impostors, error '%s'\n", reference.c_str(), built ? 1 : 0, r.impostors.size(), error.c_str());
        JAGE_CHECK(!built && error.find("impostor main/Crate ships with assets/art/scene.fbx in pack art, which is clear, but carries " + image + " of the encrypted pack story") != std::string::npos);
        JAGE_CHECK(validate_packs(project) == 1);
    }
}

// A TerrainLit array slice holds its layer texture's pixels, so it ships in that texture's pack, sealed when the pack is encrypted,
// whatever pack the terrain material sits in; a solid slice stays with its material.
JAGE_TEST(packs, a_terrain_slice_ships_in_the_pack_of_its_layer_texture) {
    const jage::test::TempDir dir_tmp("build-terrain-owner", false);
    const std::string project = make_project(p::join(dir_tmp.path(), "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/layers")));
    JAGE_CHECK(p::write_file(p::join(project, "assets/layers/splat_0.png"), noise_png(10, 32)) && p::write_file(p::join(project, "assets/layers/norm_0.png"), noise_png(20, 32)));
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/ground.material.json"),
                             R"({"format": "jage-material", "version": 1, "shader": "TerrainLit", "properties": {"layers": [{}]}, "textures": {"_Splat0": "layers/splat_0.png", "_Normal0": "layers/norm_0.png"}})"));
    const std::string packs_json = std::string(kPacksHead) + R"({"name": "art", "include": [{"folder": "art"}, {"folder": "ui"}]}, {"name": "story", "include": [{"folder": "layers"}], "encrypted": true}]})";
    std::string out, error;
    const bool built = build_owned_packs(dir_tmp.path(), project, false, packs_json, out, error);
    std::printf("    built %d %s\n", built ? 1 : 0, error.c_str());
    JAGE_CHECK(built);
    if (!built) return;
    const jage::assets::TextureTable t = texture_table_of(project);
    const auto arrays = t.terrain_arrays.find("art/ground.material.json");
    JAGE_CHECK(arrays != t.terrain_arrays.end());
    if (arrays == t.terrain_arrays.end()) return;
    std::size_t sealed = 0, solid = 0;
    for (const auto& [kind, entry] : arrays->second)
        for (const jage::core::Sha256& key : entry.keys) {
            const ShippedBlob blob = shipped(out, kind + " slice", derived_path(key));
            if (kind == "splat" || kind == "normal") { JAGE_CHECK(blob.pack == "story" && blob.encrypted); ++sealed; }
            else { JAGE_CHECK(blob.pack == "art" && !blob.encrypted); ++solid; }
        }
    JAGE_CHECK(sealed == 2 && solid >= 1);
    // a layer texture that is no item of the build (a dot file the index leaves out): the build fails naming the slice and the file
    JAGE_CHECK(p::write_file(p::join(project, "assets/layers/.splat_1.png"), noise_png(11, 32)));
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/ground.material.json"),
                             R"({"format": "jage-material", "version": 1, "shader": "TerrainLit", "properties": {"layers": [{}]}, "textures": {"_Splat0": "layers/.splat_1.png", "_Normal0": "layers/norm_0.png"}})"));
    const bool unmatched = build_owned_packs(dir_tmp.path(), project, false, packs_json, out, error);
    std::printf("    unmatched layer: built %d, error '%s'\n", unmatched ? 1 : 0, error.c_str());
    JAGE_CHECK(!unmatched && error.find("slice 0 of terrain material assets/art/ground.material.json (texture layers/.splat_1.png) reads assets/layers/.splat_1.png, which matches no item") != std::string::npos);
}

// A model's map of an external image carries that image's pixels and follows the image's pack (the desktop's pack, a mobile client's
// <pack>.textures-<format>); a metallic-roughness map also carries the model's factors, so a model and image of other pack rules fail.
JAGE_TEST(packs, a_model_map_of_an_external_image_follows_the_image_and_a_metallic_roughness_map_refuses_a_mix) {
    for (const bool mobile : {false, true}) {
        const jage::test::TempDir dir_tmp(std::string("build-model-map-owner-") + (mobile ? "mobile" : "desktop"), false);
        const std::string project = make_project(p::join(dir_tmp.path(), "project"));
        std::string gltf;
        JAGE_CHECK(p::read_text(p::join(project, "assets/art/ext_materials.gltf"), gltf));
        for (std::size_t at = gltf.find("\"metallicRoughnessTexture\""); at != std::string::npos; at = gltf.find("\"metallicRoughnessTexture\"")) gltf.replace(at, 26, "\"unreadTexture\"");
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/ext_colour.gltf"), gltf));
        const std::string packs_json = std::string(kPacksHead) +
                                       R"({"name": "art", "include": [{"folder": "art"}, {"folder": "ui"}], "exclude": [{"list": ["art/crate_albedo.png", "art/ext_materials.gltf"]}]}, {"name": "story", "include": [{"list": ["art/crate_albedo.png", "art/ext_materials.gltf"]}], "encrypted": true}]})";
        std::string out, error;
        const bool built = build_owned_packs(dir_tmp.path(), project, mobile, packs_json, out, error);
        std::printf("    %s: built %d %s\n", mobile ? "mobile" : "desktop", built ? 1 : 0, error.c_str());
        JAGE_CHECK(built);
        if (!built) continue;
        std::size_t maps = 0;
        for (const std::string& format : mobile ? std::vector<std::string>{"astc", "etc2"} : std::vector<std::string>{""}) {
            const jage::assets::TextureTable t = texture_table_of(project, format);
            const auto model = t.model_textures.find("art/ext_colour.gltf");
            JAGE_CHECK(model != t.model_textures.end());
            if (model == t.model_textures.end()) continue;
            for (const auto& [slot, key] : model->second) {
                const ShippedBlob blob = shipped(out, slot, derived_path(key));
                JAGE_CHECK(blob.encrypted && blob.pack == (mobile ? "story.textures-" + format : std::string("story")));
                ++maps;
            }
        }
        JAGE_CHECK(maps >= (mobile ? 4u : 2u));
        // the image in story, the model with its metallic-roughness factors in the clear art: refused by the build and the check
        const jage::test::TempDir mix_tmp(std::string("build-model-map-mix-") + (mobile ? "mobile" : "desktop"), false);
        const std::string mixed = make_project(p::join(mix_tmp.path(), "project"));
        const std::string mix_json = std::string(kPacksHead) +
                                     R"({"name": "art", "include": [{"folder": "art"}, {"folder": "ui"}], "exclude": [{"list": ["art/crate_albedo.png"]}]}, {"name": "story", "include": [{"list": ["art/crate_albedo.png"]}], "encrypted": true}]})";
        const bool mix_built = build_owned_packs(mix_tmp.path(), mixed, mobile, mix_json, out, error);
        std::printf("    %s mix: built %d, error '%s'\n", mobile ? "mobile" : "desktop", mix_built ? 1 : 0, error.c_str());
        if (mix_built)
            for (const auto& [slot, key] : texture_table_of(mixed, mobile ? "astc" : "").model_textures["art/ext_materials.gltf"]) (void)shipped(out, slot, derived_path(key));
        JAGE_CHECK(!mix_built);
        JAGE_CHECK(error.find("the metallic-roughness map of assets/art/ext_materials.gltf ships with assets/art/crate_albedo.png in the encrypted pack story, but carries assets/art/ext_materials.gltf of pack art, which is clear") !=
                   std::string::npos);
        if (!mobile) JAGE_CHECK(validate_packs(mixed) == 1);
    }
    // a server build ships the repacked PNG maps: the occlusion map of the encrypted image is sealed in story, those of the clear one stay clear
    const jage::test::TempDir server_tmp("build-model-map-owner-server", false);
    const std::string project = make_project(p::join(server_tmp.path(), "project"));
    write_gltf(project, "art/ext_colour.gltf", "occluded.png");
    JAGE_CHECK(p::write_file(p::join(project, "assets/art/occluded.png"), noise_png(61, 32)));
    const std::string packs_json = std::string(kPacksHead) +
                                   R"({"name": "art", "include": [{"folder": "art"}, {"folder": "ui"}], "exclude": [{"list": ["art/occluded.png"]}]}, {"name": "story", "include": [{"list": ["art/occluded.png"]}], "encrypted": true}]})";
    std::string out, error;
    const bool built = build_owned_packs(server_tmp.path(), project, false, packs_json, out, error, nullptr, true);
    std::printf("    server: built %d %s\n", built ? 1 : 0, error.c_str());
    JAGE_CHECK(built);
    if (built) {
        std::string text;
        j::Value m;
        j::ParseError perr;
        JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text) && j::parse(text, m, perr));
        b::Content content;
        JAGE_CHECK(content.open(out, key_of(out), error));
        std::size_t clear_maps = 0, sealed = 0;
        const auto is_png = [](const std::vector<std::uint8_t>& bytes) { return bytes.size() > 8 && bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G'; };
        if (const j::Value* listed = m.find("content"); listed != nullptr)
            for (const j::Value& ce : listed->as_array()) {
                const std::string path = ce.find("path")->as_string();
                if (!path.starts_with("cache/derived/")) continue;
                const ShippedBlob blob = shipped(out, "derived", path);
                if (blob.encrypted) { ++sealed; continue; }
                std::vector<std::uint8_t> bytes;
                JAGE_CHECK(content.read(path, bytes, error));
                if (is_png(bytes)) ++clear_maps;
            }
        std::printf("    %zu PNG maps clear (ext_materials.gltf's of the clear crate_albedo.png), %zu blobs sealed\n", clear_maps, sealed);
        JAGE_CHECK(clear_maps == 2 && sealed == 1);
    }
    // the server records the metallic-roughness mix as a client does
    const jage::test::TempDir server_mix_tmp("build-model-map-mix-server", false);
    const std::string mixed = make_project(p::join(server_mix_tmp.path(), "project"));
    const std::string mix_json = std::string(kPacksHead) +
                                 R"({"name": "art", "include": [{"folder": "art"}, {"folder": "ui"}], "exclude": [{"list": ["art/crate_albedo.png"]}]}, {"name": "story", "include": [{"list": ["art/crate_albedo.png"]}], "encrypted": true}]})";
    const bool mix_built = build_owned_packs(server_mix_tmp.path(), mixed, false, mix_json, out, error, nullptr, true);
    std::printf("    server mix: built %d, error '%s'\n", mix_built ? 1 : 0, error.c_str());
    JAGE_CHECK(!mix_built && error.find("the metallic-roughness map of assets/art/ext_materials.gltf ships with assets/art/crate_albedo.png in the encrypted pack story") != std::string::npos);
}

// An impostor holds rendered pixels of its mesh, materials and textures: it ships with its mesh when all of them sit in clear packs or
// in that one encrypted pack, and the build and the check refuse one whose texture sits in a pack of other rules.
JAGE_TEST(packs, an_impostor_whose_sources_sit_in_packs_of_other_rules_fails_the_build) {
    for (const int run : {0, 1, 2}) {
        const bool mixed = run == 0, mobile = run == 2;
        const jage::test::TempDir dir_tmp(std::string("build-impostor-owner-") + (mixed ? "mix" : mobile ? "mobile" : "one"), false);
        const std::string project = make_project(p::join(dir_tmp.path(), "project"));
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(p::join(project, "scenes/main"), issues));
        for (const jage::scene::LocalId id : doc.all())
            if (jage::scene::Entity* e = doc.find(id); e != nullptr && e->name == "Crate") e->components["Impostor"] = parse(R"({"layout": "Hemisphere", "frames": 4, "frame_size": 32})");
        JAGE_CHECK(doc.save(p::join(project, "scenes/main"), issues));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/crate.material.json"), R"({"format": "jage-material", "version": 1, "shader": "Lit", "textures": {"_BaseMap": "ui/a.png"}})"));
        const std::string packs_json = std::string(kPacksHead) + (mixed ? R"({"name": "art", "include": [{"folder": "art"}]}, {"name": "story", "include": [{"folder": "ui"}], "encrypted": true}]})"
                                                                         : R"({"name": "story", "include": [{"folder": "art"}, {"folder": "ui"}], "encrypted": true}]})");
        std::string out, error;
        b::BuildResult r;
        const bool built = build_owned_packs(dir_tmp.path(), project, mobile, packs_json, out, error, &r);
        std::printf("    %s: built %d, %zu impostors, error '%s'\n", mixed ? "mix" : mobile ? "one pack, mobile" : "one pack", built ? 1 : 0, r.impostors.size(), error.c_str());
        if (mixed) {
            if (built && !r.impostors.empty()) std::printf("    the impostor shipped although it carries story's pixels\n");
            JAGE_CHECK(!built && error.find("impostor main/Crate ships with assets/art/scene.fbx in pack art, which is clear, but carries assets/ui/a.png of the encrypted pack story") != std::string::npos);
            JAGE_CHECK(validate_packs(project) == 1);
            continue;
        }
        JAGE_CHECK(built && r.impostors.size() == 1);
        // every derived blob outside the glyph pack, the impostor among them, is sealed in story
        std::string text;
        j::Value m;
        j::ParseError perr;
        JAGE_CHECK(p::read_text(p::join(layout(out), "manifest.json"), text) && j::parse(text, m, perr));
        std::size_t derived = 0;
        if (const j::Value* content = m.find("content"); content != nullptr)
            for (const j::Value& ce : content->as_array()) {
                const std::string path = ce.find("path")->as_string();
                if (!path.starts_with("cache/derived/")) continue;
                const ShippedBlob blob = shipped(out, "derived", path);
                if (blob.pack == b::kGlyphPack) continue;
                JAGE_CHECK((blob.pack == "story" || (mobile && blob.pack.starts_with("story.textures-"))) && blob.encrypted);
                ++derived;
            }
        JAGE_CHECK(derived > 0);
    }
}

// A font's glyph pages carry its outlines: an encrypted font's set ships in <pack>.glyphs under that pack's key, readable with it alone,
// while the glyph table stays in jage.glyphs.
JAGE_TEST(glyph_pages, an_encrypted_fonts_set_ships_sealed_in_its_packs_glyph_part) {
    const jage::test::TempDir dir_tmp("build-glyph-owner", false);
    const std::string project = make_project(p::join(dir_tmp.path(), "project"));
    add_glyph_fixtures(project);
    const std::string packs_json = std::string(kPacksHead) + R"({"name": "art", "include": [{"folder": "art"}, {"folder": "ui"}]}, {"name": "story", "include": [{"folder": "fonts"}], "encrypted": true}]})";
    std::string out, error;
    const bool built = build_owned_packs(dir_tmp.path(), project, false, packs_json, out, error);
    std::printf("    built %d %s\n", built ? 1 : 0, error.c_str());
    JAGE_CHECK(built);
    if (!built) return;
    std::string table_text;
    jage::assets::GlyphTable table;
    JAGE_CHECK(p::read_text(p::join(project, jage::assets::kGlyphTablePath), table_text) && jage::assets::parse_glyph_table(table_text, table, error));
    std::size_t sealed = 0;
    std::vector<std::string> paths;
    for (const jage::assets::GlyphTableEntry& e : table.sets) {
        if (!e.file.starts_with("assets/fonts/")) continue;
        const ShippedBlob blob = shipped(out, e.file, derived_path(e.key));
        JAGE_CHECK(blob.pack == "story.glyphs" && blob.encrypted);
        sealed += blob.encrypted ? 1 : 0;
        paths.push_back(blob.path);
    }
    JAGE_CHECK(sealed == 2);
    JAGE_CHECK(shipped(out, "table", std::string(jage::assets::kGlyphTablePath)).pack == b::kGlyphPack);
    b::Content locked, keyed;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(locked.open(out, key_of(out), error) && !paths.empty() && !locked.read(paths.front(), bytes, error));
    b::PackKey key{};
    key.fill(static_cast<std::uint8_t>('s'));
    JAGE_CHECK(keyed.open(out, key_of(out), error));
    keyed.set_key("story", key);
    for (const std::string& path : paths) JAGE_CHECK(keyed.read(path, bytes, error) && !bytes.empty());
    // the same font bytes in a clear pack make the set public: it stays in jage.glyphs
    std::vector<std::uint8_t> font;
    JAGE_CHECK(p::read_file(p::join(project, "assets/fonts/STIXGeneral.otf"), font) && p::write_file(p::join(project, "assets/ui/twin.otf"), font));
    const bool twin_built = build_owned_packs(dir_tmp.path(), project, false, packs_json, out, error);
    std::printf("    clear twin: built %d %s\n", twin_built ? 1 : 0, error.c_str());
    JAGE_CHECK(twin_built);
    if (twin_built) {
        JAGE_CHECK(p::read_text(p::join(project, jage::assets::kGlyphTablePath), table_text) && jage::assets::parse_glyph_table(table_text, table, error));
        std::size_t clear = 0;
        for (const jage::assets::GlyphTableEntry& e : table.sets) {
            if (e.file != "assets/fonts/STIXGeneral.otf" && e.file != "assets/ui/twin.otf") continue;
            const ShippedBlob blob = shipped(out, e.file, derived_path(e.key));
            JAGE_CHECK(blob.pack == b::kGlyphPack && !blob.encrypted);
            ++clear;
        }
        JAGE_CHECK(clear == 2);
    }
    // in two encrypted packs and no clear one, the set has no one key: the build and the check refuse it naming both
    const std::string two_keys = std::string(kPacksHead) + R"({"name": "art", "include": [{"folder": "art"}]}, {"name": "ui", "include": [{"folder": "ui"}], "encrypted": true}, {"name": "story", "include": [{"folder": "fonts"}], "encrypted": true}]})";
    const bool two_built = build_owned_packs(dir_tmp.path(), project, false, two_keys, out, error);
    std::printf("    two keys: built %d, error '%s'\n", two_built ? 1 : 0, error.c_str());
    JAGE_CHECK(!two_built && error.find("assets/fonts/STIXGeneral.otf") != std::string::npos && error.find("assets/ui/twin.otf") != std::string::npos);
    JAGE_CHECK(validate_packs(project) == 1);
    // a font whose pack does not ship ships no set
    JAGE_CHECK(p::remove_file(p::join(project, "assets/ui/twin.otf")));
    const std::string unshipped = std::string(kPacksHead) + R"({"name": "art", "include": [{"folder": "art"}, {"folder": "ui"}]}, {"name": "drafts", "include": [{"folder": "fonts"}], "ship": false}]})";
    const bool drafts_built = build_owned_packs(dir_tmp.path(), project, false, unshipped, out, error);
    std::printf("    unshipped fonts: built %d %s\n", drafts_built ? 1 : 0, error.c_str());
    JAGE_CHECK(drafts_built);
    if (drafts_built) {
        JAGE_CHECK(p::read_text(p::join(project, jage::assets::kGlyphTablePath), table_text) && jage::assets::parse_glyph_table(table_text, table, error));
        std::size_t none = 0;
        for (const jage::assets::GlyphTableEntry& e : table.sets)
            if (e.file.starts_with("assets/fonts/")) { JAGE_CHECK(shipped(out, e.file, derived_path(e.key)).pack == "(none)"); ++none; }
        JAGE_CHECK(none == 2);
    }
}

// What the compiler read for each entry of the shader pack, any kind of file, is checked after the census: a project file of an
// encrypted pack that ships fails the build naming it, in any case where the volume folds it; key inputs that do not read fail closed.
JAGE_TEST(packs, the_shader_key_inputs_refuse_a_file_of_an_encrypted_pack) {
    const jage::test::TempDir dir_tmp("build-shader-key-inputs", false);
    const std::string project = secret_project(p::join(dir_tmp.path(), "project"));
    JAGE_CHECK(p::write_text(p::join(project, "assets/secret/tide.inc"), "float tide;\n") && p::write_text(p::join(project, "assets/art/sea.slang"), "float sea;\n"));
    JAGE_CHECK(p::write_text(p::join(project, "packs.json"), kSecretPacks));
    {
        jage::assets::Database db(project);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    std::vector<b::PackItem> items;
    std::vector<std::string> warnings, issues;
    std::string error;
    b::DerivedSources derived;
    const bool collected = b::collect_items(project, items, warnings, error, nullptr, &derived);
    if (!collected) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(collected);
    b::PackItem include;
    include.key = "file:secret/colour.inc";
    include.folder = "secret/colour.inc";
    items.push_back(std::move(include));
    b::PacksDocument doc;
    JAGE_CHECK(b::load_packs(project, items, doc, issues));
    const b::Assignment a = b::assign_packs(doc, items, b::host_platform());
    const auto check = [&](const std::string& source) {
        const std::string text = R"({"format": "jage-shader-key-inputs", "version": 1, "entries": [{"request": "r", "key": "0", "inputs": [{"name": "source lib:rhi/common.slang", "value": "1"}, )"
                                 R"({"name": "source project:assets/art/sea.slang", "value": "2"}, {"name": "source )" + source + R"(", "value": "3"}]}]})";
        std::vector<std::string> found;
        b::check_shader_inputs(doc, items, a, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), b::host_platform(), found);
        for (const std::string& f : found) std::printf("    %s: %s\n", source.c_str(), f.c_str());
        return found;
    };
    const std::vector<std::string> sealed = check("project:assets/secret/tide.inc");
    JAGE_CHECK(sealed.size() == 1 && sealed.front().find("shader assets/secret/tide.inc is in the encrypted pack story") != std::string::npos);
    JAGE_CHECK(check("project:assets/Secret/Tide.inc").size() == (kFoldsCase ? 1u : 0u));
    const auto project_input = check("project:secret/colour.inc");
    JAGE_CHECK(project_input.size() == 1 && project_input.front().find("shader secret/colour.inc is in the encrypted pack story") != std::string::npos);
    JAGE_CHECK(check("project:cache/shadergraph/water.slang").empty());
    std::vector<std::string> unread;
    const std::string broken = "not json";
    b::check_shader_inputs(doc, items, a, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(broken.data()), broken.size()), b::host_platform(), unread);
    JAGE_CHECK(unread.size() == 1 && unread.front().find("do not read") != std::string::npos);
}

// A blob keyed by content belongs to every item whose content derives it: two equal images in a clear and an encrypted pack derive one
// blob, which one pack's rules cannot serve, so the build and the check refuse it naming both; in packs of one rule they share it.
JAGE_TEST(packs, a_blob_of_two_owners_in_packs_of_other_rules_fails_the_build) {
    for (const bool sealed : {true, false}) {
        const jage::test::TempDir dir_tmp(std::string("build-shared-blob-") + (sealed ? "sealed" : "clear"), false);
        const std::string project = secret_project(p::join(dir_tmp.path(), "project"));
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(project, "assets/ui/a.png"), bytes) && p::write_file(p::join(project, "assets/secret/a.png"), bytes));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/story.material.json"), R"({"format": "jage-material", "version": 1, "shader": "Lit", "textures": {"_BaseMap": "secret/a.png"}})"));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/crate.material.json"), R"({"format": "jage-material", "version": 1, "shader": "Lit", "textures": {"_BaseMap": "ui/a.png"}})"));
        std::string packs_json = kSecretPacks;
        if (!sealed) packs_json.replace(packs_json.find(R"(, "encrypted": true)"), 19, "");
        std::string out, error;
        const bool built = build_owned_packs(dir_tmp.path(), project, false, packs_json, out, error);
        std::printf("    %s: built %d, error '%s'\n", sealed ? "encrypted" : "clear", built ? 1 : 0, error.c_str());
        JAGE_CHECK(built == !sealed && validate_packs(project) == (sealed ? 1 : 0));
        if (sealed) JAGE_CHECK(error.find("belongs to assets/secret/a.png in pack story, which is encrypted, and to assets/ui/a.png in pack art, which is clear") != std::string::npos ||
                               error.find("belongs to assets/ui/a.png in pack art, which is clear, and to assets/secret/a.png in pack story, which is encrypted") != std::string::npos);
    }
}

// A client compiles its game's shaders into the clear shader pack, so a shader source, graph or sub-graph in an encrypted pack, and a
// file a clear graph compiles in as a sub-graph or custom function, is refused by the build and the check naming it; in a clear pack it builds.
JAGE_TEST(packs, a_shader_in_an_encrypted_pack_is_refused) {
    for (const bool sealed : {true, false}) {
        const jage::test::TempDir dir_tmp(std::string("build-shader-owner-") + (sealed ? "sealed" : "clear"), false);
        const std::string project = make_project(p::join(dir_tmp.path(), "project"));
        JAGE_CHECK(p::create_directories(p::join(project, "assets/art/story")));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/sea.hlsl"), "void TpSea_float(float3 p, out float4 c) { c = 1; }\n"));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/story/sea.slang"), "float4 tide() { return 1; }\n"));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/story/Tide.HLSL"), "void Tide_float(out float4 c) { c = 1; }\n"));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/story/noise.hlsli"), "void Noise_float(float3 p, out float n) { n = 0.5; }\n"));
        const std::string head = R"({"format": "jage-shadergraph", "version": 1, "name": "g", "kind": ")";
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/story/deep.shadergraph.json"), head + R"(shader", "nodes": [], "edges": []})"));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/story/foam.hlsli"), "void Foam_float(out float n) { n = 0.5; }\n") && p::write_text(p::join(project, "assets/art/story/drift.hlsli"), "void Drift_float(out float n) { n = 0.5; }\n"));
        std::string manifest;
        JAGE_CHECK(p::read_text(p::join(project, "assets.manifest.json"), manifest));
        const std::size_t entries = manifest.find("\"entries\": [") + 12;
        manifest.insert(entries, R"({"id": "7c3e9a1b5d2f4860", "path": "art/story/drift.hlsli", "licence": "proprietary", "settings": {}}, )");
        JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), manifest));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/story/wave.shadersubgraph.json"),
                                 head + R"(subgraph", "nodes": [{"id": "n1", "kind": "CustomFunction", "position": [0, 0], "settings": {"source_type": "file", "file": "story/foam.hlsli", "function": "Foam"}}], "edges": []})"));
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/water.shadergraph.json"),
                                 head + R"(shader", "nodes": [{"id": "n1", "kind": "SubGraph", "position": [0, 0], "settings": {"subgraph": "story/wave.shadersubgraph.json"}}, )" +
                                     R"({"id": "n2", "kind": "CustomFunction", "position": [0, 0], "settings": {"source_type": "file", "file": "story/noise.hlsli", "function": "Noise"}}, )" +
                                     R"({"id": "n3", "kind": "CustomFunction", "position": [0, 0], "settings": {"source_type": "file", "file": "guid:7c3e9a1b5d2f4860", "function": "Drift"}}], "edges": []})"));
        const std::string packs_json = std::string(kPacksHead) +
                                       R"({"name": "art", "include": [{"folder": "art"}, {"folder": "ui"}], "exclude": [{"list": ["art/sea.hlsl"]}, {"folder": "art/story"}]}, {"name": "story", "include": [{"list": ["art/sea.hlsl"]}, {"folder": "art/story"}])" +
                                       (sealed ? R"(, "encrypted": true}]})" : "}]}");
        std::string out, error;
        const bool built = build_owned_packs(dir_tmp.path(), project, false, packs_json, out, error);
        std::printf("    %s: built %d, error '%s'\n", sealed ? "encrypted" : "clear", built ? 1 : 0, error.c_str());
        JAGE_CHECK(built == !sealed && validate_packs(project) == (sealed ? 1 : 0));
        if (!sealed) continue;
        JAGE_CHECK(error.find("shader assets/art/sea.hlsl is in the encrypted pack story, but a client build compiles") != std::string::npos);
        for (const char* named : {"shader assets/art/story/sea.slang is", "shader assets/art/story/Tide.HLSL is", "shader assets/art/story/deep.shadergraph.json is", "shader assets/art/story/wave.shadersubgraph.json is",
                                  "assets/art/story/noise.hlsli, which the shader graph assets/art/water.shadergraph.json compiles in, is in the encrypted pack story",
                                  "assets/art/story/foam.hlsli, which the shader graph assets/art/water.shadergraph.json compiles in, is in the encrypted pack story",
                                  "assets/art/story/drift.hlsli, which the shader graph assets/art/water.shadergraph.json compiles in, is in the encrypted pack story"}) {
            const bool found = error.find(named) != std::string::npos;
            if (!found) std::printf("    not named: %s\n", named);
            JAGE_CHECK(found);
        }
    }
}

// The macOS seal's options in a build (manual 28, "The macOS application"): what a server build reads, when a file is refused, which libraries compute the keys.
namespace {

class SealVariable {
public:
    SealVariable(std::string name, const std::string& value) : name_(std::move(name)) {
        had_ = p::get_env(name_, before_);
        JAGE_CHECK(p::set_env(name_, value));
    }
    ~SealVariable() { (void)(had_ ? p::set_env(name_, before_) : p::unset_env(name_)); }
    SealVariable(const SealVariable&) = delete;
    SealVariable& operator=(const SealVariable&) = delete;
private:
    std::string name_, before_;
    bool had_ = false;
};

}  // namespace

JAGE_TEST(macos_seal, a_server_build_reads_no_seal_variable_and_refuses_a_seal_option) {
    const jage::test::TempDir tmp("build-seal-server", false);
    const std::string dir = tmp.path(), runtime = make_macos_runtime(p::join(dir, "runtime")), project = make_project(p::join(dir, "project"));
    const SealVariable identity("JAGE_APPLE_SIGN_IDENTITY", "Developer ID Application: Nobody Of This Keychain (ZZZZZZZZZZ)");
    const SealVariable profile("JAGE_NOTARY_KEYCHAIN_PROFILE", "jage-notary");
    const SealVariable keychain("JAGE_NOTARY_KEYCHAIN", p::join(dir, "absent.keychain-db"));
    b::BuildOptions o;
    o.project = project;
    o.platform = "macos";
    o.runtime = runtime;
    o.server = true;
    o.out = p::join(dir, "server");
    b::BuildResult r;
    std::string error;
    const bool built = listed_build(o, r, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built);
    o.exporter_options = {{"sign-identity", "dry-run"}};
    o.out = p::join(dir, "server-sealed");
    JAGE_CHECK(!listed_build(o, r, error) && error.find("a server build is a plain folder") != std::string::npos);
    o.exporter_options = {{"notary-keychain", p::join(dir, "any.keychain-db")}};
    JAGE_CHECK(!listed_build(o, r, error) && error.find("a server build is a plain folder") != std::string::npos);
}

JAGE_TEST(macos_seal, get_task_allow_in_an_entitlements_file_is_refused_before_the_build_writes_its_bundle) {
    if (b::host_platform() != "macos") return;
    const jage::test::TempDir tmp("build-seal-task-allow", false);
    const std::string dir = tmp.path(), runtime = make_macos_runtime(p::join(dir, "runtime")), project = make_project(p::join(dir, "project"));
    const std::string file = p::join(dir, "debug.entitlements");
    JAGE_CHECK(p::write_text(file, "<?xml version=\"1.0\"?>\n<plist version=\"1.0\"><dict><key>com.apple.security.get-task-allow</key><true/></dict></plist>\n"));
    b::BuildOptions o;
    o.project = project;
    o.platform = "macos";
    o.runtime = runtime;
    o.out = p::join(dir, "out");
    o.exporter_options = {{"sign-identity", "dry-run"}, {"entitlements", file}};
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!listed_build(o, r, error) && error.find("grants get-task-allow") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(o.out, "BuildTest.app/Contents/Info.plist")) && !p::exists(p::join(o.out, "BuildTest.app/Contents/Resources/manifest.json")));
}

JAGE_TEST(macos_seal, steamworks_a_package_brings_gives_the_executable_the_steam_keys) {
    if (b::host_platform() != "macos") return;
    namespace pf = package_fixture;
    const jage::test::TempDir tmp("build-seal-steam-package", false);
    const std::string dir = tmp.path(), project = make_project(p::join(dir, "game")), key = b::host_library_key();
    // a runtime whose player is a Mach-O program, so the dry run signs it
    const std::string runtime = make_rid_runtime(p::join(dir, "runtime"));
    std::vector<std::uint8_t> program, library;
    JAGE_CHECK(p::read_file("/usr/bin/true", program) && p::write_file(p::join(runtime, "jage-player"), program) && p::set_executable(p::join(runtime, "jage-player")));
    JAGE_CHECK(p::read_file(JAGE_TESTPLUGIN_FILE, library));
    const std::string kit = p::join(dir, "steamkit");
    JAGE_CHECK(p::create_directories(p::join(kit, "native/" + key)) && p::write_file(p::join(kit, "native/" + key + "/libsteam_api.dylib"), library));
    JAGE_CHECK(pf::write(p::join(kit, "package.json"), R"({"name":"steamkit","version":"1.0.0","licence":"MIT","native_libraries":{")" + key + R"(":["native/)" + key + R"(/libsteam_api.dylib"]}})"));
    const std::vector<std::string_view> add = {"add", "../steamkit", "--project", project};
    JAGE_CHECK(b::package_command(add) == 0);
    b::BuildOptions o;
    o.project = project;
    o.platform = "macos";
    o.runtime = runtime;
    o.out = p::join(dir, "out");
    o.exporter_options = {{"sign-identity", "dry-run"}};
    b::BuildResult r;
    std::string error;
    const bool built = listed_build(o, r, error);
    if (!built) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(built && r.native_libraries.size() == 1);
    // the dry run turns library validation off of its own, so the dyld key is the one Steam alone sets
    std::string plist;
    JAGE_CHECK(p::read_text(p::join(r.app, "Contents/Info.plist"), plist) && plist.find("<key>com.apple.security.cs.allow-dyld-environment-variables</key>") != std::string::npos);
    p::ProcessResult shown;
    const std::vector<std::string_view> args{"--display", "--entitlements", "-", "--xml", r.executable};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/codesign", args, shown) && shown.exit_code == 0 && shown.stdout_text.find("com.apple.security.cs.allow-dyld-environment-variables") != std::string::npos);
}

JAGE_TEST(mount, a_painted_cloth_binds_from_the_mounted_model_derivation) {
    namespace rn = jage::renderer;
    const jage::test::TempDir temp("build-cloth-mount", false);
    const auto project = make_project(p::join(temp.path(), "project"));
    rn::PreparedCloth asset;
    asset.mesh = jage::assets::AssetId::parse(kModelId).value;
    std::string error;
    jage::scene::Entity entity;
    {
        jage::assets::Database db(project);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(rn::cloth_region(db, asset, error));
        if (asset.region.positions.empty()) return;
        asset.settings.pins.resize(asset.region.positions.size(), 0.25f);
        asset.settings.pins[0] = 1;
        JAGE_CHECK(p::write_text(p::join(project, "assets/art/flag.cloth.json"), j::write(rn::cloth_json(asset))));
        db.scan();
        JAGE_CHECK(db.save());
        const auto manifest = db.manifest_snapshot();
        const auto* entry = manifest->find_path("art/flag.cloth.json");
        JAGE_CHECK(entry != nullptr);
        if (!entry) return;
        entity.components["MeshRenderer"] = j::Value(j::Object{{"mesh", j::Value(kModelId)}});
        entity.components["Cloth"] = j::Value(j::Object{{"asset", j::Value(entry->id.str())}});
    }
    const std::string out = p::join(temp.path(), "out");
    JAGE_CHECK(!build(project, make_runtime(p::join(temp.path(), "runtime")), out).files.empty());
    b::Content content;
    JAGE_CHECK(content.open(out, key_of(out), error));
    const auto root = p::join(layout(out), "content");
    content.mount(root);
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    rn::PreparedCloth loaded;
    JAGE_CHECK(rn::load_cloth(db, entity, loaded, error));
    if (!error.empty()) std::printf("    cloth bind: %s\n", error.c_str());
    JAGE_CHECK(loaded.key == asset.key && loaded.settings.pins.size() == asset.settings.pins.size() && loaded.settings.pins[0] == 1);
}

// One complete texture format must survive split delivery.
JAGE_TEST(mount, a_split_delivery_with_one_texture_pack_verifies_and_reports_only_the_present_format) {
    namespace a = jage::assets;
    const jage::test::TempDir dir_tmp("build-tcf-split", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"),
                             "{\"platform\": \"" + b::host_platform() + "\", \"family\": \"mobile\", \"commit\": \"" +
                                 jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    const std::string project = make_sprite_project(p::join(dir, "project"));
    // a compressed atlas, whose pages differ by format; the uncompressed icon ships once in the sprite pack
    JAGE_CHECK(p::write_text(p::join(project, "assets/sheet/frames.spriteatlas.json"), R"({"include": ["sheet"], "compression": "normal"})"));
    const std::string out = p::join(dir, "out");
    const b::BuildResult r = build(project, runtime, out);
    JAGE_CHECK(r.texture_packs.size() == 2);
    const std::string lay = layout(out);
    const std::string astc_file = p::join(lay, "packs/" + a::texture_format_pack("astc") + ".jagepack");
    const std::string etc2_file = p::join(lay, "packs/" + a::texture_format_pack("etc2") + ".jagepack");
    std::vector<std::uint8_t> astc_bytes, etc2_bytes;
    JAGE_CHECK(p::read_file(astc_file, astc_bytes) && p::read_file(etc2_file, etc2_bytes));

    const auto open_split = [&](std::vector<std::string>& formats, std::string& error) {
        b::Content content;
        b::GameSetup setup;
        const std::string state = p::join(dir, "state");
        if (!content.begin_game(lay, b::trusted_manifest_key(), state, setup, error)) return false;
        if (!content.finish_game(setup, error)) return false;
        formats = content.present_texture_formats();
        return true;
    };

    std::vector<std::string> formats;
    std::string error;
    // the start's reads ahead wait for the device's format and ask for that format's pack alone
    const Listing listed = listing_of(out);
    const auto place = [&](std::string_view format) { return static_cast<std::uint64_t>(std::ranges::find(listed.pack_names, a::texture_format_pack(format)) - listed.pack_names.begin()); };
    const auto of_pack = [](std::span<const b::StartRead> reads, std::uint64_t pack) { return std::ranges::count(reads, pack, &b::StartRead::pack); };
    JAGE_CHECK(of_pack(listed.reads, place("astc")) > 0 && of_pack(listed.reads, place("etc2")) > 0);
    {
        std::mutex mutex;
        std::vector<b::StartRead> asked;
        b::detail::set_read_ahead_hook([&](const b::StartRead& piece) { const std::lock_guard lock(mutex); asked.push_back(piece); });
        const auto count_of = [&](std::uint64_t pack) { const std::lock_guard lock(mutex); return of_pack(asked, pack); };
        b::Content content;
        b::GameSetup setup;
        JAGE_CHECK(content.begin_game(lay, b::trusted_manifest_key(), p::join(dir, "ahead"), setup, error));
        std::uint64_t plain = 0;
        for (const b::StartRead& read : listed.reads) if (read.pack != place("astc") && read.pack != place("etc2")) plain += read.size;
        content.read_ahead();
        const std::int64_t t0 = p::monotonic_ns();
        while (content.read_ahead_counters().read_bytes < plain && p::monotonic_ns() - t0 < 30'000'000'000LL) p::sleep_ns(1'000'000);
        JAGE_CHECK(content.read_ahead_counters().read_bytes == plain && !content.read_ahead_counters().done && count_of(place("astc")) == 0 && count_of(place("etc2")) == 0);
        content.read_ahead_textures("etc2");
        while (!content.read_ahead_counters().done && p::monotonic_ns() - t0 < 30'000'000'000LL) p::sleep_ns(1'000'000);
        JAGE_CHECK(content.read_ahead_counters().done && count_of(place("astc")) == 0 && count_of(place("etc2")) > 0 && content.read_ahead_counters().read_bytes > plain);
        b::detail::set_read_ahead_hook(nullptr);
    }

    JAGE_CHECK(p::remove_file(etc2_file));
    JAGE_CHECK(open_split(formats, error) && formats == std::vector<std::string>{"astc"});
    JAGE_CHECK(p::write_file(etc2_file, etc2_bytes) && p::remove_file(astc_file));
    JAGE_CHECK(open_split(formats, error) && formats == std::vector<std::string>{"etc2"});
    JAGE_CHECK(p::remove_file(etc2_file));
    JAGE_CHECK(!open_split(formats, error) && !error.empty());

    // a format whose textures are all uncompressed has no pack and still counts as delivered
    const std::string bare = make_sprite_project(p::join(dir, "bare"));
    std::string manifest;
    const std::string_view icon = R"("sprite_mode": "single", )";
    JAGE_CHECK(p::read_text(p::join(bare, "assets.manifest.json"), manifest) && manifest.find(icon) != std::string::npos);
    manifest.insert(manifest.find(icon) + icon.size(), R"("compression": "normal", "platforms": {"mobile-etc2": {"compression": "none"}}, )");
    JAGE_CHECK(p::write_text(p::join(bare, "assets.manifest.json"), manifest));
    const std::string bare_out = p::join(dir, "bare-out");
    (void)build(bare, runtime, bare_out);
    JAGE_CHECK(p::exists(p::join(layout(bare_out), "packs/" + a::texture_format_pack("astc") + ".jagepack")));
    JAGE_CHECK(!p::exists(p::join(layout(bare_out), "packs/" + a::texture_format_pack("etc2") + ".jagepack")));
    b::Content content;
    JAGE_CHECK(content.open(bare_out, key_of(bare_out), error) && content.present_texture_formats() == std::vector<std::string>({"astc", "etc2"}));
}

// Acceptance: a build of a project with a true-stereo impulse response ships its derived blob with four channels and its table entry.
JAGE_TEST(incremental, a_true_stereo_impulse_response_ships_its_blob_and_table_entry) {
    const jage::test::TempDir dir_tmp("build-impulse-response", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/ir")) && p::write_file(p::join(project, "assets/ir/hall.ir.wav"), response_wav(4)));
    (void)build(project, runtime, p::join(dir, "out"));
    std::string text;
    j::Value table;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(p::join(project, jage::audio::kImpulseResponseTablePath), text) && j::parse(text, table, pe));
    const j::Value* responses = table.find("responses");
    const j::Value* blob = responses != nullptr ? responses->find("assets/ir/hall.ir.wav") : nullptr;
    JAGE_CHECK(blob != nullptr && blob->type() == j::Type::String);
    if (blob == nullptr) return;
    std::vector<std::uint8_t> bytes;
    jage::assets::ImpulseResponseInfo info;
    std::vector<float> samples;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(project, blob->as_string()), bytes) && jage::assets::read_impulse_response(bytes, info, samples, error));
    std::printf("    %s: %u channels, %u frames at %u Hz, lead %u\n", blob->as_string().c_str(), info.channels, info.frames, info.rate, info.lead_frames);
    JAGE_CHECK(info.channels == 4 && info.rate == 48000 && info.frames > 23000);
    // the engine finds the blob through the table where the source does not ship
    JAGE_CHECK(jage::audio::impulse_response_blob(project, p::join(project, "assets/ir/hall.ir.wav")) == p::join(project, blob->as_string()));
}

namespace {
// A project whose Crate draws a shader graph's material and has an Impostor, listed in its manifest; `doc` is its scene.
std::string make_captured_crate(const std::string& at, jage::scene::Document& doc) {
    const std::string project = make_project(at);
    // Write a simple mesh-domain Lit shader graph and a material using it on Crate with an Impostor component.
    jage::shadergraph::Graph g = jage::shadergraph::new_graph("crate-sg", jage::shadergraph::TargetMaterial::Lit);
    std::string gerr;
    jage::shadergraph::Property col;
    col.name = "Tint"; col.reference = "_Tint"; col.type = jage::shadergraph::PropertyType::Color;
    col.value = {0.25f, 0.55f, 0.15f, 1.0f};
    col.id = "p0"; g.properties.push_back(col);
    std::string pn;
    j::Object po; po.emplace_back("property", j::Value("p0"));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, j::Value(std::move(po)), pn, gerr));
    std::string b_base;
    for (const std::string& id : g.fragment_blocks)
        if (const auto* n = g.find_node(id); n != nullptr && n->setting("descriptor") == "SurfaceDescription.BaseColor") b_base = id;
    // a map times the tint: the build derives and strips the map's source, the capture's name stays the project's
    jage::shadergraph::Property map;
    map.name = "BaseMap"; map.reference = "_BaseMap"; map.type = jage::shadergraph::PropertyType::Texture2D;
    map.id = "p1"; g.properties.push_back(map);
    std::string map_node, sample, product;
    j::Object mo; mo.emplace_back("property", j::Value("p1"));
    JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, j::Value(std::move(mo)), map_node, gerr) && jage::shadergraph::add_node(g, "SampleTexture2D", 0, 0, j::Value(j::Object{}), sample, gerr) &&
               jage::shadergraph::add_node(g, "Multiply", 0, 0, j::Value(j::Object{}), product, gerr));
    JAGE_CHECK(!b_base.empty() && jage::shadergraph::connect(g, map_node, 0, sample, 1, gerr) && jage::shadergraph::connect(g, sample, 0, product, 0, gerr) &&
               jage::shadergraph::connect(g, pn, 0, product, 1, gerr) && jage::shadergraph::connect(g, product, 2, b_base, 0, gerr));
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/crate.shadergraph.json"), g.write()));
    JAGE_CHECK(p::write_text(p::join(project, "assets/art/crate.material.json"), R"({"format": "jage-material", "version": 2, "name": "Crate", "shader": "ShaderGraph", "graph": "art/crate.shadergraph.json", "textures": {"_BaseMap": "ui/a.png"}})"));

    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(project, "scenes/main"), issues));
    for (const jage::scene::LocalId id : doc.all())
        if (jage::scene::Entity* e = doc.find(id); e != nullptr && e->name == "Crate")
            e->components["Impostor"] = parse(R"({"layout": "Hemisphere", "frames": 4, "frame_size": 32})");
    JAGE_CHECK(doc.save(p::join(project, "scenes/main"), issues));

    // List the new shader graph in assets.manifest.json.
    {
        jage::assets::Database db(project);
        JAGE_CHECK(db.open());
        (void)db.poll();
        JAGE_CHECK(db.save());
    }

    return project;
}
bool build_for_host(const std::string& project, const std::string& runtime, const std::string& out, b::BuildResult& r, std::string& error) {
    b::BuildOptions o;
    o.project = project;
    o.platform = b::host_platform();
    o.profile = "desktop";
    o.out = out;
    o.runtime = runtime;
    error.clear();
    return b::build_project(o, r, error);
}
}  // namespace

// A client build captures a missing or stale shader-graph impostor and writes its file; without a graphics device it fails by name.
JAGE_TEST(packs, a_build_captures_a_missing_or_stale_impostor_or_names_it_without_a_device) {
    const jage::test::TempDir dir_tmp("build-stale-impcap", false);
    jage::scene::Document doc;
    const std::string project = make_captured_crate(p::join(dir_tmp.path(), "project"), doc);
    const std::string runtime = p::join(dir_tmp.path(), "runtime");
    JAGE_CHECK(p::create_directories(p::join(runtime, "csharp")));
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + b::engine_commit_name() + "\", \"version\": \"" + b::engine_version_name() + "\"}\n"));
    JAGE_CHECK(p::write_file(p::join(runtime, "jage-player"), std::vector<std::uint8_t>(1024, 0x5a)));
    JAGE_CHECK(p::write_text(p::join(runtime, "csharp/Jage.Runtime.dll"), "runtime"));

    auto run_build = [&](const char* tag, b::BuildResult& br, std::string& err) { return build_for_host(project, runtime, p::join(dir_tmp.path(), tag), br, err); };

    std::string had;
    const bool was_set = p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", had);
    const auto without_a_device = [&](const char* tag, b::BuildResult& br, std::string& err) {
        JAGE_CHECK(p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1"));
        const bool ok = run_build(tag, br, err);
        JAGE_CHECK(was_set ? p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", had) : p::unset_env("JAGE_RHI_NO_NATIVE_DEVICE"));
        return ok;
    };
    const auto named = [](const std::string& err, const char* state) {
        return err.find(state) != std::string::npos && err.find("graphics device") != std::string::npos && err.find("jage impostor capture --write") != std::string::npos &&
               err.find("assets/impostors/") != std::string::npos && err.find("mesh ") != std::string::npos && err.find("crate.material.json") != std::string::npos;
    };

    // 1. Missing, no device: the mesh, the material, the reason and the command.
    b::BuildResult br1;
    std::string err1;
    const bool ok1 = without_a_device("out-missing", br1, err1);
    std::printf("    missing, no device: built=%d err='%s'\n", ok1 ? 1 : 0, err1.c_str());
    JAGE_CHECK(!ok1 && named(err1, "is missing"));

    // 2. Missing, with a device: captured, its file written and listed; the packs hold the impostor and not the capture.
    jage::rhi::DeviceDesc dd;
    dd.validation = false;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == jage::rhi::Backend::Null || dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) {
        std::printf("    no bindless graphics device on this host: skipping live capture phase\n");
        return;
    }
    b::BuildResult br2;
    std::string err2;
    const bool ok2 = run_build("out-captured", br2, err2);
    if (!err2.empty()) std::printf("    capturing build err: %s\n", err2.c_str());
    JAGE_CHECK(ok2 && br2.impostors.size() == 1 && br2.impostors[0].captured);
    // 3. Once more: nothing is captured, the packed impostor comes from the cache.
    b::BuildResult br3;
    std::string err3;
    JAGE_CHECK(run_build("out-again", br3, err3) && br3.impostors.size() == 1 && !br3.impostors[0].captured && br3.impostors[0].cached);
    std::vector<jage::renderer::ProjectImpostor> captured;
    {
        jage::renderer::Renderer ren(*dev);
        jage::scene::Project proj;
        std::string perr, cerr;
        JAGE_CHECK(proj.open(project, perr));
        jage::assets::Database db(project);
        JAGE_CHECK(db.open() && db.unlisted_sources().empty());
        JAGE_CHECK(jage::renderer::capture_project_impostors(&ren, proj, db, doc, jage::renderer::RenderSettings{}, "", false, captured, cerr));
        if (!cerr.empty()) std::printf("    capture err: %s\n", cerr.c_str());
        // the command names the same file for the same sources and captures the same bytes
        JAGE_CHECK(captured.size() == 1 && captured[0].captured && p::exists(p::join(project, captured[0].capture_path)));
        if (captured.empty() || !p::exists(p::join(project, captured[0].capture_path))) return;
        jage::assets::ImpostorCapture held;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(project, captured[0].capture_path), bytes) && jage::assets::deserialize_impostor_capture(bytes, held));
        JAGE_CHECK(jage::assets::serialize_impostor(held.blob) == jage::assets::serialize_impostor(captured[0].blob));
        const auto rec = db.find_path(std::string_view(captured[0].capture_path).substr(7));
        std::string text;
        j::Value m;
        j::ParseError pe;
        JAGE_CHECK(p::read_text(p::join(layout(p::join(dir_tmp.path(), "out-again")), "manifest.json"), text) && j::parse(text, m, pe) && m.find("content") != nullptr);
        std::size_t files = 0, shipped = 0;
        if (m.find("content") != nullptr) for (const j::Value& f : m.find("content")->as_array()) { ++files; shipped += f.find("path")->as_string().ends_with(".impcap") ? 1 : 0; }
        std::printf("    the next build ships %zu files, %zu captures among them\n", files, shipped);
        JAGE_CHECK(rec != nullptr && files > 0 && shipped == 0);
    }

    // 4. The capture of other sources in its place and an empty cache: refused by name without a device, made anew with one.
    const std::string cap_full = p::join(project, captured[0].capture_path);
    std::vector<std::uint8_t> cap_bytes, healed;
    JAGE_CHECK(p::read_file(cap_full, cap_bytes) && cap_bytes.size() > 44);
    std::vector<std::uint8_t> stale = cap_bytes;
    stale[8] ^= 0xFFu;  // a byte of the sources' hash
    JAGE_CHECK(p::write_file(cap_full, stale) && p::remove_directory(p::join(project, "cache/derived")));
    b::BuildResult br4;
    std::string err4;
    const bool ok4 = without_a_device("out-stale", br4, err4);
    std::printf("    stale, no device: built=%d err='%s'\n", ok4 ? 1 : 0, err4.c_str());
    JAGE_CHECK(!ok4 && named(err4, "is stale"));
    b::BuildResult br5;
    std::string err5;
    JAGE_CHECK(run_build("out-healed", br5, err5) && br5.impostors.size() == 1 && br5.impostors[0].captured);
    JAGE_CHECK(p::read_file(cap_full, healed) && healed == cap_bytes);
}

// A build that captured one impostor and refused another lists the written capture: the next one, repaired, finds nothing unlisted.
JAGE_TEST(packs, a_build_that_failed_after_a_capture_does_not_block_the_next) {
    const jage::test::TempDir dir_tmp("build-impcap-after-failure", false);
    jage::scene::Document doc;
    const std::string project = make_captured_crate(p::join(dir_tmp.path(), "project"), doc);
    const std::string runtime = make_runtime(p::join(dir_tmp.path(), "runtime"));
    jage::rhi::DeviceDesc dd;
    dd.validation = false;
    if (const std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd); !dev || dev->capabilities().backend == jage::rhi::Backend::Null || dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) {
        std::printf("    no bindless graphics device on this host: skipping\n");
        return;
    }
    jage::core::json::Value drawn;
    for (const jage::scene::LocalId id : doc.all()) if (const jage::scene::Entity* e = doc.find(id); e != nullptr && e->name == "Crate") drawn = e->components.at("MeshRenderer");
    const jage::scene::LocalId second = doc.create("Crate 2", {}).id;
    const auto save = [&](const char* impostor) {
        std::vector<jage::scene::Issue> issues;
        jage::scene::Entity* e = doc.find(second);
        e->components["Transform"] = parse("{}");
        e->components["MeshRenderer"] = drawn;
        e->components["Impostor"] = parse(impostor);
        return doc.save(p::join(project, "scenes/main"), issues);
    };
    JAGE_CHECK(save(R"({"frames": 4, "frame_size": 30})"));
    b::BuildResult failed, repaired;
    std::string error;
    JAGE_CHECK(!build_for_host(project, runtime, p::join(dir_tmp.path(), "out-failed"), failed, error) && error.find("power of two") != std::string::npos);
    std::printf("    %s\n", error.c_str());
    {
        jage::assets::Database db(project);
        JAGE_CHECK(db.open() && db.unlisted_sources().empty());
        std::size_t captures = 0;
        for (const jage::assets::ManifestEntry& e : db.manifest().entries()) captures += e.path.ends_with(".impcap") ? 1 : 0;
        JAGE_CHECK(captures == 1);
    }
    JAGE_CHECK(save(R"({"frames": 5, "frame_size": 32})"));
    const bool built = build_for_host(project, runtime, p::join(dir_tmp.path(), "out-repaired"), repaired, error);
    if (!built) std::printf("    %s\n", error.c_str());
    std::size_t captured = 0;
    for (const b::ImpostorReport& i : repaired.impostors) captured += i.captured ? 1 : 0;
    JAGE_CHECK(built && repaired.impostors.size() == 2 && captured == 1);
}

// Same plain blob stored plain and deflated under one PackKey gets distinct nonces (no XChaCha20 keystream reuse) in write_pack and jage build;
// version 3 authenticates compression and plain size in the AEAD AAD, and legacy version 2 encrypted packs still decrypt.
JAGE_TEST(packs, encrypted_same_plain_blob_in_plain_and_deflate_forms_gets_distinct_nonces) {
    const auto keystream_reused = [](std::span<const std::uint8_t> ct_a, std::span<const std::uint8_t> pt_a,
                                     std::span<const std::uint8_t> ct_b, std::span<const std::uint8_t> pt_b) {
        const std::size_t n = std::min(pt_a.size(), pt_b.size());
        if (n < 16 || ct_a.size() < n || ct_b.size() < n) return false;
        for (std::size_t i = 0; i < n; ++i)
            if ((ct_a[i] ^ ct_b[i]) != (pt_a[i] ^ pt_b[i])) return false;
        return true;
    };
    b::PackKey key{};
    key.fill(0x42);
    // compressible plain blob so plain and zlib_deflate(plain) differ in every byte
    std::string text;
    for (int i = 0; i < 32; ++i) text += "JAGE encrypted pack nonce separation test line " + std::to_string(i) + "\n";
    const std::vector<std::uint8_t> plain(text.begin(), text.end());
    const std::vector<std::uint8_t> deflated = jage::assets::zlib_deflate(plain);
    JAGE_CHECK(!deflated.empty() && deflated != plain);
    const jage::core::Sha256 hash = jage::core::sha256(plain);
    std::vector<b::PackEntry> e_none, e_def;
    const std::vector<b::PackageInput> in_none = {{hash, plain, b::Compression::None, nullptr}};
    const std::vector<b::PackageInput> in_def = {{hash, plain, b::Compression::Deflate, &deflated}};
    const std::vector<std::uint8_t> bytes_none = b::write_pack(in_none, 4096, &key, e_none);
    const std::vector<std::uint8_t> bytes_def = b::write_pack(in_def, 4096, &key, e_def);
    b::Pack pack_none, pack_def;
    std::string error;
    JAGE_CHECK(pack_none.open_bytes(bytes_none, error) && pack_none.version() == 3);
    JAGE_CHECK(pack_def.open_bytes(bytes_def, error) && pack_def.version() == 3);
    std::vector<std::uint8_t> out_none, out_def;
    JAGE_CHECK(pack_none.read(pack_none.entries()[0], &key, out_none, error) && out_none == plain);
    JAGE_CHECK(pack_def.read(pack_def.entries()[0], &key, out_def, error) && out_def == plain);
    const bool reused_direct = keystream_reused(pack_none.stored(pack_none.entries()[0]), plain, pack_def.stored(pack_def.entries()[0]), deflated);
    std::printf("    direct write_pack keystream_reused=%d v_none=%u v_def=%u\n", reused_direct ? 1 : 0, pack_none.version(), pack_def.version());
    JAGE_CHECK(!reused_direct);
    // tampering with the compression byte in a v3 entry table must fail AEAD authentication
    {
        std::vector<std::uint8_t> tampered = bytes_none;
        const std::size_t footer = tampered.size() - 64;
        const std::size_t table = static_cast<std::size_t>(pack_none.table_offset());
        tampered[table + 56] = static_cast<std::uint8_t>(b::Compression::Deflate);
        const jage::core::Sha256 th = jage::core::sha256(std::span<const std::uint8_t>(tampered.data() + table, footer - table));
        std::copy(th.bytes.begin(), th.bytes.end(), tampered.end() - 32);
        b::Pack bad;
        std::vector<std::uint8_t> back;
        JAGE_CHECK(bad.open_bytes(tampered, error) && !bad.read(bad.entries()[0], &key, back, error) && error.find("does not decrypt") != std::string::npos);
    }
    // concrete build layout trigger: two builds of one encrypted pack under the same PackKey switching scene compression none -> deflate
    const jage::test::TempDir dir("build-pack-nonce-layout");
    const std::string runtime = make_runtime(dir.child("runtime"));
    const std::string proj_a = make_project(dir.child("proj-a"), R"({"format": "jage-packs", "version": 1, "packs": [
        {"name": "base", "include": [{"type": ["project", "scene", "prefab"]}], "encrypted": true},
        {"name": "ui", "include": [{"folder": "ui"}]}, {"name": "art", "include": [{"folder": "art"}]}]})");
    const std::string proj_b = make_project(dir.child("proj-b"), R"({"format": "jage-packs", "version": 1, "packs": [
        {"name": "base", "include": [{"type": ["project", "scene", "prefab"]}], "compression": {"scene": "deflate"}, "encrypted": true},
        {"name": "ui", "include": [{"folder": "ui"}]}, {"name": "art", "include": [{"folder": "art"}]}]})");
    const std::string out_a = dir.child("out-a"), out_b = dir.child("out-b");
    for (const auto& [proj, out] : {std::pair{proj_a, out_a}, std::pair{proj_b, out_b}}) {
        b::BuildOptions o;
        o.project = proj;
        o.platform = b::host_platform();
        o.out = out;
        o.runtime = runtime;
        o.pack_keys["base"] = key;
        b::BuildResult r;
        JAGE_CHECK(listed_build(o, r, error));
    }
    b::Pack pa, pb;
    JAGE_CHECK(pa.open(p::join(layout(out_a), "packs/base.jagepack"), error) && pb.open(p::join(layout(out_b), "packs/base.jagepack"), error));
    std::size_t compared = 0;
    for (const b::PackEntry& ea : pa.entries()) {
        const b::PackEntry* eb = pb.find(ea.hash);
        if (eb == nullptr || ea.compression == eb->compression || !ea.encrypted || !eb->encrypted) continue;
        std::vector<std::uint8_t> pt_a, pt_b;
        JAGE_CHECK(pa.read(ea, &key, pt_a, error) && pb.read(*eb, &key, pt_b, error) && pt_a == pt_b);
        const std::vector<std::uint8_t> def = jage::assets::zlib_deflate(pt_a);
        const bool reused = keystream_reused(pa.stored(ea), ea.compression == b::Compression::None ? pt_a : def,
                                             pb.stored(*eb), eb->compression == b::Compression::None ? pt_b : def);
        std::printf("    build layout hash=%s comp=%d/%d keystream_reused=%d\n", ea.hash.hex().substr(0, 12).c_str(),
                    static_cast<int>(ea.compression), static_cast<int>(eb->compression), reused ? 1 : 0);
        JAGE_CHECK(!reused);
        ++compared;
    }
    // legacy version 2 encrypted pack still opens and decrypts, and v3 for the same blob and key uses a distinct nonce from v2
    {
        static constexpr std::uint8_t kLegacyV2[] = {
            0x9e, 0xbe, 0x6d, 0x90, 0xc0, 0xfe, 0x0a, 0x2d, 0x90, 0xc5, 0xaf, 0xb1, 0x98, 0xdd, 0x35, 0xde,
            0xbd, 0xbd, 0xc8, 0xb4, 0xee, 0x24, 0x58, 0xde, 0x45, 0x40, 0x9a, 0xa7, 0x76, 0x83, 0x3f, 0x96,
            0x39, 0x7f, 0xca, 0x3e, 0xfc, 0xa1, 0xe4, 0x2e, 0xc9, 0xb1, 0xd6, 0xb0, 0x84, 0xa6, 0x82, 0x57,
            0x3f, 0xac, 0x69, 0xbc, 0x33, 0x43, 0x04, 0x9f, 0x2a, 0x76, 0x82, 0x7b, 0x85, 0x5b, 0x04, 0xa1,
            0x69, 0xd2, 0x4d, 0xb2, 0xb8, 0xb4, 0x19, 0x39, 0x8e, 0xb6, 0x3e, 0xef, 0x60, 0x9d, 0x72, 0xac,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0xa0, 0x00, 0xab, 0xc3, 0x5e, 0x9e, 0xbf, 0x70, 0x8c, 0xa7, 0x6b, 0x84, 0x0b, 0x22, 0x08, 0x8b,
            0x63, 0xf6, 0xd8, 0x9e, 0x6c, 0x92, 0x7c, 0x84, 0x79, 0xb4, 0x40, 0xef, 0x44, 0xd6, 0xf1, 0x26,
            0x4a, 0x41, 0x47, 0x45, 0x50, 0x41, 0x4b, 0x31, 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
            0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x5e, 0xab, 0x0f, 0x34, 0x5a, 0xe7, 0x4b, 0xb0, 0x86, 0x2c, 0xae, 0x6d, 0xd3, 0x3e, 0x1b, 0xb5,
            0x85, 0xdc, 0xf5, 0x15, 0xd9, 0x83, 0xf9, 0x91, 0xbe, 0x7a, 0x0a, 0xc5, 0x6e, 0xe9, 0xd6, 0x91,
        };
        const std::string_view msg = "legacy v2 encrypted pack fixture";
        const std::vector<std::uint8_t> want(msg.begin(), msg.end());
        b::Pack legacy;
        std::vector<std::uint8_t> got;
        JAGE_CHECK(legacy.open_bytes(kLegacyV2, error) && legacy.version() == 2 && legacy.read(legacy.entries()[0], &key, got, error) && got == want);
        std::vector<b::PackEntry> v3_entries;
        const std::vector<b::PackageInput> in_v3 = {{jage::core::sha256(want), want, b::Compression::None, nullptr}};
        const std::vector<std::uint8_t> v3_bytes = b::write_pack(in_v3, 0, &key, v3_entries);
        b::Pack modern;
        JAGE_CHECK(modern.open_bytes(v3_bytes, error) && modern.version() == 3 && modern.read(modern.entries()[0], &key, got, error) && got == want);
        JAGE_CHECK(!keystream_reused(legacy.stored(legacy.entries()[0]), want, modern.stored(modern.entries()[0]), want));
    }
    JAGE_CHECK(compared >= 1);
}

// Acceptance: a built game ships localised sprite sources, fonts, derived audio clips and video assets and resolves all four kinds on language switches.
JAGE_TEST(incremental, localized_asset_terms_keep_sprite_sources_and_ship_for_built_games) {
    const jage::test::TempDir dir_tmp("build-loc-assets", false);
    const std::string& dir = dir_tmp.path();
    const std::string runtime = make_runtime(p::join(dir, "runtime"));
    const std::string project = make_project(p::join(dir, "project"));
    const std::string font_dir = jage::ui::engine_font_directory();
    jage::assets::Image img;
    img.width = 4;
    img.height = 4;
    img.pixels.assign(64, 255);
    JAGE_CHECK(p::create_directories(p::join(project, "assets/loc_icons")));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/loc_fonts")));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/loc_audio")));
    JAGE_CHECK(p::create_directories(p::join(project, "assets/loc_movies")));
    JAGE_CHECK(p::write_file(p::join(project, "assets/loc_icons/badge_en.png"), jage::assets::encode_png(img)));
    JAGE_CHECK(p::write_file(p::join(project, "assets/loc_icons/badge_de.png"), jage::assets::encode_png(img)));
    JAGE_CHECK(p::copy_file(p::join(font_dir, "NotoSans-Regular.ttf"), p::join(project, "assets/loc_fonts/en.ttf")));
    JAGE_CHECK(p::copy_file(p::join(font_dir, "NotoSans-Bold.ttf"), p::join(project, "assets/loc_fonts/de.ttf")));
    JAGE_CHECK(p::write_file(p::join(project, "assets/loc_audio/en.wav"), response_wav(1)));
    JAGE_CHECK(p::write_file(p::join(project, "assets/loc_audio/de.wav"), response_wav(1)));
    JAGE_CHECK(p::copy_file(p::join(JAGE_VIDEO_TESTS, "2.mp4"), p::join(project, "assets/loc_movies/intro_en.mp4")));
    JAGE_CHECK(p::copy_file(p::join(JAGE_VIDEO_TESTS, "late.mp4"), p::join(project, "assets/loc_movies/intro_de.mp4")));

    jage::text::LocalizationSource src;
    src.base_language = "en";
    (void)src.add_language("en", "English");
    auto& de = src.add_language("de", "Deutsch");
    de.fallbacks = {"en"};
    (void)src.define("ui/font", jage::text::TermType::Font);
    (void)src.define("ui/badge", jage::text::TermType::Image);
    (void)src.define("ui/sfx", jage::text::TermType::Audio);
    (void)src.define("ui/movie", jage::text::TermType::Video);
    src.table("en")->entry("ui/font").value = "loc_fonts/en.ttf";
    src.table("de")->entry("ui/font").value = "loc_fonts/de.ttf";
    src.table("en")->entry("ui/badge").value = "loc_icons/badge_en.png";
    src.table("de")->entry("ui/badge").value = "loc_icons/badge_de.png";
    src.table("en")->entry("ui/sfx").value = "loc_audio/en.wav";
    src.table("de")->entry("ui/sfx").value = "loc_audio/de.wav";
    src.table("en")->entry("ui/movie").value = "loc_movies/intro_en.mp4";
    src.table("de")->entry("ui/movie").value = "loc_movies/intro_de.mp4";
    std::string error;
    JAGE_CHECK(src.save(p::join(project, "localization"), error));

    const std::string out = p::join(dir, "out");
    (void)build(project, runtime, out);
    b::Content content;
    JAGE_CHECK(content.open(out, b::SigningKey::development().public_hex(), error));
    const std::string mounted = p::join(dir, "mounted");
    content.mount(mounted);
    auto manifest = std::make_shared<jage::assets::Manifest>();
    JAGE_CHECK(manifest->load(p::join(mounted, "assets.manifest.json")));
    auto loaded_src = std::make_shared<jage::text::LocalizationSource>();
    JAGE_CHECK(loaded_src->load(p::join(mounted, "localization"), error));
    auto mgr = std::make_shared<jage::text::LocalizationManager>();
    mgr->add_source(loaded_src);
    JAGE_CHECK(mgr->set_language("en"));
    jage::ui::ProjectLocalizedAssetResolver resolver(manifest, mounted, out);
    jage::ui::ResolvedLocalizedAsset r_font, r_sprite, r_audio, r_video;
    JAGE_CHECK(jage::ui::resolve_localized_asset_term(*mgr, resolver, "ui/font", jage::ui::LocalizedAssetKind::Font, r_font));
    JAGE_CHECK(jage::ui::resolve_localized_asset_term(*mgr, resolver, "ui/badge", jage::ui::LocalizedAssetKind::Sprite, r_sprite));
    JAGE_CHECK(jage::ui::resolve_localized_asset_term(*mgr, resolver, "ui/sfx", jage::ui::LocalizedAssetKind::Audio, r_audio));
    JAGE_CHECK(jage::ui::resolve_localized_asset_term(*mgr, resolver, "ui/movie", jage::ui::LocalizedAssetKind::Video, r_video));
    JAGE_CHECK(r_audio.value == "loc_audio/en.wav" && r_video.value == "assets/loc_movies/intro_en.mp4");
    const std::uint64_t en_font_id = r_font.asset_id, en_sprite_id = r_sprite.asset_id, en_video_id = r_video.asset_id;
    JAGE_CHECK(en_font_id != 0 && en_sprite_id != 0 && en_video_id != 0);
    JAGE_CHECK(mgr->set_language("de"));
    JAGE_CHECK(jage::ui::resolve_localized_asset_term(*mgr, resolver, "ui/font", jage::ui::LocalizedAssetKind::Font, r_font));
    JAGE_CHECK(jage::ui::resolve_localized_asset_term(*mgr, resolver, "ui/badge", jage::ui::LocalizedAssetKind::Sprite, r_sprite));
    JAGE_CHECK(jage::ui::resolve_localized_asset_term(*mgr, resolver, "ui/sfx", jage::ui::LocalizedAssetKind::Audio, r_audio));
    JAGE_CHECK(jage::ui::resolve_localized_asset_term(*mgr, resolver, "ui/movie", jage::ui::LocalizedAssetKind::Video, r_video));
    JAGE_CHECK(r_font.asset_id != en_font_id && r_sprite.asset_id != en_sprite_id && r_video.asset_id != en_video_id);
    JAGE_CHECK(r_audio.value == "loc_audio/de.wav" && r_video.value == "assets/loc_movies/intro_de.mp4");
}

JAGE_TEST(packs, the_build_reports_head_bytes_per_set_and_the_server_has_none) {
    const jage::test::TempDir tmp("head-report");
    const auto root = make_project(p::join(tmp.path(), "project"));
    const auto runtime = make_runtime(p::join(tmp.path(), "runtime"));
    const auto out = p::join(tmp.path(), "client");
    const auto first = build(root, runtime, out);
    const auto report = first.blocks.json();
    const auto* sets = report.find("sets");
    JAGE_CHECK(sets && !sets->as_object().empty() && report.find("omitted"));
    const auto* size = report.find("head_bytes");
    JAGE_CHECK(size && size->as_int() > 0);
    std::uint64_t total = 0;
    for (const auto& file : first.packs) {
        b::Pack pack;
        std::string error;
        if (!pack.open(p::join(layout(out), file.file), error)) { JAGE_CHECK(false); continue; }
        std::set<std::uint32_t> seen;
        for (const auto& body : pack.entries()) if (const auto* head = pack.head(body)) {
            JAGE_CHECK(head->block != body.block && head->offset < body.offset);
            if (seen.insert(head->block).second) total += pack.block(*head).size;
        }
    }
    JAGE_CHECK(total && size && static_cast<std::uint64_t>(size->as_int()) == total);
    const auto again = build(root, runtime, out);
    JAGE_CHECK(j::write(again.blocks.json()) == j::write(report));
    const auto server = build(root, runtime, p::join(tmp.path(), "server"), {}, true).blocks.json();
    JAGE_CHECK(server.find("head_bytes") && server.find("head_bytes")->as_int() == 0);
}

JAGE_TEST(packs, one_set_keeps_its_heads_together_across_body_blocks) {
    const auto a = loose_bytes(3, 170), bdy = loose_bytes(4, 80), c = loose_bytes(5, 25);
    const auto one = loose_bytes(6, 8), two = loose_bytes(7, 9), shared = loose_bytes(8, 10);
    const b::PackageInput first{jage::core::sha256(one), one, b::Compression::None, nullptr, 4};
    const b::PackageInput last{jage::core::sha256(two), two, b::Compression::None, nullptr, 4};
    const b::PackageInput common{jage::core::sha256(shared), shared, b::Compression::None, nullptr, 5};
    const std::vector<b::PackageInput> inputs{
        {jage::core::sha256(a), a, b::Compression::None, nullptr, 1, 0, &first},
        {jage::core::sha256(bdy), bdy, b::Compression::None, nullptr, 2, 0, &common},
        {jage::core::sha256(c), c, b::Compression::None, nullptr, 3, 0, &last}};
    std::vector<b::PackEntry> entries;
    const auto bytes = b::write_pack(inputs, 4096, nullptr, entries);
    std::string error;
    b::Pack pack;
    const bool opened = pack.open_bytes(bytes, error);
    JAGE_CHECK(opened);
    if (!opened) return;
    const auto* body = pack.find(inputs.front().hash);
    const auto* head = body ? pack.head(*body) : nullptr;
    JAGE_CHECK(head && pack.block(*head).parts.size() == 2);
    if (!head) return;
    const auto block = pack.block(*head);
    const std::uint8_t both[] = {1, 1};
    JAGE_CHECK(block.ranges(both).size() == 1);
    std::vector<std::uint8_t> plain;
    JAGE_CHECK(pack.read(*head, nullptr, plain, error) && plain == one);
    JAGE_CHECK(pack.read(block.parts.back(), nullptr, plain, error) && plain == two);
    JAGE_CHECK(pack.read_packages() == 2);
}

JAGE_TEST(packs, head_offsets_survive_a_split_release_and_the_next_download_keeps_the_old_bodies) {
    using namespace b::detail;
    using Bytes = std::vector<std::uint8_t>;
    struct Release { b::ChunkIndex index; std::vector<Bytes> files; };
    for (const std::size_t body : {4096u, 2048u}) {
        const auto table = body == 4096 ? 12288u : 8192u;
        const BlockLayout layout{4096, 4096, 0, table + b::pack_table_bytes(4, table) + 64};
        std::vector<Bytes> bodies, heads;
        std::vector<BlockSource> sources;
        for (std::uint32_t i = 0; i < 4; ++i) {
            bodies.push_back(loose_bytes(i + 1, body));
            heads.push_back(loose_bytes(i + 5, 64));
            sources.push_back({std::to_string(i), jage::core::sha256(bodies.back()).hex(), body, {{{1}}}, heads.back().size()});
        }
        const auto bake = [&](std::size_t count, const b::ChunkIndex& base) {
            Release out;
            out.index.chunk = layout.chunk;
            const auto prior = previous_order(base, "set");
            const auto order = place_blocks({sources.begin(), sources.begin() + static_cast<std::ptrdiff_t>(count)}, prior, layout);
            for (std::size_t at = 0; at < order.size();) {
                const auto part = order[at].part;
                const auto name = part == 1 ? std::string("set.jagepack") : "set-" + std::to_string(part) + ".jagepack";
                std::vector<b::PackageInput> inputs;
                std::size_t end = at + 1;
                while (end < order.size() && order[end].part == part) ++end;
                PartHeads small(std::span<const Placement>(order).subspan(at, end - at));
                while (at < end) {
                    const auto& row = order[at++];
                    const auto id = row.source;
                    inputs.push_back({jage::core::sha256(bodies[id]), bodies[id], b::Compression::None, nullptr, row.block, row.offset});
                    small.add(inputs.back(), heads[id], sources[id].need.users);
                }
                small.place(layout, false);
                std::vector<b::PackEntry> entries;
                const auto& bytes = out.files.emplace_back(b::write_pack(inputs, layout.chunk, nullptr, entries));
                JAGE_CHECK(bytes.size() <= layout.limit);
                auto& file = out.index.files.emplace_back();
                file.path = name;
                file.cls = "content";
                file.size = bytes.size();
                file.hash = jage::core::sha256(bytes);
                for (std::size_t pos = 0; pos < bytes.size(); pos += 4096)
                    file.chunks.push_back(jage::core::sha256(std::span(bytes).subspan(pos, std::min<std::size_t>(bytes.size() - pos, 4096))));
                for (const auto& entry : entries) for (const auto& src : sources) if (src.hash == entry.hash.hex())
                    out.index.content.push_back({src.path, src.hash, name, entry.size, entry.offset, entry.stored, entry.block});
            }
            return out;
        };
        const auto first = bake(3, {});
        JAGE_CHECK(first.files.size() == 2 && first.files.front().size() == layout.limit);
        auto high = first.index;
        for (auto& ref : high.content) ref.offset = table;
        const auto compact = bake(1, high);
        JAGE_CHECK(compact.files.size() == 1 && compact.files.front().size() <= layout.limit);
        JAGE_CHECK(compact.index.content.size() == 1 && compact.index.content.front().offset == b::package_offset(64, body, layout.page, layout.align_from));
        JAGE_CHECK(bake(1, compact.index).files == compact.files);
        const auto same = bake(3, first.index);
        JAGE_CHECK(same.files == first.files);
        const auto more = bake(4, first.index);
        JAGE_CHECK(more.files.size() == (body == 4096 ? 2u : 3u));
        JAGE_CHECK(bake(4, more.index).files == more.files);
        if (first.files.size() != 2 || more.files.size() < 2) continue;
        JAGE_CHECK(first.files[0] == more.files[0]);
        if (body == 2048) JAGE_CHECK(first.files[1] == more.files[1]);
        JAGE_CHECK(first.files[1].size() >= 64 && more.files[1].size() >= 64 &&
                   std::equal(first.files[1].begin(), first.files[1].begin() + 64, more.files[1].begin()));
        const auto old = previous_order(first.index, "set"), kept = previous_order(more.index, "set");
        for (const auto& [name, slot] : old) {
            const auto it = kept.find(name);
            JAGE_CHECK(it != kept.end() && it->second.part == slot.part && it->second.block == slot.block && it->second.offset == slot.offset);
        }
        b::PatchReport patch;
        std::string error;
        JAGE_CHECK(b::estimate_patch(first.index, more.index, {}, {}, patch, error));
        // With padding: a head page, the new body and the table. Without it: only the new part.
        JAGE_CHECK(patch.download == (body == 4096 ? 4096 + 4096 + 352 : 4096 + 224));
        JAGE_CHECK(patch.files.size() == 1 && patch.files.front().changed_chunks == (body == 4096 ? 3u : 2u));
    }
}

JAGE_TEST(packs, two_alternating_head_blocks_stay_cached_beside_older_blocks) {
    b::detail::HeadCache<std::uint32_t> cache;
    std::map<std::uint32_t, unsigned> reads;
    const auto ask = [&](std::uint32_t block) {
        if (auto hit = cache.find({0, block})) {
            JAGE_CHECK(*hit == block);
            return;
        }
        ++reads[block];
        cache.keep({0, block}, std::make_shared<std::uint32_t>(block));
    };
    for (auto id : {5u, 6u, 7u, 8u, 1u, 2u, 1u, 2u, 1u, 2u}) ask(id);
    JAGE_CHECK(reads[1] == 1 && reads[2] == 1);
    ask(7);
    ask(3);
    ask(7);
    ask(8);
    JAGE_CHECK(reads[7] == 1 && reads[8] == 2);
    JAGE_CHECK(!cache.find({1, 7}));
}

namespace {
struct MountedLevels final : p::MountedTree {
    std::vector<std::uint8_t> data;
    b::Pack pack;
    b::PackKey key{};
    mutable std::atomic<unsigned> ranges{0};

    bool read(std::string_view, std::vector<std::uint8_t>& out) const override {
        std::string error;
        return pack.read(pack.entries().front(), &key, out, error);
    }
    bool read_range(std::string_view, std::uint64_t at, std::size_t count, std::vector<std::uint8_t>& out, std::string& error) const override {
        ++ranges;
        return pack.read_range(pack.entries().front(), &key, at, count, out, error);
    }
    void read_heads(std::span<Head> paths) const override {
        std::string error;
        const auto* part = pack.head(pack.entries().front());
        for (auto& path : paths) if (part) (void)pack.read(*part, &key, path.bytes, error);
    }
    bool list(std::string_view, std::vector<p::FileInfo>&) const override { return false; }
    bool stat(std::string_view, p::FileInfo& info) const override { info.size = pack.entries().front().size; return true; }
};

void mounted_levels(b::Compression compression, bool sealed) {
    namespace a = jage::assets;
    namespace rn = jage::renderer;
    auto device = jage::test::try_create_native_device("mounted-levels", true);
    if (!jage::test::require_graphics_device(device, "texture levels from a pack")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*device);
    std::string error;
    const bool ready = renderer.init(error);
    JAGE_CHECK(ready);
    if (!ready) return;
    const jage::test::TempDir tmp("texture-source");
    const auto root = p::join(tmp.path(), "content");
    auto tree = std::make_shared<MountedLevels>();
    a::TextureBlob image;
    image.format = jage::rhi::Format::RGBA8Unorm;
    image.width = image.height = 256;
    for (std::uint32_t n = image.width; n; n /= 2)
        image.mips.push_back({n, n, std::vector<std::uint8_t>(n * n * 4, std::uint8_t{63})});
    const auto body = a::serialize_texture(image), small = a::texture_head(image);
    const b::PackageInput first{jage::core::sha256(small), small, b::Compression::None, nullptr, 1};
    const b::PackageInput input{jage::core::sha256(body), body, compression, nullptr, 2, 0, &first};
    std::vector<b::PackEntry> entries;
    tree->data = b::write_pack({&input, 1}, b::kVerifyChunk, sealed ? &tree->key : nullptr, entries);
    const bool opened = tree->pack.open_bytes(tree->data, error);
    JAGE_CHECK(opened && tree->pack.entries().size() == 1);
    if (!opened || tree->pack.entries().empty()) return;
    const auto& entry = tree->pack.entries().front();
    JAGE_CHECK(entry.compression == compression && entry.encrypted == sealed);
    const auto folders = [] {
        std::set<std::string> paths;
        std::vector<p::FileInfo> files;
        if (p::list_directory(p::process_temp_path(), files))
            for (const auto& file : files) if (file.directory && file.name.starts_with("mips-")) paths.insert(file.name);
        return paths;
    };
    const auto before = folders();
    p::mount(root, tree);
    a::TextureHead head;
    a::TextureBlob tail;
    const bool found = rn::HeadReads::texture(p::join(root, "colour"), head, tail);
    JAGE_CHECK(found && head.local.empty() && tail.width == 4);
    if (!found) { p::unmount(root); return; }
    auto& store = renderer.textures();
    const std::string key = "colour";
    const auto source = std::make_shared<const a::TextureHead>(head);
    const auto index = store.add_derived(key, tail);
    store.attach_head(key, std::move(head));
    renderer.submit_texture_uploads();
    JAGE_CHECK(index && !store.head_whole(key) && store.add_alias("second", key));
    const std::pair<std::string, std::string> use{key, key};
    store.want_head_detail({&use, 1}, 1, true, false);
    for (const jage::test::HangDeadline limit; !store.head_whole(key) && limit.open();) {
        (void)store.load_details(renderer.loader_threads());
        store.end_hand_over();
        p::sleep_ns(200'000);
    }
    JAGE_CHECK(store.mip_count(key) == 9 && store.mip_count("second") == 9 && tree->ranges == 1);
    const auto apply = [&](std::uint32_t skip) {
        store.stage_mip_limit(skip);
        store.wait_mip_limit();
        JAGE_CHECK(store.mip_limit_read());
        renderer.submit_texture_uploads();
        store.wait_mip_limit();
        JAGE_CHECK(store.mip_limit_ready());
        return store.commit_mip_limit();
    };
    JAGE_CHECK(apply(2) == 1 && store.mip_count("second") == 7);
    JAGE_CHECK(store.add_derived("at-limit", image, source) && store.mip_count("at-limit") == 7);
    renderer.submit_texture_uploads();
    JAGE_CHECK(apply(0) == 2 && store.find(key) == index && store.mip_count(key) == 9 && tree->ranges == 3);
    JAGE_CHECK(store.mip_count("at-limit") == 9 && store.remove("at-limit"));
    store.wait_mip_writes();
    const auto stats = store.mip_limit_stats();
    JAGE_CHECK(stats.spilled_bytes == 0 && stats.read_back_bytes == 0 && folders() == before);
    if (!sealed && compression == b::Compression::None) {
        JAGE_CHECK(apply(1) == 1);
        tree->data[static_cast<std::size_t>(entry.offset) + 256] ^= 1;
        std::vector<std::uint8_t> copy;
        const auto read = tree->pack.read_bytes();
        JAGE_CHECK(tree->pack.read_range(entry, nullptr, b::kVerifyChunk * 2 - 3, 10, copy, error));
        JAGE_CHECK(copy.size() == 10 && tree->pack.read_bytes() - read == 2 * b::kVerifyChunk);
        JAGE_CHECK(!tree->pack.read_range(entry, nullptr, 250, 10, copy, error) && copy.empty() && error.find("chunk ") != std::string::npos);
    } else {
        JAGE_CHECK(apply(1) == 1);
        p::unmount(root);
    }
    struct Messages {
        unsigned warnings = 0;
        bool named = false;
        static void receive(const jage::core::Diagnostic& d, void* context) {
            if (d.severity != jage::core::Severity::Warning || d.message.find("texture colour") == std::string_view::npos) return;
            auto& seen = *static_cast<Messages*>(context);
            ++seen.warnings;
            seen.named = d.message.find("chunk ") != std::string_view::npos || d.message.find("mount changed") != std::string_view::npos;
        }
    } seen;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink(&Messages::receive, &seen);
    JAGE_CHECK(apply(0) == 0 && store.mip_count(key) == 8);
    const auto attempts = tree->ranges.load();
    JAGE_CHECK(apply(0) == 0 && tree->ranges == attempts && store.find(key) == index);
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(seen.warnings == 1 && seen.named);
    if (!sealed && compression == b::Compression::None) p::unmount(root);
}
}  // namespace

JAGE_TEST(packs, plain_texture_levels_verify_the_copied_pages_and_write_nothing) {
    mounted_levels(b::Compression::None, false);
}

JAGE_TEST(packs, deflated_texture_levels_return_without_spilling) {
    mounted_levels(b::Compression::Deflate, false);
}

JAGE_TEST(packs, sealed_texture_levels_return_without_spilling) {
    mounted_levels(b::Compression::None, true);
}

JAGE_TEST(packs, a_camera_can_raise_240_packed_textures_together) {
    namespace a = jage::assets;
    namespace rn = jage::renderer;
    auto device = jage::test::try_create_native_device("camera-levels", true);
    if (!jage::test::require_graphics_device(device, "camera levels")) return;
    const jage::jobs::ScopedStart jobs;
    rn::Renderer renderer(*device);
    std::string error, measure;
    const bool ready = renderer.init(error);
    JAGE_CHECK(ready);
    if (!ready) return;
    const bool paced = p::get_env("JAGE_MIP_BURST", measure) && measure == "1";
    constexpr unsigned count = 240;
    std::vector<std::vector<std::uint8_t>> bodies(count), tails(count);
    std::vector<b::PackageInput> inputs(count), heads(count);
    std::uint64_t budget = 0;
    for (unsigned i = 0; i < count; ++i) {
        a::TextureBlob image;
        image.width = image.height = (i < 30 ? 2u : 1u) * (paced ? 512u : 32u);
        for (auto n = image.width; n; n /= 2) {
            image.mips.push_back({n, n, std::vector<std::uint8_t>(4 * n * n, static_cast<std::uint8_t>(i + 1))});
            budget += image.mips.back().bytes.size();
        }
        bodies[i] = a::serialize_texture(image);
        tails[i] = a::texture_head(image);
        heads[i] = {jage::core::sha256(tails[i]), tails[i], b::Compression::None, nullptr, count + 1};
        inputs[i] = {jage::core::sha256(bodies[i]), bodies[i], b::Compression::None, nullptr, i + 1, 0, &heads[i]};
    }
    const jage::test::TempDir tmp("mip-gallery");
    const auto path = p::join(tmp.path(), "gallery.jagepack");
    std::vector<b::PackEntry> entries;
    const bool written = p::write_file(path, b::write_pack(inputs, b::kVerifyChunk, nullptr, entries));
    bodies.clear();
    tails.clear();
    auto pack = std::make_shared<b::Pack>();
    const bool opened = written && pack->open(path, error);
    JAGE_CHECK(opened && pack->entries().size() == count);
    if (!opened || pack->entries().size() != count) return;
    auto& store = renderer.textures();
    auto reads = std::make_shared<std::atomic<unsigned>>(0);
    std::vector<rn::TextureStore::MipDemand> demands;
    const auto baseline = device->memory_totals().texture_bytes;
    std::uint64_t physical = 0;
    for (const auto& entry : pack->entries()) {
        const auto* part = pack->head(entry);
        std::vector<std::uint8_t> bytes;
        a::TextureHead head;
        a::TextureBlob tail;
        const bool ok = part && pack->read(*part, nullptr, bytes, error) && a::read_texture_head(bytes, head, tail);
        JAGE_CHECK(ok);
        if (!ok) return;
        head.read = [pack, reads, row = &entry](std::uint64_t offset, std::size_t length, auto& data, auto& why) {
            ++*reads;
            return pack->read_range(*row, nullptr, offset, length, data, why);
        };
        const std::string key = "tile/" + std::to_string(demands.size());
        const auto index = store.add_derived(key, tail);
        JAGE_CHECK(index != 0);
        demands.push_back({index, head.width});
        store.attach_head(key, std::move(head));
    }
    renderer.submit_texture_uploads();
    device->wait_idle();
    const auto before = jage::core::frame_load_waits().count;
    const auto tails_live = device->memory_totals().texture_bytes;
    const auto tail_cost = tails_live - std::min(tails_live, baseline);
    const auto written_before = store.mip_limit_stats().spilled_bytes;
    const auto start = p::monotonic_ns();
    std::int64_t worst = 0;
    std::uint64_t peak = 0, retired = 0, staging = 0, charged = 0, overhead = 0;
    unsigned frames = 0, together = 0;
    for (const jage::test::HangDeadline limit; frames < 2400u && limit.open();) {
        const auto begin = p::monotonic_ns();
        device->begin_frame();
        {
            jage::core::FrameThread frame("camera levels");
            store.stream_mips(demands, budget, 0);
            renderer.submit_texture_uploads();
        }
        device->end_frame();
        ++frames;
        worst = std::max(worst, p::monotonic_ns() - begin);
        const auto stats = store.streaming_stats();
        together = std::max(together, stats.rebound);
        auto* uploads = renderer.loader_threads().uploads();
        const auto ring = uploads ? uploads->stats().staging : store.region_stats().buffer_bytes;
        const auto totals = device->memory_totals();
        const auto gone = totals.deferred_bytes;
        const auto live = totals.texture_bytes - std::min(baseline, totals.texture_bytes);
        physical = std::max(physical, live + ring + gone);
        const auto payload = stats.resident_bytes + stats.reserved_bytes;
        overhead = std::max(overhead, ring + gone);
        JAGE_CHECK(stats.resident_bytes <= budget && stats.reserved_bytes <= budget);
        JAGE_CHECK(payload <= budget + count * 84);
        if (frames == 1) JAGE_CHECK(stats.reserved_bytes > 0 && stats.resident_bytes == count * 84);
        if (peak < payload + gone + ring) {
            peak = payload + gone + ring;
            charged = payload;
            staging = ring;
            retired = gone;
        }
        if (!stats.pending) break;
        if (!paced) p::sleep_ns(400'000);
        else {
            const auto left = begin + 1'000'000'000 / 60 - p::monotonic_ns();
            if (left > 0) p::sleep_ns(left);
        }
    }
    const auto elapsed = p::monotonic_ns() - start;
    const auto waits = jage::core::frame_load_waits().count - before;
    const auto writes = store.mip_limit_stats().spilled_bytes - written_before;
    std::printf("    240 textures, %u frames, %.3f ms, worst %.3f ms, %u reads, %u together, %llu bytes written, %llu frame waits\n",
                frames, static_cast<double>(elapsed) / 1e6, static_cast<double>(worst) / 1e6, reads->load(), together,
                static_cast<unsigned long long>(writes), static_cast<unsigned long long>(waits));
    std::printf("    peak %llu bytes = %llu charged + %llu staging + %llu deferred\n", static_cast<unsigned long long>(peak),
                static_cast<unsigned long long>(charged), static_cast<unsigned long long>(staging), static_cast<unsigned long long>(retired));
    std::printf("    peak live texture allocations above baseline with staging and deferred bytes %llu\n", static_cast<unsigned long long>(physical));
    const auto whole_live = device->memory_totals().texture_bytes;
    const auto whole_cost = whole_live - std::min(whole_live, baseline);
    const auto bound = tail_cost + whole_cost + overhead;
    std::printf("    allocation bound %llu bytes, tails %llu, full %llu, peak staging plus deferred %llu\n",
                static_cast<unsigned long long>(bound), static_cast<unsigned long long>(tail_cost),
                static_cast<unsigned long long>(whole_cost), static_cast<unsigned long long>(overhead));
    JAGE_CHECK(physical <= bound && tail_cost && whole_cost);
    JAGE_CHECK(store.streaming_stats().resident_bytes == budget && !store.streaming_stats().pending);
    JAGE_CHECK(reads->load() == count && together > 1 && !writes && !waits);
    device->wait_idle();
}

// Auto scan across every project template (game, 2d, coop) and tests/testgame decides cleanly with no false doubt.
JAGE_TEST(texture, textures_by_path_auto_scans_templates_and_testgame_cleanly) {
    const auto check_root = [](const char* label, const std::string& folder, bool expected_decided) {
        jage::scene::Project proj;
        std::string err;
        (void)proj.open(folder, err);
        jage::assets::Database db(folder);
        (void)db.open();
        jage::scene::LeftOutFiles left_out;
        const b::TexturesByPathScan scan = b::scan_textures_by_path(folder, proj, db, left_out);
        std::printf("    auto[%s]: decided=%d finding=\"%s\" literals=%zu\n", label, scan.decided ? 1 : 0, scan.finding.c_str(), scan.literal_textures.size());
        for (const auto& [path, why] : scan.literal_textures)
            std::printf("      literal: %s (%s)\n", path.c_str(), why.c_str());
        JAGE_CHECK(scan.decided == expected_decided);
    };
    for (const char* tmpl : {"game", "2d", "coop"}) {
        check_root(tmpl, p::join(JAGE_TEMPLATES_DIR, tmpl), true);
    }
    check_root("portrait", p::join(JAGE_TEMPLATES_DIR, "../engine/player/tests/fixtures/portrait"), true);
    check_root("testgame/project", p::join(JAGE_TESTGAME_DIR, "project"), true);
    check_root("testgame/csharp", p::join(JAGE_TESTGAME_DIR, "csharp"), true);
    check_root("testgame/cpp", p::join(JAGE_TESTGAME_DIR, "cpp"), true);
    check_root("testgame/probes", p::join(JAGE_TESTGAME_DIR, "probes"), true);
}

JAGE_TEST(texture, textures_by_path_text_output_names_omitted_count_and_paths) {
    const jage::test::TempDir tmp("build-tbp-text", false);
    const b::BuildOptions o = out_build(tmp.path(), p::join(tmp.path(), "out"));
    JAGE_CHECK(p::create_directories(p::join(o.project, "assets/textures")));
    JAGE_CHECK(p::create_directories(p::join(o.project, "assets/materials")));
    jage::assets::Image img;
    img.width = img.height = 64;
    img.pixels.assign(64u * 64u * 4u, 128);
    JAGE_CHECK(p::write_file(p::join(o.project, "assets/textures/base.png"), jage::assets::encode_png(img)));
    JAGE_CHECK(p::write_file(p::join(o.project, "assets/textures/normal_only.png"), jage::assets::encode_png(img)));
    JAGE_CHECK(p::write_file(p::join(o.project, "assets/textures/height_unused.png"), jage::assets::encode_png(img)));
    jage::renderer::MaterialAsset mat;
    mat.shader = "Lit";
    mat.textures["_BaseMap"] = "textures/base.png";
    mat.textures["_BumpMap"] = "textures/normal_only.png";
    mat.textures["_ParallaxMap"] = "textures/height_unused.png";
    JAGE_CHECK(p::write_text(p::join(o.project, "assets/materials/m.material.json"), j::write(mat.to_json())));
    {
        jage::assets::Database db(o.project);
        JAGE_CHECK(db.open());
        db.scan();
        j::Value v;
        j::ParseError pe;
        JAGE_CHECK(j::parse("{\"role\":\"normal\"}", v, pe));
        if (const jage::assets::ManifestEntry* e = db.manifest().find_path("textures/normal_only.png"))
            if (jage::assets::ManifestEntry* m = db.manifest().find(e->id)) m->settings = std::move(v);
        JAGE_CHECK(db.save());
        db.scan();
        JAGE_CHECK(db.save());
        const auto mrec = db.find_path("materials/m.material.json");
        JAGE_CHECK(mrec != nullptr);
        if (mrec != nullptr) {
            jage::scene::Document doc;
            char hex[24];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(mrec->id.value));
            j::Object mr;
            mr.emplace_back("material", j::Value(std::string(hex)));
            doc.create("renderer", jage::scene::LocalId{}).components["MeshRenderer"] = j::Value(std::move(mr));
            std::vector<jage::scene::Issue> issues;
            JAGE_CHECK(doc.save(p::join(o.project, "scenes/main"), issues));
        }
    }
    p::ProcessResult ran;
    const std::vector<std::string_view> args{"build", o.project, "--platform", o.platform, "--out", o.out, "--runtime", o.runtime, "--profile", "desktop"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, ran) && ran.exit_code == 0);
    if (const std::size_t at = ran.stdout_text.find("textures by path omitted"); at != std::string::npos) {
        const std::size_t nl = ran.stdout_text.find('\n', at);
        std::printf("    %s\n", ran.stdout_text.substr(at, nl == std::string::npos ? std::string::npos : nl - at).c_str());
    }
    JAGE_CHECK(ran.stdout_text.find("textures by path omitted (2):") != std::string::npos);
    JAGE_CHECK(ran.stdout_text.find("assets/textures/normal_only.png") != std::string::npos);
    JAGE_CHECK(ran.stdout_text.find("assets/textures/height_unused.png") != std::string::npos);
}

// MSBuild scanning (r3): Directory.Build.targets above project, '>' inside Condition quotes, HintPath attribute,
// project-folder-relative item resolution in imported props, and Compile items inside skipped cache/obj folders.
JAGE_TEST(texture, textures_by_path_auto_r3_msbuild_above_quotes_hintpath_and_skipped_folders) {
    const auto make_game = [](const std::string& game_dir) -> bool {
        std::string err;
        if (!jage::scene::Project::create(game_dir, "MsbGame", err)) return false;
        if (!jage::platform::create_directories(jage::platform::join(game_dir, "assets/textures")) ||
            !jage::platform::create_directories(jage::platform::join(game_dir, "assets/materials")) ||
            !jage::platform::create_directories(jage::platform::join(game_dir, "source")))
            return false;
        jage::assets::Image img; img.width = img.height = 64; img.pixels.assign(64u * 64u * 4u, 128);
        if (!jage::platform::write_file(jage::platform::join(game_dir, "assets/textures/a_n.png"), jage::assets::encode_png(img))) return false;
        jage::renderer::MaterialAsset m;
        m.shader = "Lit";
        m.textures["_BumpMap"] = "textures/a_n.png";
        if (!jage::platform::write_text(jage::platform::join(game_dir, "assets/materials/m.material.json"), jage::core::json::write(m.to_json()))) return false;
        jage::assets::Database db(game_dir);
        if (!db.open()) return false;
        db.scan();
        jage::core::json::Value sv;
        jage::core::json::ParseError pe;
        if (!jage::core::json::parse("{\"role\": \"normal\"}", sv, pe)) return false;
        if (const jage::assets::ManifestEntry* e = db.manifest().find_path("textures/a_n.png"))
            if (jage::assets::ManifestEntry* me = db.manifest().find(e->id)) me->settings = std::move(sv);
        if (!db.save()) return false;
        db.scan();
        if (!db.save()) return false;
        const auto mrec = db.find_path("materials/m.material.json");
        if (mrec == nullptr) return false;
        jage::scene::Document doc;
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(mrec->id.value));
        jage::core::json::Object mr;
        mr.emplace_back("material", jage::core::json::Value(std::string(hex)));
        doc.create("renderer", jage::scene::LocalId{}).components["MeshRenderer"] = jage::core::json::Value(std::move(mr));
        std::vector<jage::scene::Issue> issues;
        return doc.save(jage::platform::join(game_dir, "scenes/main"), issues);
    };

    const auto scan_game = [](const std::string& game_dir) {
        jage::scene::Project proj;
        std::string err;
        (void)proj.open(game_dir, err);
        jage::assets::Database db(game_dir);
        (void)db.open();
        jage::scene::LeftOutFiles left_out;
        return jage::build::scan_textures_by_path(game_dir, proj, db, left_out);
    };

    // 1) Directory.Build.targets above project root with Compile $(MSBuildThisFileDirectory)shared/**/*.cs
    {
        const jage::test::TempDir top("tbp-r3-above", false);
        const std::string game_dir = jage::platform::join(top.path(), "game");
        JAGE_CHECK(make_game(game_dir));
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "source/Game.csproj"),
                                              "<Project Sdk=\"Microsoft.NET.Sdk\"><PropertyGroup><AssemblyName>Game</AssemblyName></PropertyGroup></Project>\n"));
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(top.path(), "Directory.Build.targets"),
                                              "<Project><ItemGroup><Compile Include=\"$(MSBuildThisFileDirectory)shared/**/*.cs\"/></ItemGroup></Project>\n"));
        const jage::build::TexturesByPathScan sc = scan_game(game_dir);
        std::printf("    msb[above]: decided=%d finding=\"%s\"\n", sc.decided ? 1 : 0, sc.finding.c_str());
        JAGE_CHECK(!sc.decided && sc.finding.find("not decided") != std::string::npos);
    }

    // 2) '>' inside quoted Condition attribute before Include on ProjectReference
    {
        const jage::test::TempDir top("tbp-r3-gt", false);
        const std::string game_dir = jage::platform::join(top.path(), "game");
        JAGE_CHECK(make_game(game_dir));
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "source/Game.csproj"),
                                              "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                                              "  <ItemGroup><ProjectReference Condition=\"$(Tier) > 1\" Include=\"../../shared/Shared.csproj\"/></ItemGroup>\n"
                                              "</Project>\n"));
        const jage::build::TexturesByPathScan sc = scan_game(game_dir);
        std::printf("    msb[gt-in-attr]: decided=%d finding=\"%s\"\n", sc.decided ? 1 : 0, sc.finding.c_str());
        JAGE_CHECK(!sc.decided && sc.finding.find("not decided") != std::string::npos);
    }

    // 3) Reference with HintPath as an XML attribute
    {
        const jage::test::TempDir top("tbp-r3-hintattr", false);
        const std::string game_dir = jage::platform::join(top.path(), "game");
        JAGE_CHECK(make_game(game_dir));
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "source/Game.csproj"),
                                              "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                                              "  <ItemGroup><Reference Include=\"SkinLib\" HintPath=\"../libs/SkinLib.dll\"/></ItemGroup>\n"
                                              "</Project>\n"));
        const jage::build::TexturesByPathScan sc = scan_game(game_dir);
        std::printf("    msb[hint-attr]: decided=%d finding=\"%s\"\n", sc.decided ? 1 : 0, sc.finding.c_str());
        JAGE_CHECK(!sc.decided && sc.finding.find("not decided") != std::string::npos);
    }

    // 4) Compile inside skipped cache/ folder and props item resolved relative to project dir
    {
        const jage::test::TempDir top("tbp-r3-skipdir", false);
        const std::string game_dir = jage::platform::join(top.path(), "game");
        JAGE_CHECK(make_game(game_dir));
        JAGE_CHECK(jage::platform::create_directories(jage::platform::join(game_dir, "cache/gen")));
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "cache/gen/Gen.cs"), "public class Gen {}\n"));
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "source/Game.csproj"),
                                              "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                                              "  <ItemGroup><Compile Include=\"../cache/gen/Gen.cs\"/></ItemGroup>\n"
                                              "</Project>\n"));
        const jage::build::TexturesByPathScan sc1 = scan_game(game_dir);
        std::printf("    msb[cache-compile]: decided=%d finding=\"%s\"\n", sc1.decided ? 1 : 0, sc1.finding.c_str());
        JAGE_CHECK(!sc1.decided && sc1.finding.find("not decided") != std::string::npos);

        // Imported props file in source/sub/deep/extra.props: MSBuild resolves Compile relative to source/ (project dir), not extra.props's folder!
        JAGE_CHECK(jage::platform::create_directories(jage::platform::join(game_dir, "source/sub/deep")));
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "source/sub/deep/extra.props"),
                                              "<Project><ItemGroup><Compile Include=\"../../outside.cs\"/></ItemGroup></Project>\n"));
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(game_dir, "source/Game.csproj"),
                                              "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                                              "  <Import Project=\"sub/deep/extra.props\"/>\n"
                                              "</Project>\n"));
        const jage::build::TexturesByPathScan sc2 = scan_game(game_dir);
        std::printf("    msb[props-projdir]: decided=%d finding=\"%s\"\n", sc2.decided ? 1 : 0, sc2.finding.c_str());
        JAGE_CHECK(!sc2.decided && sc2.finding.find("not decided") != std::string::npos);
    }

}
