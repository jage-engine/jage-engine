#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/load_recording.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/sprite_build.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/json.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/test/timing.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/held_import.hpp"
#include "jage/test/test.hpp"
#include "server_fixture.hpp"

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
struct TempProject {
    jage::test::TempDir dir;
    std::string root;
    explicit TempProject(const char* tag) : dir(std::string("assets-") + tag, false), root(dir.path()) {
        (void)p::create_directories(p::join(root, "assets"));
        (void)p::write_text(p::join(root, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"test\"}\n");
    }
    bool write(const std::string& rel, std::string_view text) const { return p::create_directories(std::string(p::parent_path(p::join(p::join(root, "assets"), rel)))) && p::write_text(p::join(p::join(root, "assets"), rel), text); }
    [[nodiscard]] std::string file(const std::string& rel) const { return p::join(p::join(root, "assets"), rel); }
};
// Sets a source's stamp and returns it as a stat and a listing both read it back, -1 when they differ or fail.
std::int64_t force_stamp(const std::string& file, std::int64_t ns) {
    if (!p::set_modified_time(file, ns)) return -1;
    p::FileInfo st;
    std::vector<p::FileInfo> listed;
    if (!p::stat(file, st) || !p::list_directory(std::string(p::parent_path(file)), listed)) return -1;
    for (const p::FileInfo& f : listed) if (f.name == p::file_name(file)) return f.modified_ns == st.modified_ns && f.size == st.size ? st.modified_ns : -1;
    return -1;
}
// Whole seconds: one hour ahead of the wall clock cannot settle, one day back settles at the first read.
std::int64_t stamp_ahead() { return (p::wall_ns() / 1'000'000'000 + 3600) * 1'000'000'000; }
std::int64_t stamp_back() { return (p::wall_ns() / 1'000'000'000 - 86400) * 1'000'000'000; }
// The saved index as an older binary leaves it: version 1, no settled marks.
bool make_version_1(const std::string& root) {
    const std::string file = p::join(root, "cache/index.json");
    std::string text;
    jage::core::json::Value v;
    jage::core::json::ParseError err;
    if (!p::read_text(file, text) || !jage::core::json::parse(text, v, err)) return false;
    for (auto& [k, val] : v.as_object()) {
        if (k == "version") val = jage::core::json::Value(1);
        if (k == "records") for (jage::core::json::Value& r : val.as_array()) std::erase_if(r.as_object(), [](const auto& f) { return f.first == "settled"; });
    }
    return p::write_text(file, jage::core::json::write(v));
}
// The record of `path` in the saved index; null when it holds none.
const jage::core::json::Value* index_record(const jage::core::json::Value& index, std::string_view path) {
    const jage::core::json::Value* records = index.find("records");
    if (records == nullptr) return nullptr;
    for (const jage::core::json::Value& r : records->as_array()) if (const auto* x = r.find("path"); x != nullptr && x->as_string() == path) return &r;
    return nullptr;
}
bool read_index(const std::string& root, jage::core::json::Value& out) {
    std::string text;
    jage::core::json::ParseError err;
    return p::read_text(p::join(root, "cache/index.json"), text) && jage::core::json::parse(text, out, err);
}
bool index_settled(const std::string& root, std::string_view path) {
    jage::core::json::Value index;
    if (!read_index(root, index)) return false;
    const jage::core::json::Value* r = index_record(index, path);
    const jage::core::json::Value* settled = r != nullptr ? r->find("settled") : nullptr;
    return settled != nullptr && settled->as_bool();
}
// A built game's content as a read-only tree: files by path, folders from their names.
struct PackTree final : p::MountedTree {
    mutable std::atomic<unsigned> intermediate_lists{0}, intermediate_stats{0};
    std::map<std::string, std::vector<std::uint8_t>> files;
    bool read(std::string_view r, std::vector<std::uint8_t>& out) const override {
        const auto it = files.find(std::string(r));
        if (it == files.end()) return false;
        out = it->second;
        return true;
    }
    bool stat(std::string_view r, p::FileInfo& out) const override {
        if (r.starts_with("cache/intermediate/")) ++intermediate_stats;
        out = p::FileInfo{};
        out.name = std::string(p::file_name(r));
        if (const auto it = files.find(std::string(r)); it != files.end()) { out.size = it->second.size(); return true; }
        const std::string prefix = r.empty() ? std::string() : std::string(r) + "/";
        for (const auto& f : files) if (f.first.starts_with(prefix)) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view r, std::vector<p::FileInfo>& out) const override {
        if (r.starts_with("cache/intermediate/")) ++intermediate_lists;
        out.clear();
        const std::string prefix = r.empty() ? std::string() : std::string(r) + "/";
        std::set<std::string> names;
        for (const auto& f : files) {
            if (!f.first.starts_with(prefix)) continue;
            const std::string rest = f.first.substr(prefix.size());
            const std::size_t slash = rest.find('/');
            const std::string name = rest.substr(0, slash);
            if (!names.insert(name).second) continue;
            p::FileInfo fi;
            fi.name = name;
            fi.directory = slash != std::string::npos;
            if (!fi.directory) fi.size = f.second.size();
            out.push_back(std::move(fi));
        }
        return true;
    }
};
// A project mounted read-only as a build ships it: its index records carry "modified": 0 and no settled mark.
std::shared_ptr<PackTree> built_project(std::string_view doc) {
    auto tree = std::make_shared<PackTree>();
    const std::vector<std::uint8_t> bytes(doc.begin(), doc.end());
    tree->files["assets/docs/a.json"] = bytes;
    const std::string manifest = R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "docs/a.json", "licence": "proprietary"}]})";
    tree->files["assets.manifest.json"] = std::vector<std::uint8_t>(manifest.begin(), manifest.end());
    const a::Importer* imp = a::importer_for("docs/a.json");
    const std::string index = std::string(R"({"version": 1, "records": [{"id": "00000000000000a1", "path": "docs/a.json", "hash": ")") + jage::core::sha256(bytes).hex() +
        R"(", "size": )" + std::to_string(bytes.size()) + R"(, "modified": 0, "importer_version": )" + std::to_string(imp != nullptr ? imp->version : 1) +
        R"(, "kind": "document", "intermediate_dir": "", "files": [], "imported": true, "subassets": []}]})";
    tree->files["cache/index.json"] = std::vector<std::uint8_t>(index.begin(), index.end());
    return tree;
}
}  // namespace

JAGE_TEST(sha, known_vectors) {
    JAGE_CHECK(jage::core::sha256("abc").hex() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    JAGE_CHECK(jage::core::sha256("").hex() == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string million(1000000, 'a');
    JAGE_CHECK(jage::core::sha256(million).hex() == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    jage::core::Sha256Stream s;
    s.update("ab");
    s.update("c");
    JAGE_CHECK(s.finish().hex() == jage::core::sha256("abc").hex());
    // RFC 4231 cases 1, 2 and 6 (a key longer than the block is hashed first)
    JAGE_CHECK(jage::core::hmac_sha256(std::string(20, '\x0b'), "Hi There").hex() == "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    JAGE_CHECK(jage::core::hmac_sha256("Jefe", "what do ya want for nothing?").hex() == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    JAGE_CHECK(jage::core::hmac_sha256(std::string(131, '\xaa'), "Test Using Larger Than Block-Size Key - Hash Key First").hex() == "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    const std::uint8_t x[] = {1, 2, 3}, y[] = {1, 2, 4};
    JAGE_CHECK(jage::core::constant_time_equal(x, x) && !jage::core::constant_time_equal(x, y) && !jage::core::constant_time_equal(std::span<const std::uint8_t>(x, 2), x));
}

JAGE_TEST(ids, random_parse_and_deterministic_subassets) {
    const a::AssetId id = a::AssetId::random();
    JAGE_CHECK(id.valid() && a::AssetId::parse(id.str()) == id && id.str().size() == 16);
    JAGE_CHECK(!a::AssetId::parse("nope").valid());
    const a::AssetId s1 = a::AssetId::sub(id, "walk"), s2 = a::AssetId::sub(id, "walk"), s3 = a::AssetId::sub(id, "run");
    JAGE_CHECK(s1 == s2 && !(s1 == s3) && !(s1 == id));
    // random and sub-asset generators never land in the reserved script-local id range (0x53464C...)
    for (int i = 0; i < 50000; ++i) JAGE_CHECK(!jage::core::is_script_local_id(a::AssetId::random().value));
    const a::AssetId parent{1};
    const std::uint64_t raw_collision = jage::core::hash_combine(jage::core::fnv1a64(parent.str()), jage::core::fnv1a64("sub-9079542"));
    JAGE_CHECK(jage::core::is_script_local_id(raw_collision));
    const a::AssetId avoided = a::AssetId::sub(parent, "sub-9079542");
    JAGE_CHECK(avoided.valid() && !jage::core::is_script_local_id(avoided.value) && avoided == a::AssetId::sub(parent, "sub-9079542"));
    // script-local primary and submesh keys are exact-packed and strictly disjoint for ordinals up to 2^28 - 1 and parts 1..1023
    std::set<std::uint64_t> seen_local;
    for (std::uint64_t ord = 1; ord <= 2000; ++ord) {
        const std::uint64_t mid = jage::core::script_local_id(ord);
        JAGE_CHECK(jage::core::is_script_local_id(mid) && jage::core::script_local_ordinal(mid) == ord && seen_local.insert(mid).second);
        for (std::uint32_t part = 1; part <= 8; ++part) {
            const std::uint64_t sub = jage::core::script_local_submesh_id(mid, part);
            JAGE_CHECK(jage::core::is_script_local_id(sub) && jage::core::script_local_ordinal(sub) == ord && seen_local.insert(sub).second);
        }
    }
    const std::uint64_t max_mesh = jage::core::script_local_id(jage::core::kScriptLocalSubMaxOrdinal);
    const std::uint64_t max_sub = jage::core::script_local_submesh_id(max_mesh, jage::core::kScriptLocalSubMaxPart);
    JAGE_CHECK(jage::core::is_script_local_id(max_sub) && jage::core::script_local_ordinal(max_sub) == jage::core::kScriptLocalSubMaxOrdinal && max_sub != max_mesh);
    // C++ runtime_asset_id also stays out of the reserved script-local range
    for (std::uint64_t i = 1; i <= 5000; ++i) JAGE_CHECK(!jage::core::is_script_local_id(jage::core::runtime_asset_id("mesh", "cube", i)));
}

JAGE_TEST(manifest, loading_a_reserved_script_local_id_reports_an_error_naming_the_asset) {
    TempProject tp("manifest-reserved");
    const std::string file = p::join(tp.root, "assets.manifest.json");
    const std::string json = R"({"version":1,"default_licence":"CC0","entries":[{"id":"53464c0000000042","path":"models/bad.gltf","licence":"CC0","subassets":[{"name":"mesh:Hull","id":"53464c0000000043"}]}]})";
    JAGE_CHECK(p::write_text(file, json));
    std::vector<std::string> errors;
    void* prev_user = nullptr;
    auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "assets")
            static_cast<std::vector<std::string>*>(u)->push_back(std::string(d.message));
    }, &errors);
    a::Manifest m;
    JAGE_CHECK(m.load(file));
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    JAGE_CHECK(errors.size() == 2);
    JAGE_CHECK(!errors.empty() && errors[0].find("models/bad.gltf") != std::string::npos && errors[0].find("53464c0000000042") != std::string::npos);
    JAGE_CHECK(errors.size() >= 2 && errors[1].find("mesh:Hull") != std::string::npos && errors[1].find("53464c0000000043") != std::string::npos);
}

// One id on two entries binds two assets to it: the load names the id and both paths once, and find keeps the first.
JAGE_TEST(manifest, a_manifest_that_names_an_id_twice_says_so) {
    TempProject tp("manifest-twice");
    const std::string file = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(p::write_text(file, R"({"version":1,"default_licence":"CC0","entries":[{"id":"00000000000000d4","path":"ui/a.png","licence":"CC0"},{"id":"00000000000000d5","path":"ui/c.png","licence":"CC0"},{"id":"00000000000000d4","path":"ui/b.png","licence":"CC0"}]})"));
    std::vector<std::string> errors;
    void* prev_user = nullptr;
    auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "assets") static_cast<std::vector<std::string>*>(u)->push_back(std::string(d.message));
    }, &errors);
    a::Manifest m;
    const bool loaded = m.load(file);
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    JAGE_CHECK(loaded && m.entries().size() == 3);
    JAGE_CHECK(errors.size() == 1 && !errors.empty() && errors[0].find("00000000000000d4") != std::string::npos && errors[0].find("ui/a.png") != std::string::npos && errors[0].find("ui/b.png") != std::string::npos);
    const a::ManifestEntry* first = m.find(a::AssetId::parse("00000000000000d4"));
    JAGE_CHECK(first != nullptr && first->path == "ui/a.png");
}

// Two assets under one id are refused at the save, named by both paths, and the file stays as it was.
JAGE_TEST(manifest, a_save_that_gives_two_assets_one_id_is_refused_naming_both_and_writes_nothing) {
    TempProject tp("manifest-refuse");
    const std::string file = p::join(tp.root, "assets.manifest.json");
    a::Manifest m;
    JAGE_CHECK(m.load(file));
    const a::AssetId body = a::AssetId::parse("00000000000000e1"), hat = a::AssetId::parse("00000000000000e2");
    m.add(a::ManifestEntry{body, "chars/body.glb", {}, {}, "CC0", {}, {a::SubAsset{"material:Skin", a::AssetId::sub(body, "material:Skin")}}, {}, false});
    JAGE_CHECK(m.save());
    std::string before;
    JAGE_CHECK(p::read_text(file, before));
    m.add(a::ManifestEntry{hat, "chars/hat.glb", {}, {}, "CC0", {}, {a::SubAsset{"material:Skin", a::AssetId::sub(body, "material:Skin")}}, {}, false});
    std::vector<std::string> errors;
    void* prev_user = nullptr;
    auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "assets") static_cast<std::vector<std::string>*>(u)->push_back(std::string(d.message));
    }, &errors);
    const bool saved = m.save();
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    std::string after;
    JAGE_CHECK(!saved && p::read_text(file, after) && after == before);
    JAGE_CHECK(errors.size() == 1 && !errors.empty() && errors[0].find(a::AssetId::sub(body, "material:Skin").str()) != std::string::npos &&
               errors[0].find("chars/body.glb") != std::string::npos && errors[0].find("chars/hat.glb") != std::string::npos);
}

JAGE_TEST(manifest, save_rebases_onto_concurrent_edits_and_prunes_explicitly) {
    TempProject tp("manifest");
    const std::string file = p::join(tp.root, "assets.manifest.json");
    a::Manifest m;
    JAGE_CHECK(m.load(file));
    a::ManifestEntry e;
    e.id = a::AssetId::parse("00000000000000aa");
    e.path = "models/tree.gltf";
    e.licence = "CC0";
    m.add(e);
    JAGE_CHECK(m.save() && p::exists(file));
    // another writer: loads, changes the licence of aa and adds bb
    a::Manifest other;
    JAGE_CHECK(other.load(file));
    other.find(e.id)->licence = "CC-BY";
    other.touch(e.id);
    a::ManifestEntry b;
    b.id = a::AssetId::parse("00000000000000bb");
    b.path = "textures/rock.png";
    b.licence = "proprietary";
    other.add(b);
    JAGE_CHECK(other.save());
    // we change the legacy id of aa (another field) and save: both edits survive
    m.find(e.id)->legacy_id = "legacy-42";
    JAGE_CHECK(m.save());  // field-level: our legacy id plus their licence
    a::Manifest check;
    JAGE_CHECK(check.load(file));
    JAGE_CHECK(check.entries().size() == 2);
    JAGE_CHECK(check.find(e.id) != nullptr && check.find(e.id)->licence == "CC-BY" && check.find(e.id)->legacy_id == "legacy-42");
    JAGE_CHECK(check.find(b.id) != nullptr);
    // an entry the file lost comes back only while its source exists
    a::Manifest loser;
    JAGE_CHECK(loser.load(file));
    JAGE_CHECK(loser.remove(b.id) && loser.save());
    JAGE_CHECK(check.save());  // check still holds bb from its load, the source does not exist: stays gone
    a::Manifest after;
    JAGE_CHECK(after.load(file));
    JAGE_CHECK(after.find(b.id) == nullptr && after.find(e.id) != nullptr);
    JAGE_CHECK(tp.write("models/tree.gltf", "{}"));
    a::Manifest loser2;
    JAGE_CHECK(loser2.load(file));
    JAGE_CHECK(loser2.remove(e.id) && loser2.save());
    JAGE_CHECK(after.save());  // the source exists: aa returns
    a::Manifest final_;
    JAGE_CHECK(final_.load(file));
    JAGE_CHECK(final_.find(e.id) != nullptr);
}

JAGE_TEST(manifest, named_loads_are_sorted_unique_and_scoped_to_one_recording) {
    JAGE_CHECK(!a::recording_loads());
    a::record_load("outside.txt");
    a::begin_load_recording();
    JAGE_CHECK(a::recording_loads());
    a::record_load("ui/title.png");
    a::record_load("audio/tone.wav");
    a::record_load("ui/title.png");
    const std::vector<std::string> paths{"audio/tone.wav", "ui/title.png"};
    JAGE_CHECK(a::end_load_recording() == paths);
    JAGE_CHECK(!a::recording_loads());
    a::begin_load_recording();
    JAGE_CHECK(a::end_load_recording().empty());
}

JAGE_TEST(manifest, legacy_ids_and_resources_keys_find_their_entries) {
    TempProject tp("legacy");
    a::Manifest m;
    JAGE_CHECK(m.load(p::join(tp.root, "assets.manifest.json")));
    const auto add = [&](const char* id, const char* path, const char* legacy) { a::ManifestEntry e; e.id = a::AssetId::parse(id); e.path = path; e.legacy_id = legacy; e.licence = "CC0"; m.add(e); };
    add("0000000000000001", "Game/Resources/Sea/Waves.json", "9f2c0a7e11d44b3f8a5d6e7c1b2a3f40");
    add("0000000000000002", "Game/Resources/Sea/Waves.png", "");
    add("0000000000000003", "Resources/Icons/Anchor.png", "legacy-7");
    add("0000000000000004", "Game/Waves.json", "");
    add("0000000000000005", "Resources/A/Resources/b.txt", "");
    JAGE_CHECK(a::resource_key("Game/Resources/Sea/Waves.json") == "Sea/Waves" && a::resource_key("Resources/A/Resources/b.txt") == "A/Resources/b");
    JAGE_CHECK(a::resource_key("Game/Waves.json").empty() && a::resource_key("Game/Resources").empty() && a::resource_key("Game/NotResources/x.png").empty());
    JAGE_CHECK(m.find_legacy("legacy-7") != nullptr && m.find_legacy("legacy-7")->path == "Resources/Icons/Anchor.png" && m.find_legacy("nope") == nullptr && m.find_legacy("") == nullptr);
    const auto waves = m.find_resources("Sea/Waves");
    JAGE_CHECK(waves.size() == 2 && waves[0]->id.value == 1 && waves[1]->id.value == 2);  // two types share one key
    JAGE_CHECK(m.find_resources("Icons/Anchor").size() == 1 && m.find_resources("Waves").empty() && m.find_resources("sea/waves").empty());
    JAGE_CHECK(m.save());
    const std::string_view legacy[] = {"legacy", "legacy-7", "--project", tp.root}, missing[] = {"legacy", "legacy-8", "--project", tp.root};
    const std::string_view resource[] = {"resource", "Sea/Waves", "--project", tp.root}, none[] = {"resource", "Sea/Foam", "--project", tp.root};
    JAGE_CHECK(a::assets_command(legacy) == 0 && a::assets_command(missing) == 1 && a::assets_command(resource) == 0 && a::assets_command(none) == 1);
}

JAGE_TEST(database, assets_why_traces_references_in_scenes_materials_and_binary_files) {
    TempProject tp("why-trace");
    JAGE_CHECK(p::create_directories(p::join(tp.root, "scenes/main/objects")));
    JAGE_CHECK(p::create_directories(p::join(tp.root, "assets/mats")));
    JAGE_CHECK(p::create_directories(p::join(tp.root, "cache/streaming/w")));
    JAGE_CHECK(p::write_text(p::join(tp.root, "scenes/main/scene.json"), R"({"format":"jage-scene","version":1,"name":"main","kind":"scene","entities":["aaaaab"]})"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "scenes/main/objects/aaaaab.json"),
        R"({"id":"aaaaab","name":"ShipHull","enabled":true,"components":{"MeshRenderer":{"mesh":"1445000000000001"}}})"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets/mats/Hull.material.json"),
        R"({"format":"jage-material","version":2,"name":"Hull","shader":"Unlit","textures":{"_BaseMap":"1445000000000001"}})"));
    // binary streaming package carrying the same id as an 8-byte little-endian uint64
    const std::uint64_t raw_id = 0x1445000000000001ull;
    std::vector<std::uint8_t> bin(24, 0xAA);
    for (std::size_t i = 0; i < 8; ++i) bin[8 + i] = static_cast<std::uint8_t>((raw_id >> (i * 8)) & 0xFFu);
    JAGE_CHECK(p::write_file(p::join(tp.root, "cache/streaming/w/000_000.jagepkg"), bin));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"), R"({"version":1,"default_licence":"proprietary","entries":[]})"));
    const std::string_view why_found[] = {"why", "1445000000000001", "--project", tp.root};
    const std::string_view why_absent[] = {"why", "1445000000000099", "--project", tp.root};
    JAGE_CHECK(a::assets_command(why_found) == 0 && a::assets_command(why_absent) == 1);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    const std::vector<a::AssetReference> refs = a::find_asset_references(db, a::AssetId::parse("1445000000000001"));
    bool saw_scene = false, saw_mat = false, saw_bin = false;
    for (const a::AssetReference& r : refs) {
        if (r.kind == "scene" && r.file == "scenes/main/objects/aaaaab.json" && r.location == "entity ShipHull components.MeshRenderer.mesh") saw_scene = true;
        if (r.kind == "asset" && r.file == "assets/mats/Hull.material.json" && r.location == "textures._BaseMap") saw_mat = true;
        if (r.kind == "binary" && r.file == "cache/streaming/w/000_000.jagepkg" && r.location.find("uint64-le at offset 8") != std::string::npos) saw_bin = true;
    }
    JAGE_CHECK(saw_scene && saw_mat && saw_bin);
    // one warning per (id, requester) across component, material slot, script and engine requesters
    struct Capture { std::vector<std::string> warnings; jage::core::DiagnosticSink prev = nullptr; void* prev_user = nullptr; } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<Capture*>(u);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "assets") c->warnings.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    const a::AssetId missing_id = a::AssetId::parse("1445000000000077");
    const auto req_comp = a::AssetRequester::component_field("main", "ShipHull", "MeshRenderer", "mesh");
    const auto req_mat = a::AssetRequester::material_slot("mats/Hull.material.json", "_BaseMap");
    const auto req_eng = a::AssetRequester::engine("renderer", "rebind Mesh");
    JAGE_CHECK(db.lookup(missing_id, nullptr, req_comp) == nullptr && db.lookup(missing_id, nullptr, req_comp) == nullptr);
    JAGE_CHECK(db.lookup(missing_id, nullptr, req_mat) == nullptr && db.lookup(missing_id, nullptr, req_mat) == nullptr);
    JAGE_CHECK(db.lookup(missing_id, nullptr, req_eng) == nullptr && db.lookup(missing_id, nullptr, req_eng) == nullptr);
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    JAGE_CHECK(cap.warnings.size() == 3);
    if (cap.warnings.size() == 3) {
        JAGE_CHECK(cap.warnings[0].find("requested by main entity ShipHull MeshRenderer.mesh") != std::string::npos);
        JAGE_CHECK(cap.warnings[1].find("requested by material mats/Hull.material.json slot _BaseMap") != std::string::npos);
        JAGE_CHECK(cap.warnings[2].find("requested by engine renderer rebind Mesh") != std::string::npos);
    }
}

JAGE_TEST(database, watched_folder_assigns_ids_keeps_them_on_rename_and_reimports_changes) {
    jage::jobs::start();
    TempProject tp("db");
    JAGE_CHECK(tp.write("levels/one.json", "{\"type\":\"scene\",\"n\":1}"));
    JAGE_CHECK(tp.write("code/Player.cs", "class Player {}\n"));
    JAGE_CHECK(tp.write("broken.json", "{not json"));
    JAGE_CHECK(tp.write("unknown.xyz", "???"));
    a::AssetId one;
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.records().size() == 4);
        const auto r = db.find_path("levels/one.json");
        JAGE_CHECK(r != nullptr && r->imported && r->kind == a::Kind::Document && r->metadata.find("type") != nullptr);
        one = r->id;
        const auto cs = db.find_path("code/Player.cs");
        JAGE_CHECK(cs != nullptr && cs->imported && cs->kind == a::Kind::Source);
        const auto broken = db.find_path("broken.json");
        JAGE_CHECK(broken != nullptr && !broken->imported && !broken->error.empty());
        const auto unknown = db.find_path("unknown.xyz");
        JAGE_CHECK(unknown != nullptr && unknown->imported && unknown->kind == a::Kind::Other && unknown->error.empty());
        JAGE_CHECK(db.issues().size() == 1);
        JAGE_CHECK(db.manifest().find(one) != nullptr && db.manifest().find(one)->licence == "proprietary");
        const auto events = db.take_events();
        std::size_t added = 0, imported = 0, failed = 0;
        for (const a::ChangeEvent& ev : events) { if (ev.type == a::ChangeEvent::Added) ++added; else if (ev.type == a::ChangeEvent::Imported) ++imported; else if (ev.type == a::ChangeEvent::Failed) ++failed; }
        JAGE_CHECK(added == 4 && imported == 3 && failed == 1);
        JAGE_CHECK(db.save());
        // a retry after fixing the file
        JAGE_CHECK(tp.write("broken.json", "{\"fixed\":true}"));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        db.scan();
        JAGE_CHECK(db.find_path("broken.json")->imported && db.issues().empty());
        // rename keeps the id (content hash matches a record whose source is gone)
        JAGE_CHECK(p::rename(p::join(tp.root, "assets/levels/one.json"), p::join(tp.root, "assets/levels/uno.json")));
        db.scan();
        const auto moved = db.find_path("levels/uno.json");
        JAGE_CHECK(moved != nullptr && moved->id == one && db.find_path("levels/one.json") == nullptr);
        JAGE_CHECK(db.manifest().find(one)->path == "levels/uno.json" && !db.manifest().find(one)->missing);
        // a modification re-imports; the id stays
        JAGE_CHECK(tp.write("levels/uno.json", "{\"type\":\"scene\",\"n\":2}"));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        db.scan();
        JAGE_CHECK(db.find_path("levels/uno.json")->id == one && db.find_path("levels/uno.json")->imported);
        // deletion marks the entry missing; prune drops it
        JAGE_CHECK(p::remove_file(p::join(tp.root, "assets/unknown.xyz")));
        db.scan();
        JAGE_CHECK(db.find_path("unknown.xyz") == nullptr);
        std::size_t missing = 0;
        for (const a::ManifestEntry& e : db.manifest().entries()) if (e.missing) ++missing;
        JAGE_CHECK(missing == 1);
        JAGE_CHECK(db.prune() == 1 && db.manifest().entries().size() == 3);
        JAGE_CHECK(db.save());
    }
    // reopening uses the stamp index: nothing re-imports, ids are stable
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        JAGE_CHECK(db.records().size() == 3);
        db.scan();
        JAGE_CHECK(db.find_path("levels/uno.json") != nullptr && db.find_path("levels/uno.json")->id == one);
        JAGE_CHECK(db.take_events().empty());
    }
    // a folder without a licence refuses the import
    JAGE_CHECK(tp.write("vendor/pack.json", "{}"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets/vendor/.licence"), ""));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto v = db.find_path("vendor/pack.json");
        JAGE_CHECK(v != nullptr && !v->imported && v->error.find("licence") != std::string::npos);
        JAGE_CHECK(p::write_text(p::join(tp.root, "assets/vendor/.licence"), "CC0\n"));
        db.retry(v->id);
        db.scan();
        JAGE_CHECK(db.find_path("vendor/pack.json")->imported && db.manifest().find(v->id)->licence == "CC0");
    }
    jage::jobs::stop();
}

// The path index follows the records: a renamed or removed source no longer answers, the new name does.
JAGE_TEST(database, canonical_path_answers_from_the_records_after_a_rename_and_a_removal) {
    TempProject tp("canonical");
    JAGE_CHECK(tp.write("art/Tex.json", "{\"n\": 1}") && tp.write("art/b.json", "{\"n\": 2}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.canonical_path("art/../art/Tex.json") == "art/Tex.json" && db.canonical_path("art/b.json") == "art/b.json");
#if defined(_WIN32) || defined(__APPLE__)
    JAGE_CHECK(db.canonical_path("ART/tex.JSON") == "art/Tex.json" && db.canonical_path("Art/B.json") == "art/b.json");
#endif
    JAGE_CHECK(p::rename(tp.file("art/Tex.json"), tp.file("art/Moved.json")));
    db.scan();
    JAGE_CHECK(db.find_path("art/Tex.json") == nullptr && db.find_path("art/Moved.json") != nullptr);
    JAGE_CHECK(db.canonical_path("art/tex.json") == "art/tex.json" && db.canonical_path("art/./Moved.json") == "art/Moved.json");
#if defined(_WIN32) || defined(__APPLE__)
    JAGE_CHECK(db.canonical_path("ART/TEX.JSON") == "ART/TEX.JSON" && db.canonical_path("art/moved.json") == "art/Moved.json");
#endif
    JAGE_CHECK(p::remove_file(tp.file("art/b.json")));
    db.scan();
    JAGE_CHECK(db.find_path("art/b.json") == nullptr && db.canonical_path("Art/B.json") == "Art/B.json" && db.canonical_path("art/Moved.json") == "art/Moved.json");
}

// A texture bind resolves its reference through canonical_path: a lookup compares a bounded number of paths, never every record.
JAGE_TEST(database, a_thousand_lookups_among_ten_thousand_records_compare_no_scan_of_the_records) {
    TempProject tp("canonical-many");
    constexpr std::size_t kRecords = 10000, kLookups = 1000;
    for (std::size_t i = 0; i < kRecords; ++i) JAGE_CHECK(tp.write("many/F" + std::to_string(i) + ".json", "{\"n\": " + std::to_string(i) + "}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.records().size() == kRecords);
    const std::uint64_t before = db.paths_compared();
    std::size_t right = 0;
    for (std::size_t i = 0; i < kLookups; ++i) {
        const std::string name = "F" + std::to_string(i * 10) + ".json";
        right += db.canonical_path("many/./" + name) == "many/" + name ? 1u : 0u;
#if defined(_WIN32) || defined(__APPLE__)
        right += db.canonical_path("MANY/f" + std::to_string(i * 10) + ".JSON") == "many/" + name ? 1u : 0u;
#else
        ++right;
#endif
        right += db.find_path("many/" + name) != nullptr ? 1u : 0u;
    }
    const std::uint64_t compared = db.paths_compared() - before;
    std::printf("    %zu lookups among %zu records: %zu right, %llu paths compared\n", 3 * kLookups, kRecords, right, static_cast<unsigned long long>(compared));
    JAGE_CHECK(right == 3 * kLookups && compared <= 4 * kLookups);
}

JAGE_TEST(database, opening_ten_thousand_records_lists_each_shard_once_without_file_probes) {
    const jage::test::TempDir temp("indexed-folders", false);
    const auto root = p::normalize(temp.child("built"));
    auto tree = std::make_shared<PackTree>();
    std::string index = R"({"version":1,"records":[)";
    for (std::uint64_t i = 1; i <= 10000; ++i) {
        const auto id = a::AssetId{i}.str();
        const auto dir = "cache/intermediate/" + id.substr(14) + "/" + id;
        if (i != 1) index += ',';
        index += R"({"id":")" + id + R"(","path":")" + id + R"(.gltf","imported":true,"intermediate_dir":")" + dir + R"(","files":["model.bin","table.bin"]})";
        if (i != 10000) tree->files[dir + "/model.bin"] = {1};
    }
    index += "]}";
    tree->files["cache/index.json"].assign(index.begin(), index.end());
    p::mount(root, tree);
    {
        a::Database db(root);
        JAGE_CHECK(db.open() && db.records().size() == 10000);
        const auto present = db.find(a::AssetId{9744}), absent = db.find(a::AssetId{10000});
        JAGE_CHECK(present && present->imported && absent && !absent->imported);
        JAGE_CHECK(std::ranges::count_if(db.records(), &a::AssetRecord::imported) == 9999);
        std::printf("    10000 records: %u listings, %u stats\n", tree->intermediate_lists.load(), tree->intermediate_stats.load());
        JAGE_CHECK(tree->intermediate_lists.load() == 256 && tree->intermediate_stats.load() == 0);
    }
    p::unmount(root);
}

// Bug: poll cleared missing only for a path without a record, so the manifest called a present, indexed asset missing.
JAGE_TEST(database, a_scan_clears_missing_on_an_entry_whose_source_and_record_are_present) {
    jage::jobs::start();
    TempProject tp("db-missing");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("boat/Lifeboat.json", "{\"n\":1}"));
    a::AssetId id;
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("boat/Lifeboat.json");
        JAGE_CHECK(r != nullptr && r->imported);
        if (r != nullptr) id = r->id;
        JAGE_CHECK(db.save());
    }
    // the flag arrives with the manifest (another checkout, or a pass that saw the file gone); the index keeps the record
    auto mark = [&] {
        a::Manifest m;
        a::ManifestEntry* e = m.load(manifest) ? m.find(id) : nullptr;
        if (e == nullptr) return false;
        e->missing = true;
        return m.save();
    };
    for (const bool changed : {false, true}) {
        JAGE_CHECK(mark());
        if (changed) JAGE_CHECK(tp.write("boat/Lifeboat.json", "{\"n\":22}"));  // a new size: changed without a stamp
        a::Database db(tp.root);
        JAGE_CHECK(db.open() && db.find(id) != nullptr && db.manifest().find(id) != nullptr && db.manifest().find(id)->missing);
        db.scan();
        JAGE_CHECK(db.manifest().find(id) != nullptr && !db.manifest().find(id)->missing && db.find(id) != nullptr && db.find(id)->imported);
        bool modified = false, imported = false;
        for (const a::ChangeEvent& ev : db.take_events()) {
            modified = modified || (ev.type == a::ChangeEvent::Modified && ev.id == id);
            imported = imported || (ev.type == a::ChangeEvent::Imported && ev.id == id);
        }
        JAGE_CHECK(modified == changed && imported == changed);
        JAGE_CHECK(db.save());
        std::string text;
        JAGE_CHECK(p::read_text(manifest, text) && text.find("\"missing\"") == std::string::npos);
    }
    jage::jobs::stop();
}

// Bug: a scan of a database nobody had opened crashed on the derivation cache that only open makes, once another database had brought the importers.
JAGE_TEST(database, a_scan_before_open_imports_without_a_derivation_cache) {
    TempProject tp("db-unopened");
    JAGE_CHECK(tp.write("boat/Lifeboat.json", "{\"n\":1}"));
    a::register_basic_importers();
    a::Database db(tp.root);
    db.scan();
    const auto r = db.find_path("boat/Lifeboat.json");
    JAGE_CHECK(r != nullptr && r->imported && r->error.empty());
}

// A tool's issues live in the index beside the import's: a reopened database lists them until the tool reports none (manual 10, "Tool issues").
JAGE_TEST(database, a_tool_issue_stays_in_the_index_until_the_tool_reports_none) {
    jage::jobs::start();
    TempProject tp("db-tool-issues");
    const std::string path = "tools/surface.json";
    JAGE_CHECK(tp.write(path, "{\"n\":1}"));
    const auto listed = [&](const a::Database& db) {
        std::vector<std::string> out;
        for (const a::Issue& i : db.issues()) if (i.path == path) out.push_back(i.reason);
        return out;
    };
    const std::vector<std::string> one{"surface: no mesh"};
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        const std::string reasons[] = {"no mesh"};
        (void)db.set_issues(path, "surface", reasons);
        JAGE_CHECK(listed(db) == one);
    }
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        JAGE_CHECK(listed(db) == one);
        JAGE_CHECK(tp.write(path, "{\"n\":22}"));
        db.scan();
        JAGE_CHECK(db.find_path(path) != nullptr && db.find_path(path)->imported);
        JAGE_CHECK(listed(db) == one);
        const std::string two[] = {"a", "b"};
        (void)db.set_issues(path, "surface", two);
        (void)db.set_issues(path, "other", two);
        JAGE_CHECK(listed(db).size() == 4);
        (void)db.set_issues(path, "surface", std::span<const std::string>{});
        JAGE_CHECK((listed(db) == std::vector<std::string>{"other: a", "other: b"}));
    }
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    JAGE_CHECK((listed(db) == std::vector<std::string>{"other: a", "other: b"}));
    jage::jobs::stop();
}

// Bug: a source the index knew and the manifest did not list (a manifest copied over the project, a merge that dropped the lines) stayed out of the manifest while its file kept its size and stamp.
JAGE_TEST(database, a_scan_lists_every_source_whatever_the_index_knew_and_keeps_the_ids_the_index_gave) {
    jage::jobs::start();
    TempProject tp("db-relist");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    const std::vector<std::string> paths = {"boat/Lifeboat.json", "ui/menu.json", "process/steps.json"};
    for (const std::string& rel : paths) JAGE_CHECK(tp.write(rel, "{\"file\":\"" + rel + "\"}"));
    auto listed = [&](const std::string& file) {
        std::map<std::string, std::string> out;
        a::Manifest m;
        if (m.load(file)) for (const a::ManifestEntry& e : m.entries()) out[e.path] = e.id.str();
        return out;
    };
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    const std::map<std::string, std::string> first = listed(manifest);
    JAGE_CHECK(first.size() == 3);
    // another tool's manifest lists the boat only: the project's own files are in the index and nowhere else
    auto keep_only_boat = [&] {
        std::string text;
        jage::core::json::Value doc;
        jage::core::json::ParseError err;
        JAGE_CHECK(p::read_text(manifest, text) && jage::core::json::parse(text, doc, err));
        jage::core::json::Array kept;
        for (const jage::core::json::Value& e : doc.find("entries")->as_array()) if (e.find("path")->as_string() == "boat/Lifeboat.json") kept.push_back(e);
        doc.set("entries", jage::core::json::Value(std::move(kept)));
        JAGE_CHECK(p::write_text(manifest, jage::core::json::write(doc)) && listed(manifest).size() == 1);
    };
    for (const bool changed : {false, true}) {
        keep_only_boat();
        if (changed) JAGE_CHECK(tp.write("ui/menu.json", "{\"file\":\"ui/menu.json\",\"changed\":true}"));
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        // the poll that lists the entries raises what a new source raises, whatever its import has done by then: the editor refreshes on poll() > 0
        const std::size_t raised = db.poll();
        db.scan();
        std::set<std::string> added, modified;
        for (const a::ChangeEvent& ev : db.take_events()) {
            if (ev.type == a::ChangeEvent::Added) added.insert(ev.path);
            if (ev.type == a::ChangeEvent::Modified) modified.insert(ev.path);
        }
        JAGE_CHECK(raised >= 2 && added == (std::set<std::string>{"ui/menu.json", "process/steps.json"}) && modified.empty());
        for (const std::string& rel : paths) {
            const auto r = db.find_path(rel);
            JAGE_CHECK(r != nullptr && r->imported && r->error.empty() && db.manifest().find(r->id) != nullptr && db.manifest().find(r->id)->path == rel);
        }
        JAGE_CHECK(db.save());
        // the same entries and the ids the index gave, as without any rebuild
        JAGE_CHECK(listed(manifest) == first);
    }
    // a path the manifest lists under another id keeps that entry, and its record takes the id: no second entry for the path, the other entries as they are
    std::map<std::string, std::string> renamed = first;
    renamed["ui/menu.json"] = "00000000deadbeef";
    {
        std::string text;
        jage::core::json::Value doc;
        jage::core::json::ParseError err;
        JAGE_CHECK(p::read_text(manifest, text) && jage::core::json::parse(text, doc, err));
        jage::core::json::Array rewritten;
        for (const jage::core::json::Value& e : doc.find("entries")->as_array()) {
            jage::core::json::Value copy = e;
            if (e.find("path")->as_string() == "ui/menu.json") copy.set("id", jage::core::json::Value(std::string("00000000deadbeef")));
            rewritten.push_back(std::move(copy));
        }
        doc.set("entries", jage::core::json::Value(std::move(rewritten)));
        JAGE_CHECK(p::write_text(manifest, jage::core::json::write(doc)));
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        std::map<std::string, std::string> now = listed(manifest);
        JAGE_CHECK(now.size() == 3 && now["ui/menu.json"] == "00000000deadbeef" && now["boat/Lifeboat.json"] == first.at("boat/Lifeboat.json") && now["process/steps.json"] == first.at("process/steps.json"));
        std::size_t menu_entries = 0;
        a::Manifest m;
        JAGE_CHECK(m.load(manifest));
        for (const a::ManifestEntry& e : m.entries()) if (e.path == "ui/menu.json") ++menu_entries;
        JAGE_CHECK(menu_entries == 1 && db.find_path("ui/menu.json")->id.str() == "00000000deadbeef");
    }
    // the manifest of a scan is the same with the index, without it and with neither: the files decide, the ids are the ones the index holds
    JAGE_CHECK(p::remove_file(manifest));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(listed(manifest) == renamed);
    JAGE_CHECK(p::remove_file(manifest) && p::remove_directory(p::join(tp.root, "cache")));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    std::set<std::string> cold, warm;
    for (const auto& [rel, id] : listed(manifest)) cold.insert(rel);
    for (const auto& [rel, id] : first) warm.insert(rel);
    JAGE_CHECK(cold == warm);
    jage::jobs::stop();
}

namespace {
// The manifest file with the entry of `path` changed by `edit`, as git or a converter writes it; its time moves on so a watcher sees it.
void edit_manifest_entry(const std::string& manifest, std::string_view path, const std::function<void(jage::core::json::Value&)>& edit) {
    std::string text;
    jage::core::json::Value doc;
    jage::core::json::ParseError err;
    JAGE_CHECK(p::read_text(manifest, text) && jage::core::json::parse(text, doc, err));
    jage::core::json::Array entries;
    for (const jage::core::json::Value& e : doc.find("entries")->as_array()) {
        jage::core::json::Value copy = e;
        if (e.find("path")->as_string() == path) edit(copy);
        entries.push_back(std::move(copy));
    }
    doc.set("entries", jage::core::json::Value(std::move(entries)));
    p::FileInfo before;
    JAGE_CHECK(p::stat(manifest, before) && p::write_text(manifest, jage::core::json::write(doc)) && p::set_modified_time(manifest, before.modified_ns + 2'000'000'000));
}
// One triangle under two materials that share the name Skin, as exported models often have.
std::string two_skin_materials_gltf() {
    return "{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"byteLength\":60,\"uri\":\"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/\"}],"
           "\"bufferViews\":[{\"buffer\":0,\"byteLength\":36},{\"buffer\":0,\"byteOffset\":36,\"byteLength\":24}],\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\"},{\"bufferView\":1,\"componentType\":5126,\"count\":3,\"type\":\"VEC2\"}],"
           "\"materials\":[{\"name\":\"Skin\"},{\"name\":\"Skin\"}],\"meshes\":[{\"name\":\"Tri\",\"primitives\":[{\"attributes\":{\"POSITION\":0,\"TEXCOORD_0\":1},\"material\":0},{\"attributes\":{\"POSITION\":0,\"TEXCOORD_0\":1},\"material\":1}]}],"
           "\"nodes\":[{\"mesh\":0}],\"scenes\":[{\"nodes\":[0]}]}";
}

// The import settings {"tags": ["hud"]}.
jage::core::json::Value hud_tags() { return jage::core::json::Value(jage::core::json::Object{{"tags", jage::core::json::Value(jage::core::json::Array{jage::core::json::Value("hud")})}}); }

bool derives_from_record(a::Database& db, a::AssetId id) {
    const auto r = db.find(id);
    std::vector<a::MeshPrimitive> parts;
    jage::core::Sha256 hash;
    std::string error;
    if (!r || !r->imported || !a::load_model_primitives(*r, {}, parts, hash, error) || parts.empty()) return false;
    a::MeshBlob mesh;
    return a::derive_mesh(db.derivations(), parts.front(), hash, {}, mesh, error) && !mesh.lods.empty() && !mesh.lods.front().mesh.positions.empty();
}
}  // namespace

JAGE_TEST(database, a_frame_starts_one_import_per_source_and_both_lookup_forms_resume) {
    TempProject tp("cold-frame");
    JAGE_CHECK(tp.write("one.gltf", two_skin_materials_gltf()) && tp.write("two.gltf", two_skin_materials_gltf()));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":"00000000000000a1","path":"one.gltf"},{"id":"00000000000000a2","path":"two.gltf"}]})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    const a::AssetId one{0xa1}, two{0xa2};
    JAGE_CHECK(db.find(one) && !db.find(one)->imported && db.find(two) && !db.find(two)->imported);
    a::AssetRecord by_path, by_id;
    jage::test::HeldImport held("one.gltf");
    a::detail::ImportWait wait;
    {
        const jage::core::FrameThread frame("first import");
        const a::detail::ImportWait::Watch watch(wait);
        JAGE_CHECK(!db.ensure_imported_path("one.gltf", by_path) && by_path.in_flight && by_path.id == one);
        JAGE_CHECK(!db.ensure_imported(one, by_id) && by_id.in_flight && by_id.id == one);
        JAGE_CHECK(!db.ensure_imported(two, by_id) && by_id.in_flight && by_id.id == two);
    }
    JAGE_CHECK(held.entered() && !wait.ready() && !db.idle());
    held.release();
    const jage::test::HangDeadline deadline(15);
    while (!db.idle() && deadline.open()) std::this_thread::yield();
    {
        const jage::core::FrameThread frame("imported");
        JAGE_CHECK(wait.ready() && db.ensure_imported_path("one.gltf", by_path) && by_path.imported);
        JAGE_CHECK(db.ensure_imported(two, by_id) && by_id.imported);
    }
    JAGE_CHECK(jage::core::frame_load_waits().count == 0);
    JAGE_CHECK(db.idle() && db.imports_run() + db.imports_restored() == 2 && derives_from_record(db, one) && derives_from_record(db, two));
}

JAGE_TEST(database, a_failed_frame_import_is_reported_once_and_ends_the_request) {
    TempProject tp("failed-frame-import");
    JAGE_CHECK(tp.write("bad.gltf", "{"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":"00000000000000a1","path":"bad.gltf"}]})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    std::atomic<int> errors{0};
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* context) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "assets" && d.message.contains("bad.gltf"))
            ++*static_cast<std::atomic<int>*>(context);
    }, &errors);
    jage::test::HeldImport held("bad.gltf");
    a::AssetRecord record;
    a::detail::ImportWait wait;
    {
        const jage::core::FrameThread frame("bad model");
        const a::detail::ImportWait::Watch watch(wait);
        JAGE_CHECK(!db.ensure_imported_path("bad.gltf", record) && record.in_flight);
    }
    JAGE_CHECK(held.entered());
    held.release();
    const jage::test::HangDeadline deadline(15);
    while (!db.idle() && deadline.open()) std::this_thread::yield();
    const auto reads = db.sources_read();
    for (int i = 0; i < 3; ++i) {
        const jage::core::FrameThread frame("bad model");
        JAGE_CHECK(!db.ensure_imported_path("bad.gltf", record) && !record.in_flight && !record.error.empty());
    }
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(db.idle() && wait.ready() && errors.load() == 1 && db.sources_read() == reads && jage::core::frame_load_waits().count == 0);
}

JAGE_TEST(database, a_first_import_can_retry_on_a_frame_when_the_cache_becomes_writable) {
    TempProject tp("retry-import");
    JAGE_CHECK(tp.write("kit.gltf", two_skin_materials_gltf()));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":"00000000000000a1","path":"kit.gltf"}]})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    const auto folder = p::join(tp.root, "cache/intermediate");
    const auto blocker = p::join(folder, ".staging");
    JAGE_CHECK(p::create_directories(folder) && p::write_text(blocker, "occupied"));
    int warnings = 0;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "assets" && d.message.contains("cache directory is not writable"))
            ++*static_cast<int*>(u);
    }, &warnings);
    a::AssetRecord out;
    JAGE_CHECK(!db.ensure_imported_path("kit.gltf", out) && out.error.empty());
    JAGE_CHECK(!db.ensure_imported_path("kit.gltf", out) && out.error.empty());
    jage::core::set_diagnostic_sink(previous, user);
    JAGE_CHECK(warnings == 1);
    JAGE_CHECK(p::remove_file(blocker));
    {
        const jage::core::FrameThread frame("retry first import");
        JAGE_CHECK(!db.ensure_imported_path("kit.gltf", out) && out.in_flight && out.error.empty());
    }
    const jage::test::HangDeadline deadline(15);
    while (!db.idle() && deadline.open()) std::this_thread::yield();
    const jage::core::FrameThread frame("retry arrived");
    JAGE_CHECK(db.ensure_imported_path("kit.gltf", out) && out.imported && !out.in_flight);
}

JAGE_TEST(database, an_intact_indexed_model_answers_the_first_frame_without_a_scan) {
    TempProject tp("intact-model");
    JAGE_CHECK(tp.write("kit.gltf", two_skin_materials_gltf()));
    {
        a::Database first(tp.root);
        JAGE_CHECK(first.open());
        first.scan();
        JAGE_CHECK(first.save());
    }
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    const auto model = db.find_path("kit.gltf");
    JAGE_CHECK(model && model->imported);
    if (!model) return;
    a::AssetRecord out;
    {
        const jage::core::FrameThread frame("model from index");
        JAGE_CHECK(db.ensure_imported_path(model->path, out) && out.imported && !out.in_flight && out.intermediate_files == model->intermediate_files);
        JAGE_CHECK(db.ensure_imported(model->id, out) && out.id == model->id && out.imported);
    }
    JAGE_CHECK(db.idle() && db.imports_run() + db.imports_restored() == 0);
}

JAGE_TEST(database, the_frame_after_a_scan_reads_the_import_and_its_parts_at_once) {
    TempProject tp("fresh-model");
    JAGE_CHECK(tp.write("kit.gltf", two_skin_materials_gltf()));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto model = db.find_path("kit.gltf");
    JAGE_CHECK(model && model->imported && !model->subassets.empty());
    if (!model || model->subassets.empty()) return;
    const auto part = model->subassets.front();
    JAGE_CHECK(p::write_text(p::join(model->intermediate_dir, "extra.bin"), "extra"));
    a::AssetRecord out;
    std::string name;
    jage::core::reset_frame_load_waits();
    // Two entries make a second listing observable even on a volume whose directory entries carry their type.
    p::detail::set_listing_fault([](std::string_view folder) { return folder.contains("intermediate/"); });
    {
        const jage::core::FrameThread frame("first model read");
        JAGE_CHECK(db.ensure_imported_path(model->path, out) && out.imported && !out.in_flight);
        JAGE_CHECK(db.ensure_imported(part.id, out, &name) && out.id == model->id && name == part.name);
    }
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(db.idle() && jage::core::frame_load_waits().count == 0);
}

JAGE_TEST(database, a_scan_restores_a_missing_intermediate_folder_before_deriving) {
    TempProject tp("lost-folder");
    JAGE_CHECK(tp.write("kit.gltf", two_skin_materials_gltf()));
    a::AssetId id;
    {
        a::Database first(tp.root);
        JAGE_CHECK(first.open());
        first.scan();
        const auto model = first.find_path("kit.gltf");
        JAGE_CHECK(model && model->imported && first.save());
        if (!model) return;
        id = model->id;
    }
    JAGE_CHECK(p::remove_directory(p::join(tp.root, "cache/intermediate")));
    a::Database db(tp.root);
    JAGE_CHECK(db.open() && db.find(id) && !db.find(id)->imported);
    db.scan();
    JAGE_CHECK(db.issues().empty() && derives_from_record(db, id));
    const auto imports = db.imports_run() + db.imports_restored();
    JAGE_CHECK(imports == 1);
    db.scan();
    JAGE_CHECK(db.imports_run() + db.imports_restored() == imports);
#ifdef JAGE_CLI_BINARY
    JAGE_CHECK(p::remove_directory(p::join(tp.root, "cache/intermediate")));
    const std::string_view args[] = {"assets", "scan", "--project", tp.root};
    p::ProcessResult result;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result, 0) && result.stdout_text.find("1 reimported for missing intermediates") != std::string::npos);
    a::Database reopened(tp.root);
    JAGE_CHECK(reopened.open() && derives_from_record(reopened, id));
#endif
}

JAGE_TEST(database, a_repair_replaces_the_model_in_the_part_index) {
    TempProject tp("repair-parts");
    std::string source = two_skin_materials_gltf();
    JAGE_CHECK(tp.write("kit.gltf", source));
    a::AssetId id;
    {
        a::Database first(tp.root);
        JAGE_CHECK(first.open());
        first.scan();
        const auto model = first.find_path("kit.gltf");
        JAGE_CHECK(model && model->imported && first.save());
        if (!model) return;
        id = model->id;
    }
    const a::AssetId old_part = a::AssetId::sub(id, "mesh:Tri"), new_part = a::AssetId::sub(id, "mesh:New");
    source.replace(source.find("Tri"), 3, "New");
    JAGE_CHECK(tp.write("kit.gltf", source) && p::remove_directory(p::join(tp.root, "cache/intermediate")));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    const auto before = db.find_subasset_owner(old_part);
    JAGE_CHECK(before && !before->imported && before->id == id);
    a::AssetRecord out;
    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread frame("repair missing folder");
        JAGE_CHECK(!db.ensure_imported(id, out) && out.in_flight && out.error.empty());
    }
    const jage::test::HangDeadline wait(15);
    while (!db.idle() && wait.open()) std::this_thread::yield();
    std::string name;
    {
        const jage::core::FrameThread frame("use repaired part");
        JAGE_CHECK(db.ensure_imported(new_part, out, &name) && name == "mesh:New" && out.id == id && out.imported);
    }
    const auto after = db.find_subasset_owner(new_part);
    JAGE_CHECK(after && after != before && after == db.find(id) && after->imported && !db.find_subasset_owner(old_part));
    JAGE_CHECK(db.idle() && db.imports_run() + db.imports_restored() == 1 && jage::core::frame_load_waits().count == 0);
}

JAGE_TEST(database, a_scan_and_a_path_lookup_each_restore_one_missing_file_of_a_model) {
    TempProject tp("lost-output");
    const jage::jobs::ScopedStart pool(1);
    JAGE_CHECK(jage::jobs::worker_count() == 1);
    struct Hold {
        a::Database* db = nullptr;
        std::binary_semaphore entered{0}, resume{0};
        bool same_cache = false;
    } hold;
    static std::atomic<Hold*> active{nullptr};
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    static std::once_flag once;
    std::call_once(once, [] {
        a::Importer imp = *a::importer_for("kit.gltf");
        imp.name = "model_with_table";
        imp.extensions = {".withtable"};
        imp.fn = [model = imp.fn](a::ImportInput in, a::ImportOutput& out) {
            if (Hold* busy = active.exchange(nullptr); busy && !jage::core::on_frame_thread()) {
                auto& cache = busy->db->derivations();
                busy->entered.release();
                busy->resume.acquire();
                busy->same_cache = &cache == &busy->db->derivations();
            }
            in.path += ".gltf";
            in.relative += ".gltf";
            model(in, out);
            if (!p::write_text(p::join(in.intermediate_dir, "table.bin"), "table")) out.error = "cannot write table";
            out.files.push_back("table.bin");
        };
        a::register_importer(std::move(imp));
    });
    JAGE_CHECK(tp.write("kit.withtable", two_skin_materials_gltf()));
    db.scan();
    const auto model = db.find_path("kit.withtable");
    JAGE_CHECK(model && model->imported && model->intermediate_files.size() == 2);
    if (!model || !model->imported) return;
    const auto table = p::join(model->intermediate_dir, "table.bin");
    JAGE_CHECK(p::remove_file(table));
    db.scan();
    JAGE_CHECK(p::exists(table) && db.issues().empty() && derives_from_record(db, model->id));
    JAGE_CHECK(db.save() && db.open());
    JAGE_CHECK(p::remove_file(p::join(model->intermediate_dir, "model.bin")));
    hold.db = &db;
    active = &hold;
    jage::core::reset_frame_load_waits();
    a::AssetRecord out;
    jage::test::Thread caller([&] {
        const jage::core::FrameThread frame("asset lookup");
        JAGE_CHECK(!db.ensure_imported_path(model->path, out) && out.in_flight && !out.imported && out.intermediate_files.empty());
    });
    caller.join();
    const bool entered = out.in_flight && hold.entered.try_acquire_for(std::chrono::seconds(10));
    JAGE_CHECK(entered);
    if (entered) {
        JAGE_CHECK(!db.idle() && !db.open());
        const jage::core::FrameThread frame("asset lookup");
        JAGE_CHECK(!db.ensure_imported(model->id, out) && out.in_flight);
        JAGE_CHECK(!db.ensure_imported_path("missing.gltf", out) && out.intermediate_files.empty() && !out.imported && !out.in_flight);
    }
    JAGE_CHECK(db.missing_intermediates() == std::vector<std::string>{model->path});
    hold.resume.release();
    const jage::test::HangDeadline wait(15);
    while (!db.idle() && wait.open()) {
        JAGE_CHECK(db.missing_intermediates().size() <= 1);
        std::this_thread::yield();
    }
    active = nullptr;
    JAGE_CHECK(db.idle() && hold.same_cache);
    JAGE_CHECK(!model->subassets.empty());
    for (const auto& part : model->subassets) {
        std::string name;
        const auto repaired = db.lookup(part.id, &name);
        JAGE_CHECK(repaired && repaired == db.find(model->id) && repaired->imported && name == part.name);
        JAGE_CHECK(db.find_subasset_owner(part.id) == repaired);
    }
    JAGE_CHECK(db.missing_intermediates().empty());
    {
        const jage::core::FrameThread frame("asset lookup");
        JAGE_CHECK(db.ensure_imported(model->id, out) && out.id == model->id && out.imported);
        JAGE_CHECK(!db.ensure_imported_path("", out) && out.intermediate_files.empty() && !out.imported && !out.in_flight);
    }
    JAGE_CHECK(jage::core::frame_load_waits().count == 0 && derives_from_record(db, model->id));
    JAGE_CHECK(db.imports_run() + db.imports_restored() == 3 && db.open() && derives_from_record(db, model->id));
}

JAGE_TEST(database, a_failed_model_is_terminal_on_frames_until_a_retry) {
    TempProject tp("model-retry");
    JAGE_CHECK(tp.write("kit.gltf", "invalid"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto model = db.find_path("kit.gltf");
    JAGE_CHECK(model && !model->imported && !model->error.empty());
    if (!model) return;
    const auto reads = db.sources_read();
    jage::core::reset_frame_load_waits();
    a::AssetRecord out;
    for (int i = 0; i < 2; ++i) {
        const jage::core::FrameThread frame("failed model");
        JAGE_CHECK(!db.ensure_imported(model->id, out) && !out.in_flight && !out.imported && out.error == model->error && out.intermediate_files.empty());
    }
    JAGE_CHECK(db.idle() && db.sources_read() == reads && jage::core::frame_load_waits().count == 0);
    JAGE_CHECK(tp.write("kit.gltf", two_skin_materials_gltf()));
    db.retry(model->id);
    db.scan();
    JAGE_CHECK(db.ensure_imported(model->id, out) && derives_from_record(db, model->id));
}

JAGE_TEST(database, a_read_only_lookup_accepts_case_variants_only_when_the_indexed_path_opens) {
    TempProject tp("intermediate-case");
    const auto parent = p::join(tp.root, "cache/intermediate/ab");
    JAGE_CHECK(p::create_directories(p::join(parent, "ABC")) && p::create_directories(p::join(parent, "def")));
    JAGE_CHECK(p::write_text(p::join(parent, "ABC/model.bin"), "mesh") && p::write_text(p::join(parent, "def/MODEL.BIN"), "mesh"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "cache/index.json"), R"({"version":1,"records":[
        {"id":"0000000000000001","path":"folder.gltf","imported":true,"intermediate_dir":"intermediate/ab/abc","files":["model.bin"]},
        {"id":"0000000000000002","path":"file.gltf","imported":true,"intermediate_dir":"intermediate/ab/def","files":["model.bin"]},
        {"id":"0000000000000003","path":"gone.gltf","imported":true,"intermediate_dir":"intermediate/ab/def","files":["gone.bin"]}]})"));
    a::Database db(tp.root);
    db.only_reads();
    JAGE_CHECK(db.open());
    a::AssetRecord out;
    std::string bytes;
    const bool folder = p::read_text(p::join(parent, "abc/model.bin"), bytes);
    const bool file = p::read_text(p::join(parent, "def/model.bin"), bytes);
    JAGE_CHECK(db.find(a::AssetId{1}) && db.find(a::AssetId{1})->imported == folder);
    JAGE_CHECK(db.ensure_imported(a::AssetId{1}, out) == folder);
    JAGE_CHECK(db.ensure_imported(a::AssetId{2}, out) == file);
    JAGE_CHECK(!db.ensure_imported(a::AssetId{3}, out) && !out.imported && db.imports_run() == 0);
}

JAGE_TEST(database, a_missing_packed_model_reports_one_error_with_the_source_path) {
    const jage::test::TempDir temp("lost-packed-model", false);
    const std::string root = p::normalize(temp.child("built"));
    auto tree = std::make_shared<PackTree>();
    const auto put = [&](const char* path, std::string_view text) { tree->files[path].assign(text.begin(), text.end()); };
    put("assets/kit.gltf", two_skin_materials_gltf());
    put("assets.manifest.json", R"({"version":1,"entries":[{"id":"00000000000000a1","path":"kit.gltf","licence":"CC0"}]})");
    put("cache/index.json", R"({"version":1,"records":[{"id":"00000000000000a1","path":"kit.gltf","kind":"model","imported":true,"intermediate_dir":"cache/intermediate/00000000000000a1","files":["model.bin"]}]})");
    put("cache/intermediate/00000000000000a1/other.bin", "other");
    p::mount(root, tree);
    std::vector<std::string> errors;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "assets") static_cast<std::vector<std::string>*>(u)->emplace_back(d.message);
    }, &errors);
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        const a::AssetId id{0xa1};
        a::AssetRecord out;
        JAGE_CHECK(!db.ensure_imported(id, out) && !out.imported);
        JAGE_CHECK(!db.ensure_imported_path("kit.gltf", out));
        JAGE_CHECK(db.find(id) && !db.find(id)->imported && !db.awaits_import(id) && db.imports_run() == 0);
    }
    jage::core::set_diagnostic_sink(previous, user);
    p::unmount(root);
    JAGE_CHECK(errors.size() == 1 && errors.front().find("assets/kit.gltf") != std::string::npos && tree->files.size() == 4);
}

// Bug: a scan kept the id the index gave a source after the manifest named another for its path, with the bytes unchanged; the manifest's id then reached nothing.
JAGE_TEST(database, a_scan_gives_a_record_the_id_and_settings_its_manifest_entry_names_with_the_bytes_unchanged) {
    TempProject tp("db-manifest-id");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("ui/menu.json", "{\"menu\":1}") && tp.write("boat/Lifeboat.json", "{\"boat\":1}"));
    a::AssetId engine_id;
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        engine_id = db.find_path("ui/menu.json")->id;
    }
    const a::AssetId renamed = a::AssetId::parse("0e58d611144c2e7a"), resettled = a::AssetId::parse("0e58d611144c2e7b");
    edit_manifest_entry(manifest, "ui/menu.json", [&](jage::core::json::Value& e) { e.set("id", jage::core::json::Value(renamed.str())); });
    JAGE_CHECK(p::create_directories(p::join(tp.root, "prefabs/hud/objects")));
    JAGE_CHECK(p::write_text(p::join(tp.root, "prefabs/hud/objects/old.json"), "{\"menu\":\"" + engine_id.str() + "\"}"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "prefabs/hud/objects/new.json"), "{\"menu\":\"" + renamed.str() + "\"}"));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("ui/menu.json");
        JAGE_CHECK(r != nullptr && r->id == renamed && r->imported && db.find(engine_id) == nullptr && db.imports_run() == 0 && db.issues().empty());
        // the reference under the index's id is named, the one under the manifest's id is not
        const std::vector<a::StaleReference> stale = a::stale_references(db);
        JAGE_CHECK(stale.size() == 1 && !stale.empty() && stale[0].file == "prefabs/hud/objects/old.json" && stale[0].was == engine_id && stale[0].now == renamed);
        JAGE_CHECK(db.save());
    }
    // the next scan reads the same from the index: the id is the manifest's and the old reference is still named
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.find_path("ui/menu.json")->id == renamed && db.imports_run() == 0 && a::stale_references(db).size() == 1);
    }
    // another id and other settings in the manifest only: the record takes both and imports under the settings
    edit_manifest_entry(manifest, "ui/menu.json", [&](jage::core::json::Value& e) {
        e.set("id", jage::core::json::Value(resettled.str()));
        e.set("settings", hud_tags());
    });
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("ui/menu.json");
        JAGE_CHECK(r != nullptr && r->id == resettled && r->imported && db.imports_run() == 1 && r->import_settings == jage::core::json::write(hud_tags()));
        JAGE_CHECK(db.save());
        a::Manifest m;
        JAGE_CHECK(m.load(manifest) && m.entries().size() == 2 && m.find_path("ui/menu.json")->id == resettled);
    }
}

// Bug: a model that names two materials alike listed the name twice, so its manifest entry held one sub-asset id twice; the sub-asset ids follow the manifest's id.
JAGE_TEST(database, a_model_naming_two_materials_alike_lists_the_name_once_and_its_sub_assets_follow_the_manifest_id) {
    TempProject tp("db-model-ids");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("chars/body.gltf", two_skin_materials_gltf()));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    a::Manifest m;
    JAGE_CHECK(m.load(manifest) && m.entries().size() == 1 && a::duplicate_manifest_id(m.entries()).empty());
    std::size_t skins = 0;
    for (const a::SubAsset& sub : m.entries()[0].subassets) skins += sub.name == "material:Skin" ? 1 : 0;
    JAGE_CHECK(skins == 1);
    const a::AssetId renamed = a::AssetId::parse("0e58d611144c2e7c");
    edit_manifest_entry(manifest, "chars/body.gltf", [&](jage::core::json::Value& e) { e.set("id", jage::core::json::Value(renamed.str())); e.erase("subassets"); });
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("chars/body.gltf");
    JAGE_CHECK(r != nullptr && r->id == renamed && !r->subassets.empty());
    if (r == nullptr) return;
    for (const a::SubAsset& sub : r->subassets) JAGE_CHECK(sub.id == a::AssetId::sub(renamed, sub.name));
    JAGE_CHECK(std::ranges::count_if(r->subassets, [](const a::SubAsset& sub) { return sub.name == "material:Skin"; }) == 1);
    JAGE_CHECK(db.find_subasset_owner(a::AssetId::sub(renamed, "material:Skin")) != nullptr);
}

// A scan in parts: the walk reads and hashes the sources, the pass on the caller's thread reads none, the writer runs on another thread.
JAGE_TEST(database, a_scan_in_parts_reads_beside_and_writes_beside_what_a_scan_does) {
    TempProject tp("db-scan-parts");
    JAGE_CHECK(tp.write("ui/menu.json", "{\"menu\":1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    const std::function<a::Database::Walk()> walk = db.walker(a::ScanMode::Unsure);
    a::Database::Walk found;
    std::thread([&] { found = walk(); }).join();
    JAGE_CHECK(found.sources.size() == 1 && found.files[found.sources[0].file].first == "ui/menu.json" && found.sources[0].read && !found.sources[0].bytes.empty());
    // the pass takes the walk's bytes: the file is gone by then
    const std::string source = p::join(tp.root, "assets/ui/menu.json"), aside = p::join(tp.root, "menu.aside");
    JAGE_CHECK(p::rename(source, aside));
    db.begin_scan(std::move(found));
    JAGE_CHECK(p::rename(aside, source));
    const jage::test::HangDeadline wait(60);
    bool ended = false;
    while (!(ended = db.scan_ended()) && wait.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(ended && db.find_path("ui/menu.json") != nullptr && db.find_path("ui/menu.json")->imported);
    const std::function<bool()> save = db.saver();
    bool saved = false;
    std::thread([&] { saved = save(); }).join();
    a::Manifest m;
    JAGE_CHECK(saved && m.load(p::join(tp.root, "assets.manifest.json")) && m.find_path("ui/menu.json") != nullptr && db.unlisted_sources().empty());
    // its own write is no change of another program
    JAGE_CHECK(db.poll(db.walker()()) == 0 && db.save());
    a::Database again(tp.root);
    JAGE_CHECK(again.open() && again.find_path("ui/menu.json") != nullptr && again.find_path("ui/menu.json")->id == db.find_path("ui/menu.json")->id);
}

// The editor's watcher pass takes a manifest another program rewrote: the record follows its entry's id and imports under its settings.
JAGE_TEST(database, the_watcher_takes_the_ids_and_settings_of_a_manifest_another_program_wrote) {
    TempProject tp("db-manifest-watch");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("ui/menu.json", "{\"menu\":1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const a::AssetId engine_id = db.find_path("ui/menu.json")->id, renamed = a::AssetId::parse("0e58d611144c2e7d");
    (void)db.poll();
    (void)db.take_events();
    edit_manifest_entry(manifest, "ui/menu.json", [&](jage::core::json::Value& e) {
        e.set("id", jage::core::json::Value(renamed.str()));
        e.set("settings", hud_tags());
    });
    JAGE_CHECK(db.poll() > 0);
    const auto r = db.find_path("ui/menu.json");
    JAGE_CHECK(r != nullptr && r->id == renamed && r->imported && r->import_settings == jage::core::json::write(hud_tags()) && db.find(engine_id) == nullptr);
    bool removed = false, added = false;
    for (const a::ChangeEvent& ev : db.take_events()) { removed = removed || (ev.type == a::ChangeEvent::Removed && ev.id == engine_id); added = added || (ev.type == a::ChangeEvent::Added && ev.id == renamed); }
    JAGE_CHECK(removed && added);
    // the database's own save is no external change, and the manifest it writes holds the path once
    JAGE_CHECK(db.save() && db.poll() == 0);
    a::Manifest m;
    JAGE_CHECK(m.load(manifest) && m.entries().size() == 1 && m.entries()[0].id == renamed);
}

// Bug: a manifest with one id for two sources was merged by the id alone, so the refusal at a save named one path twice.
JAGE_TEST(manifest, an_id_of_two_sources_is_refused_with_both_named_until_one_gets_its_own) {
    TempProject tp("manifest-shared");
    const std::string file = p::join(tp.root, "assets.manifest.json"), one = "00000000000000d4", other = "00000000000000d7";
    JAGE_CHECK(p::write_text(file, R"({"version":1,"default_licence":"CC0","entries":[{"id":"00000000000000d4","path":"ui/a.json","licence":"CC0"},{"id":"00000000000000d4","path":"ui/b.json","licence":"CC-BY-4.0"}]})"));
    std::vector<std::string> errors;
    void* prev_user = nullptr;
    auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "assets") static_cast<std::vector<std::string>*>(u)->push_back(std::string(d.message));
    }, &errors);
    a::Manifest m;
    const bool loaded = m.load(file);
    errors.clear();
    m.add(a::ManifestEntry{a::AssetId::parse("00000000000000d6"), "ui/new.json", {}, {}, "CC0", {}, {}, {}, false});
    std::string before, after;
    JAGE_CHECK(p::read_text(file, before));
    const bool saved = m.save();
    jage::core::replace_diagnostic_sink(prev_sink, prev_user);
    JAGE_CHECK(loaded && !saved && p::read_text(file, after) && after == before);
    std::printf("    %s\n", errors.empty() ? "no error" : errors[0].c_str());
    JAGE_CHECK(errors.size() == 1 && !errors.empty() && errors[0].find("ui/a.json") != std::string::npos && errors[0].find("ui/b.json") != std::string::npos);
    JAGE_CHECK(m.clashes().size() == 1 && m.clashes()[0].id.str() == one && m.clashes()[0].first == "ui/a.json" && m.clashes()[0].second == "ui/b.json");
    // the file gives one of them an id of its own: the entry that waited is written, and each keeps what is its own
    edit_manifest_entry(file, "ui/b.json", [&](jage::core::json::Value& e) { e.set("id", jage::core::json::Value(other)); });
    JAGE_CHECK(m.changed_on_disk() && m.reload() && m.clashes().empty() && m.save());
    a::Manifest read;
    JAGE_CHECK(read.load(file) && read.entries().size() == 3 && read.find_path("ui/new.json") != nullptr);
    const a::ManifestEntry *first = read.find_path("ui/a.json"), *second = read.find_path("ui/b.json");
    JAGE_CHECK(first != nullptr && first->id.str() == one && first->licence == "CC0" && second != nullptr && second->id.str() == other && second->licence == "CC-BY-4.0");
}

// Two sources of one id are two records; the one that gets an id of its own leaves the other's alone, and no reference is told to follow it.
JAGE_TEST(database, two_sources_of_one_id_stay_two_records_when_one_gets_its_own) {
    TempProject tp("db-shared-id");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("ui/a.json", "{\"a\":1}") && tp.write("ui/b.json", "{\"b\":1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save() && db.find_path("ui/a.json") != nullptr && db.find_path("ui/b.json") != nullptr);
    const a::AssetId one = db.find_path("ui/a.json")->id, was = db.find_path("ui/b.json")->id, own = a::AssetId::parse("0e58d611144c2e7e");
    const auto give = [&](a::AssetId id) { edit_manifest_entry(manifest, "ui/b.json", [&](jage::core::json::Value& e) { e.set("id", jage::core::json::Value(id.str())); }); return db.poll(); };
    JAGE_CHECK(give(one) > 0 && db.find_path("ui/a.json")->id == one && db.find_path("ui/b.json")->id == one && !db.save());
    db.scan();
    JAGE_CHECK(db.find_path("ui/a.json")->id == one && db.find_path("ui/b.json")->id == one && db.manifest_snapshot()->clashes().size() == 1);
    (void)db.take_events();
    JAGE_CHECK(give(own) > 0 && db.find_path("ui/b.json")->id == own && db.find(one) != nullptr && db.find(one)->path == "ui/a.json" && db.manifest_snapshot()->clashes().empty());
    bool removed = false;
    for (const a::ChangeEvent& e : db.take_events()) removed = removed || (e.type == a::ChangeEvent::Removed && e.id == one);
    const std::vector<a::ReplacedId> replaced = db.replaced_ids();
    JAGE_CHECK(!removed && std::ranges::none_of(replaced, [&](const a::ReplacedId& x) { return x.was == one; }) && std::ranges::any_of(replaced, [&](const a::ReplacedId& x) { return x.was == was && x.now == own; }));
    JAGE_CHECK(db.save());
}

// Bug: poll and its gone pass matched manifest and index by id alone, so a move only one of them followed left the entry on a path that is gone or marked missing.
JAGE_TEST(database, a_move_only_the_manifest_or_only_the_index_followed_keeps_the_entry_on_the_present_source) {
    jage::jobs::start();
    TempProject tp("db-diverged");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("boat/Old.json", "{\"n\":1}"));
    a::AssetId id;
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("boat/Old.json");
        if (r != nullptr) id = r->id;
        JAGE_CHECK(r != nullptr && r->imported && db.save());
    }
    auto entry_path = [&](const char* path) {
        a::Manifest m;
        if (!m.load(manifest) || std::as_const(m).find(id) == nullptr) return false;
        m.move(id, path);
        return m.save();
    };
    auto check = [&](a::Database& db) {
        const a::ManifestEntry* e = db.manifest().find(id);
        JAGE_CHECK(e != nullptr && e->path == "boat/New.json" && !e->missing && db.issues().empty());
        JAGE_CHECK(db.find_path("boat/New.json") != nullptr && db.find_path("boat/New.json")->id == id && db.find_path("boat/Old.json") == nullptr);
        JAGE_CHECK(db.save());
        std::string text;
        JAGE_CHECK(p::read_text(manifest, text) && text.find("Old.json") == std::string::npos && text.find("\"missing\"") == std::string::npos);
    };
    JAGE_CHECK(p::rename(p::join(tp.root, "assets/boat/Old.json"), p::join(tp.root, "assets/boat/New.json")));
    // the manifest followed the move (another checkout committed it), the index still has the record at Old.json
    JAGE_CHECK(entry_path("boat/New.json"));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open() && db.find_path("boat/Old.json") != nullptr);
        db.scan();
        check(db);
    }
    // the index followed the move, the manifest did not (an older manifest checked out again)
    JAGE_CHECK(entry_path("boat/Old.json"));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open() && db.find_path("boat/New.json") != nullptr && db.manifest().find(id)->path == "boat/Old.json");
        db.scan();
        check(db);
    }
    jage::jobs::stop();
}

namespace {
// Whether the volume opens a file under another letter case of its name.
bool ignores_case(const TempProject& tp) {
    const std::string probe = p::join(tp.root, "case-probe");
    return p::write_text(probe, "x") && p::exists(p::join(tp.root, "CASE-PROBE")) && p::remove_file(probe);
}
constexpr const char* kTellsCase = "this volume tells letter case apart";
// The steps run and their result is checked, but no old name answers here: the summary counts the test as skipped.
void says_case(const TempProject& tp) { if (!ignores_case(tp)) jage::test::skip("this volume tells letter case apart, so the checks hold without the claim of this test"); }
bool move_file(const TempProject& tp, const std::string& from, const std::string& to) { return p::rename(tp.file(from), tp.file(to)); }
std::string entry_text(const char* id, std::string_view path, bool missing) {
    return "{\"id\": \"" + std::string(id) + "\", \"path\": \"" + std::string(path) + "\", \"licence\": \"proprietary\"" + (missing ? ", \"missing\": true}" : "}");
}
std::string manifest_text(std::string_view entries) { return "{\"version\": 1, \"default_licence\": \"proprietary\", \"entries\": [" + std::string(entries) + "]}"; }
// Scans `sources`, each with settings of its own, renames, scans again: every one keeps its id and its settings under its new name and leaves nothing behind.
void renamed_in_case(const TempProject& tp, const std::vector<std::pair<std::string, std::string>>& sources, const std::function<bool()>& rename) {
    using jage::core::json::Value;
    for (std::size_t i = 0; i < sources.size(); ++i) JAGE_CHECK(tp.write(sources[i].first, "{\"n\": " + std::to_string(i) + "}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    std::vector<a::AssetId> ids;
    for (const auto& [from, to] : sources) {
        const auto r = db.find_path(from);
        JAGE_CHECK(r != nullptr);
        if (r == nullptr) return;
        Value v{jage::core::json::Object{}};
        v.set("size", Value(static_cast<std::int64_t>(ids.size() + 7)));
        JAGE_CHECK(db.set_entry_settings(r->id, v));
        ids.push_back(r->id);
    }
    db.scan();
    JAGE_CHECK(db.save() && rename());
    db.scan();
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const auto r = db.find_path(sources[i].second);
        const a::ManifestEntry* e = db.manifest().find(ids[i]);
        JAGE_CHECK(r != nullptr && r->id == ids[i] && r->imported && db.find_path(sources[i].first) == nullptr);
        JAGE_CHECK(e != nullptr && e->path == sources[i].second && !e->missing);
        const Value* size = e != nullptr ? e->settings.find("size") : nullptr;
        JAGE_CHECK(size != nullptr && size->as_int() == static_cast<std::int64_t>(i + 7));
    }
    JAGE_CHECK(db.issues().empty() && db.entries_without_source().empty() && db.manifest().entries().size() == sources.size());
    JAGE_CHECK(db.prune() == 0 && db.save());
}
}  // namespace

// Bug: a volume that ignores case answers for the old name with the renamed file, so the scan saw no move: a new id without the settings, and an entry that stayed.
JAGE_TEST(database, a_folder_renamed_in_case_only_keeps_the_ids_and_settings_of_its_files) {
    const TempProject tp("case-folder");
    says_case(tp);
    renamed_in_case(tp, {{"low/a.json", "Low/a.json"}, {"low/deep/b.json", "Low/deep/b.json"}}, [&] { return move_file(tp, "low", "t") && move_file(tp, "t", "Low"); });
}
JAGE_TEST(database, a_file_renamed_in_case_only_keeps_its_id_and_settings) {
    const TempProject tp("case-file");
    says_case(tp);
    renamed_in_case(tp, {{"docs/menu.json", "docs/Menu.json"}}, [&] { return move_file(tp, "docs/menu.json", "docs/Menu.json"); });
}

// The same for the Unicode form of a name: one letter with its accent, or the letter and the accent after it.
JAGE_TEST(database, a_file_renamed_in_unicode_form_only_keeps_its_id_and_settings) {
    const TempProject tp("unicode-form");
    const std::string composed = "docs/caf\xC3\xA9.json", parts = "docs/cafe\xCC\x81.json";
    JAGE_CHECK(tp.write("docs/caf\xC3\xA9-probe", "x"));
    const bool one = p::exists(tp.file("docs/cafe\xCC\x81-probe"));
    JAGE_CHECK(p::remove_file(tp.file("docs/caf\xC3\xA9-probe")));
    if (!one) jage::test::skip("this volume tells the Unicode forms of a name apart, so the checks hold without the claim of this test");
    renamed_in_case(tp, {{composed, parts}}, [&] { return move_file(tp, composed, "docs/t") && move_file(tp, "docs/t", parts); });
    // an entry left on the other form goes, the one on the listed form stays
    a::Database db(tp.root);
    a::ManifestEntry left;
    left.id = a::AssetId::parse("00000000000000e1");
    left.path = composed;
    left.licence = "proprietary";
    left.missing = true;
    JAGE_CHECK(db.open());
    db.put_entries(std::span<const a::ManifestEntry>(&left, 1));
    JAGE_CHECK(db.prune() == 1 && db.manifest().entries().size() == 1 && db.manifest().find_path(parts) != nullptr);
}

// Bug: a stale record took its id along to a file that came under its old name, or with its content, though the manifest had given the id to a source that is there.
JAGE_TEST(database, an_id_stays_with_the_source_its_entry_names) {
    // `entry`: what the pulled manifest says of trees/tree.json; `other`, `text`: the file nobody listed
    const auto run = [](const char* tag, const char* entry, const char* other, const char* text) {
        const TempProject tp(tag);
        const std::string manifest = p::join(tp.root, "assets.manifest.json");
        JAGE_CHECK(tp.write("tree.json", "{\"tree\": 1}"));
        a::AssetId id;
        {
            a::Database db(tp.root);
            JAGE_CHECK(db.open());
            db.scan();
            if (const auto r = db.find_path("tree.json"); r != nullptr) id = r->id;
            JAGE_CHECK(id.valid() && db.save());
        }
        a::Manifest m;
        JAGE_CHECK(m.load(manifest));
        m.move(id, entry);
        JAGE_CHECK(m.save() && p::create_directories(tp.file("trees")) && move_file(tp, "tree.json", "trees/tree.json") && tp.write(other, text));
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto there = db.find_path("trees/tree.json"), came = db.find_path(other);
        JAGE_CHECK(there != nullptr && there->id == id && there->imported);
        JAGE_CHECK(came != nullptr && came->id != id && db.find_path("tree.json") == nullptr);
        JAGE_CHECK(db.manifest().find(id) != nullptr && db.manifest().find(id)->path == "trees/tree.json" && !db.manifest().find(id)->missing);
        JAGE_CHECK(db.manifest().entries().size() == 2 && db.records().size() == 2 && db.issues().empty());
    };
    run("id-stays-content", "trees/tree.json", "copy.json", "{\"tree\": 1}");
    run("id-stays-name", "trees/tree.json", "Tree.json", "{\"other\": 1}");
    const TempProject probe("id-stays");
    if (!ignores_case(probe)) { jage::test::skip(kTellsCase); return; }
    run("id-stays-respelled", "Trees/tree.json", "Tree.json", "{\"other\": 1}");
}

// The file the old name opens is the asset, not the first of its content: twins keep their own ids, an edited one too, and a copy gets a new one.
JAGE_TEST(database, a_rename_in_case_is_known_by_the_file_and_not_by_its_content) {
    const TempProject tp("case-twins");
    if (!ignores_case(tp)) { jage::test::skip(kTellsCase); return; }
    JAGE_CHECK(tp.write("low/a.json", "{}") && tp.write("low/b.json", "{}") && tp.write("low/c.json", "{\"c\": 1}") && tp.write("late/d.json", "{\"d\": 1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto id = [&](const char* path) { const auto r = db.find_path(path); return r != nullptr ? r->id : a::AssetId{}; };
    const a::AssetId was_a = id("low/a.json"), was_b = id("low/b.json"), was_c = id("low/c.json"), was_d = id("late/d.json");
    JAGE_CHECK(move_file(tp, "low", "t") && move_file(tp, "t", "Low") && tp.write("Low/0.json", "{}") && tp.write("Low/c.json", "{\"c\": 2, \"more\": 1}"));
    db.scan();
    JAGE_CHECK(id("Low/a.json") == was_a && id("Low/b.json") == was_b && id("Low/c.json") == was_c);
    JAGE_CHECK(id("Low/0.json").valid() && id("Low/0.json") != was_a && id("Low/0.json") != was_b);
    JAGE_CHECK(db.issues().empty() && db.manifest().entries().size() == 5);
    // a step that names its files: a copy out of the renamed folder is no move, the file itself is
    JAGE_CHECK(move_file(tp, "late", "t") && move_file(tp, "t", "Late") && tp.write("Late/copy.json", "{\"d\": 1}"));
    db.scan_of({"Late/copy.json"});
    JAGE_CHECK(id("Late/copy.json").valid() && id("Late/copy.json") != was_d && id("late/d.json") == was_d);
    db.scan_of({"Late/d.json"});
    JAGE_CHECK(id("Late/d.json") == was_d && db.find_path("late/d.json") == nullptr && db.manifest().entries().size() == 6);
}

// Bug: a step that names its files knew a source by its content alone, so one renamed in case and edited at once got a new id.
JAGE_TEST(database, a_named_file_renamed_in_case_and_edited_keeps_its_id) {
    const TempProject tp("case-named");
    if (!ignores_case(tp)) { jage::test::skip(kTellsCase); return; }
    JAGE_CHECK(tp.write("docs/menu.json", "{\"m\": 1}") && tp.write("docs/other.json", "{\"o\": 1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto was = db.find_path("docs/menu.json");
    JAGE_CHECK(was != nullptr && move_file(tp, "docs/menu.json", "docs/Menu.json") && tp.write("docs/Menu.json", "{\"m\": 2, \"more\": 1}"));
    db.scan_of({"docs/Menu.json"});
    const auto now = db.find_path("docs/Menu.json");
    JAGE_CHECK(was != nullptr && now != nullptr && now->id == was->id && now->imported && db.find_path("docs/menu.json") == nullptr);
    JAGE_CHECK(db.manifest().entries().size() == 2 && db.issues().empty() && db.entries_without_source().empty());
}

// Two names of one file are two assets: after a rename in case each new name is the old one that is spelled like it.
JAGE_TEST(database, two_names_of_one_file_keep_their_own_ids_after_a_rename_in_case) {
    const TempProject tp("case-links");
    if (!ignores_case(tp)) { jage::test::skip(kTellsCase); return; }
    a::Database db(tp.root);
    const auto id = [&](const char* path) { const auto r = db.find_path(path); return r != nullptr ? r->id : a::AssetId{}; };
    JAGE_CHECK(db.open() && tp.write("low/b.json", "{\"n\": 1}"));
    db.scan();
    std::error_code refused;
    std::filesystem::create_hard_link(tp.file("low/b.json"), tp.file("low/a.json"), refused);
    JAGE_CHECK(!refused);
    db.scan();
    const a::AssetId was_a = id("low/a.json"), was_b = id("low/b.json");
    JAGE_CHECK(was_a.valid() && was_b.valid() && was_a != was_b && move_file(tp, "low", "t") && move_file(tp, "t", "Low"));
    db.scan();
    JAGE_CHECK(id("Low/a.json") == was_a && id("Low/b.json") == was_b && db.issues().empty() && db.manifest().entries().size() == 2);
}

// Bug: an entry no record stands for (a fresh clone, a cache that went) was matched with nothing: git had brought the manifest's new spelling and
// kept the folder's old one, so the file got a new id and the entry stayed without a word.
JAGE_TEST(database, an_entry_without_a_record_follows_the_file_its_name_opens_or_says_why_not) {
    const TempProject tp("case-clone");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    const a::AssetId first = a::AssetId::parse("00000000000000c1"), second = a::AssetId::parse("00000000000000c2");
    JAGE_CHECK(tp.write("low/a.json", "{\"a\": 1}") && tp.write("docs/b.json", "{\"b\": 1}"));
    // the file of the second has an entry of its own
    JAGE_CHECK(p::write_text(manifest, manifest_text(entry_text("00000000000000c1", "Low/a.json", false) + ", " + entry_text("00000000000000c2", "Docs/b.json", false) + ", " +
                                                     entry_text("00000000000000c3", "docs/b.json", false) + ", " + entry_text("00000000000000c4", "docs/never.json", false))));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto told = [&](a::AssetId id) { return std::ranges::any_of(db.issues(), [&](const a::Issue& i) { return i.id == id && i.reason.find("letter case") != std::string::npos; }); };
    const a::ManifestEntry *one = db.manifest().find(first), *two = db.manifest().find(second);
    const auto r = db.find_path("low/a.json");
    JAGE_CHECK(r != nullptr && r->imported && one != nullptr && two != nullptr && two->path == "Docs/b.json" && two->missing && told(second));
    if (r == nullptr || one == nullptr) return;
    if (ignores_case(tp)) JAGE_CHECK(r->id == first && one->path == "low/a.json" && !one->missing && !told(first) && db.issues().size() == 1);
    else JAGE_CHECK(r->id != first && one->path == "Low/a.json" && one->missing && told(first) && db.issues().size() == 2);
    // one that nothing here is spelled like may still come with the next pull
    JAGE_CHECK(!db.manifest().find_path("docs/never.json")->missing);
    const std::size_t issues = db.issues().size();
    db.scan();
    JAGE_CHECK(db.issues().size() == issues && db.prune() == issues && db.issues().empty());
}

// The file the old name opens is the asset, also among many: its entry goes without a listing, of a large folder too.
JAGE_TEST(database, taking_the_entry_of_a_deleted_file_lists_no_folder) {
    const TempProject tp("take-large");
    constexpr std::size_t kFiles = 2000;
    std::string entries;
    for (std::size_t i = 0; i < kFiles; ++i) {
        char id[17];
        std::snprintf(id, sizeof id, "%016x", static_cast<unsigned>(i + 1));
        const std::string path = "big/f" + std::to_string(i) + ".json";
        JAGE_CHECK(tp.write(path, "{}"));
        entries += (entries.empty() ? "" : ", ") + entry_text(id, path, false);
    }
    JAGE_CHECK(tp.write("big/sub/deep/a.json", "{}"));
    entries += ", " + entry_text("0000000000010001", "big/sub/deep/a.json", false);
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"), manifest_text(entries)));
    a::Database db(tp.root);
    JAGE_CHECK(db.open() && p::remove_file(tp.file("big/f7.json")) && p::remove_directory(tp.file("big/sub")));
    for (const char* id : {"0000000000000008", "0000000000010001"}) {
        const a::AssetId one = a::AssetId::parse(id);
        const std::uint64_t before = p::detail::files_asked();
        const std::size_t taken = db.take_entries(std::span<const a::AssetId>(&one, 1)).size();
        const std::uint64_t asked = p::detail::files_asked() - before;
        std::printf("    %zu entry taken, %llu questions to the volume beside %zu files\n", taken, static_cast<unsigned long long>(asked), kFiles - 1);
        JAGE_CHECK(taken == 1 && asked <= 40);
    }
}

// The file the old name opens is no reason to bring an entry back: a program that has the manifest open saves over a prune.
JAGE_TEST(database, a_save_brings_no_entry_back_that_another_program_pruned) {
    const TempProject tp("case-save");
    says_case(tp);
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("Low/a.json", "{\"a\": 1}") && tp.write("docs/kept.json", "{\"k\": 1}"));
    JAGE_CHECK(p::write_text(manifest, manifest_text(entry_text("00000000000000c1", "low/a.json", true) + ", " + entry_text("00000000000000c2", "Low/a.json", false) + ", " +
                                                     entry_text("00000000000000c3", "docs/kept.json", false))));
    a::Database open(tp.root);
    JAGE_CHECK(open.open());
    {
        a::Database other(tp.root);
        JAGE_CHECK(other.open() && other.prune() == 1 && other.save_manifest());
    }
    // the other program dropped the entry of a source that is there, too: that one comes back
    std::string text;
    a::Manifest m;
    JAGE_CHECK(m.load(manifest) && m.entries().size() == 2);
    const a::AssetId kept = a::AssetId::parse("00000000000000c3");
    (void)m.remove(std::span<const a::AssetId>(&kept, 1));
    JAGE_CHECK(m.save() && open.set_entry_settings(a::AssetId::parse("00000000000000c2"), jage::core::json::Value(jage::core::json::Object{})) && open.save_manifest() && p::read_text(manifest, text));
    JAGE_CHECK(text.find("low/a.json") == std::string::npos && text.find("Low/a.json") != std::string::npos && text.find("docs/kept.json") != std::string::npos);
}

// A mount lists nothing on the disk: it is asked for the path, and tells letter case apart whatever the disk below does.
JAGE_TEST(database, the_sources_of_a_mounted_project_are_asked_for_by_their_path) {
    const jage::test::TempDir base("assets-mounted-names", false);
    const std::string root = p::normalize(base.child("built"));
    const std::shared_ptr<PackTree> tree = built_project("{\"a\": 1}");
    const std::string entries = manifest_text(entry_text("00000000000000a1", "docs/a.json", false) + ", " + entry_text("00000000000000a2", "Docs/a.json", true) + ", " + entry_text("00000000000000a3", "docs/gone.json", true));
    tree->files["assets.manifest.json"] = std::vector<std::uint8_t>(entries.begin(), entries.end());
    p::mount(root, tree);
    {
        a::Database db(root);
        JAGE_CHECK(db.open() && (db.entries_without_source() == std::vector<std::string>{"Docs/a.json", "docs/gone.json"}) && db.stale_entries().size() == 2);
        const a::AssetId ids[] = {a::AssetId::parse("00000000000000a1"), a::AssetId::parse("00000000000000a3")};
        const std::vector<a::ManifestEntry> taken = db.take_entries(ids);
        JAGE_CHECK(taken.size() == 1 && taken.front().path == "docs/gone.json");
    }
    p::unmount(root);
}

// Bug: prune asked the volume for the old name, so an entry left in another letter case could not go.
JAGE_TEST(database, prune_and_take_entries_go_by_the_name_the_folder_lists) {
    const TempProject tp("case-prune");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("Low/a.json", "{\"a\": 1}") && tp.write("docs/Menu.json", "{\"m\": 1}") && tp.write("docs/back.json", "{\"b\": 1}"));
    JAGE_CHECK(p::write_text(manifest, manifest_text(entry_text("00000000000000c1", "low/a.json", true) + ", " + entry_text("00000000000000c2", "docs/menu.json", true) + ", " +
                                                     entry_text("00000000000000c3", "Low/a.json", false) + ", " + entry_text("00000000000000c4", "docs/Menu.json", false) + ", " +
                                                     entry_text("00000000000000c5", "docs/back.json", true))));
    a::Database db(tp.root);
    JAGE_CHECK(db.open() && (db.entries_without_source() == std::vector<std::string>{"docs/menu.json", "low/a.json"}));
    // the source of the last came back since the scan that marked it
    const a::AssetId ids[] = {a::AssetId::parse("00000000000000c1"), a::AssetId::parse("00000000000000c4"), a::AssetId::parse("00000000000000c5")};
    const std::vector<a::ManifestEntry> taken = db.take_entries(ids);
    JAGE_CHECK(taken.size() == 1 && taken.front().id == ids[0]);
    JAGE_CHECK(db.prune() == 1 && db.manifest().entries().size() == 3 && db.manifest().find_path("docs/menu.json") == nullptr && db.manifest().find(ids[2]) != nullptr);
    if (ignores_case(tp)) return;
    // two files where the volume tells case apart: both entries stay
    db.put_entries(taken);
    JAGE_CHECK(tp.write("low/a.json", "{\"a\": 2}") && db.take_entries(ids).empty() && db.prune() == 0 && db.manifest().entries().size() == 4);
}

// A folder that cannot be read says nothing about its files: their entries stay, and come back with their ids.
JAGE_TEST(database, prune_keeps_the_entries_of_a_folder_it_cannot_read) {
#if defined(_WIN32)
    std::printf("    skipped: a folder mode the owner cannot read does not exist on Windows\n");
#else
    const TempProject tp("prune-locked");
    JAGE_CHECK(tp.write("docs/locked/a.json", "{\"a\": 1}") && tp.write("docs/open.json", "{\"o\": 1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("docs/locked/a.json");
    JAGE_CHECK(r != nullptr);
    if (r == nullptr) return;
    const std::string folder = tp.file("docs/locked");
    for (const mode_t mode : {static_cast<mode_t>(0), static_cast<mode_t>(S_IRUSR)}) {
        JAGE_CHECK(::chmod(folder.c_str(), mode) == 0);
        if (p::exists(p::join(folder, "a.json"))) { std::printf("    skipped: this user reads a folder of mode 000\n"); break; }
        db.scan();
        JAGE_CHECK(db.manifest().find(r->id) != nullptr && db.manifest().find(r->id)->missing && db.entries_without_source().empty());
        JAGE_CHECK(db.prune() == 0 && db.take_entries(std::span<const a::AssetId>(&r->id, 1)).empty());
    }
    JAGE_CHECK(::chmod(folder.c_str(), S_IRWXU) == 0);
    db.scan();
    JAGE_CHECK(db.find_path("docs/locked/a.json") != nullptr && db.find_path("docs/locked/a.json")->id == r->id && !db.manifest().find(r->id)->missing);
#endif
}

// A link whose target may not be looked at is left out of its folder's listing, and what lies behind it is not gone.
JAGE_TEST(database, prune_keeps_the_entries_behind_a_link_whose_target_may_not_be_looked_at) {
#if defined(_WIN32)
    std::printf("    skipped: a folder mode the owner cannot read does not exist on Windows\n");
#else
    const TempProject tp("prune-shut-link");
    JAGE_CHECK(tp.write("docs/open.json", "{\"o\": 1}") && tp.write("docs/gone.json", "{\"g\": 1}"));
    const std::string vault = p::join(tp.root, "vault"), shared = p::join(vault, "shared");
    JAGE_CHECK(p::create_directories(shared) && p::write_text(p::join(shared, "a.json"), "{\"a\": 1}") && p::create_directory_link(shared, tp.file("docs/shared")));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("docs/shared/a.json");
    JAGE_CHECK(r != nullptr && p::remove_file(tp.file("docs/gone.json")) && ::chmod(vault.c_str(), 0) == 0);
    if (r == nullptr) return;
    const bool skipped = p::exists(tp.file("docs/shared/a.json"));
    db.scan();
    const std::size_t named = db.entries_without_source().size(), taken = db.take_entries(std::span<const a::AssetId>(&r->id, 1)).size(), dropped = db.prune();
    JAGE_CHECK(::chmod(vault.c_str(), S_IRWXU) == 0);
    if (skipped) { std::printf("    skipped: this user reads a folder of mode 000\n"); return; }
    JAGE_CHECK(named == 1 && taken == 0 && dropped == 1 && db.manifest().find(r->id) != nullptr);
    db.scan();
    JAGE_CHECK(db.find_path("docs/shared/a.json") != nullptr && db.find_path("docs/shared/a.json")->id == r->id && !db.manifest().find(r->id)->missing);
#endif
}

// A listing that a read error cuts off says nothing of the names it did not reach.
JAGE_TEST(database, prune_keeps_the_entries_of_a_folder_whose_listing_breaks_off) {
    const TempProject tp("prune-cut");
    JAGE_CHECK(tp.write("cut/a.json", "{}") && tp.write("cut/b.json", "{}") && tp.write("cut/c.json", "{}"));
    std::string entries;
    for (const char* f : {"1a", "2b", "3c"}) entries += (entries.empty() ? "" : ", ") + entry_text(("00000000000000a" + std::string(1, f[0])).c_str(), "cut/" + std::string(1, f[1]) + ".json", true);
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"), manifest_text(entries + ", " + entry_text("00000000000000a4", "cut/gone.json", true))));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/cut"); });
    const std::size_t cut = db.prune(), named = db.entries_without_source().size();
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(cut == 0 && named == 0 && db.manifest().entries().size() == 4);
    JAGE_CHECK(db.prune() == 1 && db.manifest().entries().size() == 3);
}

// Another checkout committed a rename in case only: the asset stays one, under the name the folder lists here.
JAGE_TEST(database, a_manifest_that_follows_a_rename_in_case_keeps_one_entry_on_the_listed_name) {
    const TempProject tp("case-checkout");
    says_case(tp);
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("boat/a.json", "{\"n\": 1}"));
    a::AssetId id;
    const auto pass = [&](const char* path) {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path(path);
        JAGE_CHECK(r != nullptr && r->imported && (!id.valid() || r->id == id));
        if (r != nullptr) id = r->id;
        const a::ManifestEntry* e = db.manifest().find(id);
        JAGE_CHECK(e != nullptr && e->path == path && !e->missing && db.manifest().entries().size() == 1 && db.records().size() == 1 && db.issues().empty() && db.save());
    };
    const auto entry_to = [&](const char* path) {
        a::Manifest m;
        if (!m.load(manifest)) return false;
        m.move(id, path);
        return m.save();
    };
    pass("boat/a.json");
    // the manifest came with the new name and the folder kept its own
    JAGE_CHECK(entry_to("Boat/a.json"));
    pass("boat/a.json");
    // both came, the index knows the old one
    JAGE_CHECK(entry_to("Boat/a.json") && move_file(tp, "boat", "t") && move_file(tp, "t", "Boat"));
    pass("Boat/a.json");
}

// The file of the new name is an asset of its own already: the old entry goes, and its issue says what stands there.
JAGE_TEST(database, an_entry_whose_name_differs_in_case_only_from_another_assets_file_says_so) {
    const TempProject tp("case-taken");
    if (!ignores_case(tp)) { jage::test::skip(kTellsCase); return; }
    JAGE_CHECK(tp.write("low/a.json", "{\"a\": 1}"));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    a::Manifest m;
    a::ManifestEntry other;
    other.id = a::AssetId::parse("00000000000000d1");
    other.path = "Low/a.json";
    other.licence = "proprietary";
    JAGE_CHECK(m.load(p::join(tp.root, "assets.manifest.json")));
    (void)m.add(other);
    JAGE_CHECK(m.save() && move_file(tp, "low", "t") && move_file(tp, "t", "Low"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.find_path("Low/a.json") != nullptr && db.find_path("Low/a.json")->id == other.id);
    JAGE_CHECK(db.issues().size() == 1 && db.issues().front().path == "low/a.json" && db.issues().front().reason.find("letter case") != std::string::npos);
    JAGE_CHECK(db.prune() == 1 && db.issues().empty() && db.manifest().entries().size() == 1);
}

// One listing a folder and no question an entry, whatever the manifest holds.
JAGE_TEST(database, prune_of_a_large_manifest_lists_each_folder_once) {
    const TempProject tp("prune-large");
    constexpr std::size_t kFolders = 100, kEntries = 100'000;
    const auto folder = [](std::size_t i, char first) { return first + std::to_string(1000 + i % kFolders); };
    for (std::size_t i = 0; i < kFolders; ++i) JAGE_CHECK(tp.write(folder(i, 'F') + "/here.json", "{}"));
    std::string entries = entry_text("00000000ffffffff", "F1000/here.json", true);
    entries.reserve(128 * kEntries);
    for (std::size_t i = 0; i < kEntries; ++i) {
        char id[17];
        std::snprintf(id, sizeof id, "%016x", static_cast<unsigned>(i + 1));
        // half of them in a folder that is there, half in one that is there in other letter case only
        entries += ", " + entry_text(id, folder(i / 2, i % 2 == 0 ? 'F' : 'f') + "/gone" + std::to_string(i) + ".json", true);
    }
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"), manifest_text(entries)));
    a::Database db(tp.root);
    JAGE_CHECK(db.open() && db.manifest().entries().size() == kEntries + 1);
    const std::uint64_t before = p::detail::files_asked();
    const std::size_t dropped = db.prune();
    const std::uint64_t asked = p::detail::files_asked() - before;
    std::printf("    %zu of %zu entries dropped, %llu questions to the volume for %zu folders\n", dropped, kEntries + 1, static_cast<unsigned long long>(asked), kFolders);
    JAGE_CHECK(dropped == kEntries && db.manifest().entries().size() == 1 && asked <= 10 * kFolders);
}

// A content hash that is not 64 hex digits re-imports the file; an importer without a function fails with an error.
JAGE_TEST(database, malformed_index_hash_and_importer_without_function_are_errors) {
    TempProject tp("db-noexcept");
    JAGE_CHECK(tp.write("levels/one.json", "{\"n\":1}"));
    a::AssetId id;
    std::string good;
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("levels/one.json");
        JAGE_CHECK(r != nullptr && r->imported);
        if (r == nullptr) return;
        id = r->id;
        good = r->content_hash.hex();
        JAGE_CHECK(db.save());
    }
    const std::string index = p::join(tp.root, "cache/index.json");
    std::string text;
    JAGE_CHECK(p::read_text(index, text));
    const std::size_t at = text.find(good);
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    const std::string bad[] = {"zz" + good.substr(2), "-1" + good.substr(2), "+f" + good.substr(2), " f" + good.substr(2), good.substr(0, 62), good + "00"};
    for (const std::string& b : bad) {
        std::string t = text;
        t.replace(at, good.size(), b);
        JAGE_CHECK(p::write_text(index, t));
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        const auto before = db.find_path("levels/one.json");
        JAGE_CHECK(before != nullptr && before->id == id && before->content_hash == jage::core::Sha256{});
        db.scan();
        const auto r = db.find_path("levels/one.json");
        JAGE_CHECK(r != nullptr && r->id == id && r->imported && r->content_hash.hex() == good);
        bool reimported = false;
        for (const a::ChangeEvent& ev : db.take_events()) reimported = reimported || (ev.type == a::ChangeEvent::Imported && ev.id == id);
        JAGE_CHECK(reimported);
    }
    a::Importer no_fn;
    no_fn.name = "no-function";
    no_fn.extensions = {".jage75"};
    a::register_importer(std::move(no_fn));
    JAGE_CHECK(tp.write("data/x.jage75", "payload"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto x = db.find_path("data/x.jage75");
    JAGE_CHECK(x != nullptr && !x->imported && x->error.find("importer no-function has no import function") != std::string::npos);
}

// Bug: without cache/index.json, lookup by id returned nothing; a missing id must name the id and expected path once.
JAGE_TEST(database, a_lookup_scans_without_an_index_and_reports_a_missing_id_once) {
    TempProject tp("db-lookup-cold");
    JAGE_CHECK(tp.write("mats/Hull.material.json", R"({"format":"jage-material","version":2,"name":"Hull","shader":"Unlit"})"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version": 1, "default_licence": "proprietary", "entries": [)"
        R"({"id": "0000000000001357", "path": "mats/Hull.material.json", "licence": "proprietary", "settings": {}},)"
        R"({"id": "0000000000009999", "path": "mats/Absent.material.json", "licence": "proprietary", "settings": {}}]})"));
    JAGE_CHECK(!p::exists(p::join(tp.root, "cache/index.json")));
    struct Capture {
        std::vector<std::string> warnings;
        jage::core::DiagnosticSink prev = nullptr;
        void* prev_user = nullptr;
    } cap;
    cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* c = static_cast<Capture*>(u);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "assets") c->warnings.emplace_back(d.message);
        if (c->prev != nullptr) c->prev(d, c->prev_user);
    }, &cap);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    const auto hull = db.lookup(a::AssetId::parse("0000000000001357"));
    JAGE_CHECK(hull != nullptr && hull->path == "mats/Hull.material.json" && !p::exists(p::join(tp.root, "cache/index.json")));
    JAGE_CHECK(db.imports_run() == 0);
    // missing in manifest (file absent) and unknown id (not in manifest): each reported once with id and expected path
    const a::AssetId absent = a::AssetId::parse("0000000000009999");
    const a::AssetId unknown = a::AssetId::parse("00000000deadbeef");
    JAGE_CHECK(db.lookup(absent) == nullptr && db.lookup(absent) == nullptr);
    JAGE_CHECK(db.lookup(unknown) == nullptr && db.lookup(unknown) == nullptr);
    jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
    JAGE_CHECK(cap.warnings.size() == 2);
    if (cap.warnings.size() == 2) {
        JAGE_CHECK(cap.warnings[0].find("0000000000009999") != std::string::npos && cap.warnings[0].find("mats/Absent.material.json") != std::string::npos);
        JAGE_CHECK(cap.warnings[1].find("00000000deadbeef") != std::string::npos && cap.warnings[1].find("assets.manifest.json") != std::string::npos);
    }
}

// Its own suite, so the process starts with an empty registry.
JAGE_TEST(importers, the_basic_importers_register_once_from_two_threads) {
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&] {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            a::register_basic_importers();
        });
    }
    while (ready.load(std::memory_order_acquire) < 2) std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (std::thread& th : threads) th.join();
    std::map<std::string, int> count;
    for (const a::Importer& i : a::importers()) ++count[i.name];
    JAGE_CHECK(count["document"] == 1 && count["raw"] == 1 && count["texture"] == 1 && count["vox"] == 1);
    JAGE_CHECK(a::importer_for("x.json") != nullptr && a::importer_for("x.json")->name == "document");
}

JAGE_TEST(database, raw_camera_depth_comparisons_have_a_named_import_warning) {
    a::register_basic_importers();
    const jage::test::TempDir dir("depth-order");
    const auto check = [&](std::string_view path, std::string_view source, bool warn, bool keyed) {
        const auto* importer = a::importer_for(path);
        JAGE_CHECK(importer != nullptr);
        if (importer == nullptr) return;
        a::ImportInput in;
        in.relative = path;
        in.bytes = {reinterpret_cast<const std::uint8_t*>(source.data()), source.size()};
        in.intermediate_dir = dir.path();
        a::ImportOutput out;
        importer->fn(in, out);
        JAGE_CHECK(out.error.empty());
        JAGE_CHECK((a::import_key_version(*importer, nullptr, path) != 0u) == keyed);
        JAGE_CHECK((out.metadata.find("warnings") != nullptr) == warn);
        if (warn) JAGE_CHECK(out.warnings.size() == 1 && out.warnings.front().starts_with("camera-depth-order:"));
        else JAGE_CHECK(out.warnings.empty());
    };
    check("surface.slang", "if (raw_depth >= 1.0) discard; return min(deviceDepth, z);", true, true);
    check("hit.hlsl", "return 0.1 < i.position.z;", true, true);
    check("decl.hlsl", "Texture2D<float> cameraDepth;", false, true);
    check("ms.slang", "Texture2DMS <float, 4> camera_depth;", false, true);
    check("sample.hlsl", "Texture2D<float> cameraDepth; return cameraDepth.Load(p) < z;", true, true);
    check("lens.shadergraph.json", R"({"nodes":[{"settings":{"body":"Out = cameraDepth.Load(p) > z;"}}]})", true, true);
    check("mask.shadersubgraph.json", R"({"nodes":[{"kind":"SceneDepth","mode":"raw"}]})", false, true);
    check("fade.slang", "/*rawDepth > z*/ return eyeDepth < fade; // position.z <= x", false, true);
    check("range.cs", "return rawDepth < z;", false, false);
    check("data.json", R"({"body":"Out = rawDepth < z;"})", false, false);
}

// Bug: an import whose result could not be written said "cannot write the intermediate" and never why.
JAGE_TEST(importers, a_result_that_cannot_be_written_is_named_with_the_systems_reason) {
    std::string fixtures;
    JAGE_CHECK(p::get_env("JAGE_ASSETS_FIXTURES", fixtures) && !fixtures.empty());
    const jage::test::TempDir dir("assets-import-reason");
    a::register_basic_importers();
    struct Case { const char* file; const char* settings; };
    for (const Case& c : {Case{"model/face.gltf", "{}"}, Case{"rgba8.png", "{}"}, Case{"audio/tone16.wav", "{}"}, Case{"audio/tone16.wav", R"({"role": "impulse_response"})"},
                          Case{"font/Roboto-Regular.ttf", "{}"}, Case{"vector/icon.svg", "{}"}, Case{"vox/single.vox", "{}"}, Case{"model/crate.json", "{}"}}) {
        const bool document = std::string_view(c.file).ends_with(".json");
        std::vector<std::uint8_t> bytes{'{', '}'};
        jage::core::json::Value settings;
        jage::core::json::ParseError parse_error;
        JAGE_CHECK((document || p::read_file(p::join(fixtures, c.file), bytes)) && jage::core::json::parse(c.settings, settings, parse_error));
        a::ImportInput in;
        in.path = p::join(fixtures, c.file);
        in.relative = c.file;
        in.content_hash = jage::core::sha256(bytes);
        in.bytes = bytes;
        in.settings = &settings;
        in.intermediate_dir = dir.child("none");
        a::ImportOutput out;
        const a::Importer* imp = a::importer_for(c.file);
        JAGE_CHECK(imp != nullptr && imp->fn);
        if (imp == nullptr || !imp->fn) continue;
        imp->fn(in, out);
        std::printf("    %s: %s\n", c.file, out.error.c_str());
#if defined(_WIN32)
        JAGE_CHECK(out.error.starts_with("cannot write the intermediate: ") && out.error.ends_with(" (error 3)"));
#else
        JAGE_CHECK(out.error == "cannot write the intermediate: No such file or directory (errno 2)");
#endif
    }
}

JAGE_TEST(database, concurrent_first_lookups_index_once_without_racing) {
    TempProject tp("db-lookup-threads");
    std::string entries;
    for (int i = 0; i < 16; ++i) {
        const std::string rel = "mats/M" + std::to_string(i) + ".material.json";
        JAGE_CHECK(tp.write(rel, R"({"format":"jage-material","version":2,"name":"M","shader":"Unlit"})"));
        char id[24];
        std::snprintf(id, sizeof id, "00000000001357%02x", i);
        if (i != 0) entries += ",";
        entries += std::string(R"({"id": ")") + id + R"(", "path": ")" + rel + R"(", "licence": "proprietary", "settings": {}})";
    }
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [)" + entries + "]}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> ok_count{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            bool all_ok = true;
            for (int i = 0; i < 16; ++i) {
                char id[24];
                std::snprintf(id, sizeof id, "00000000001357%02x", (i + t) % 16);
                const auto rec = db.lookup(a::AssetId::parse(id));
                if (rec == nullptr || rec->path != "mats/M" + std::to_string((i + t) % 16) + ".material.json") all_ok = false;
            }
            if (db.lookup(a::AssetId::parse("00000000dead9999")) != nullptr) all_ok = false;
            if (all_ok) ok_count.fetch_add(1, std::memory_order_relaxed);
        });
    }
    while (ready.load(std::memory_order_acquire) < 8) std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (std::thread& th : threads) th.join();
    JAGE_CHECK(ok_count.load() == 8 && db.imports_run() == 0);
}

JAGE_TEST(database, concurrent_lookups_survive_on_demand_import_and_poll) {
    TempProject tp("db-lookup-import-poll");
    std::string entries;
    std::vector<a::AssetId> ids;
    for (int i = 0; i < 16; ++i) {
        const std::string rel = "mats/M" + std::to_string(i) + ".material.json";
        JAGE_CHECK(tp.write(rel, R"({"format":"jage-material","version":2,"name":"M","shader":"Unlit"})"));
        char id[24];
        std::snprintf(id, sizeof id, "00000000002357%02x", i);
        ids.push_back(a::AssetId::parse(id));
        if (i != 0) entries += ",";
        entries += std::string(R"({"id": ")") + id + R"(", "path": ")" + rel + R"(", "licence": "proprietary", "settings": {}})";
    }
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [)" + entries + "]}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<bool> writers_done{false};
    std::atomic<int> reader_ok{0};
    std::atomic<int> imported_count{0};
    std::vector<std::thread> threads;
    // 8 readers hammer lookup/find/find_path and retain shared snapshots while writers import and poll
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            bool ok = true;
            std::vector<std::pair<std::shared_ptr<const a::AssetRecord>, std::string>> kept;
            for (int iter = 0; iter < 40 || !writers_done.load(std::memory_order_acquire); ++iter) {
                const int idx = (iter + t) % 16;
                const std::string expected = "mats/M" + std::to_string(idx) + ".material.json";
                const auto r1 = db.lookup(ids[static_cast<std::size_t>(idx)]);
                const auto r2 = db.find(ids[static_cast<std::size_t>(idx)]);
                const auto r3 = db.find_path(expected);
                for (const auto& r : {r1, r2, r3}) {
                    if (r == nullptr || r->path != expected) ok = false;
                    else {
                        const std::size_t n = r->intermediate_files.size() + r->subassets.size();
                        (void)n;
                        if (kept.size() < 64) kept.emplace_back(r, expected);
                    }
                }
            }
            for (const auto& [ptr, expected] : kept) if (ptr->path != expected) ok = false;
            if (ok) reader_ok.fetch_add(1, std::memory_order_relaxed);
        });
    }
    std::thread importer([&] {
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        for (const a::AssetId id : ids) {
            a::AssetRecord rec;
            if (db.ensure_imported(id, rec)) imported_count.fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::thread poller([&] {
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        for (int k = 0; k < 8; ++k) {
            (void)tp.write("extra/N" + std::to_string(k) + ".json", R"({"k":1})");
            (void)db.poll();
        }
    });
    while (ready.load(std::memory_order_acquire) < 10) std::this_thread::yield();
    go.store(true, std::memory_order_release);
    importer.join();
    poller.join();
    writers_done.store(true, std::memory_order_release);
    for (std::thread& th : threads) th.join();
    JAGE_CHECK(reader_ok.load() == 8 && imported_count.load() == 16);
    for (int k = 0; k < 8; ++k) JAGE_CHECK(db.find_path("extra/N" + std::to_string(k) + ".json") != nullptr);
}

JAGE_TEST(database, the_asset_index_pool_holds_what_is_open_and_nothing_after) {
    const auto held = [] {
        for (const jage::core::MemoryRow& r : jage::core::memory_report().rows) if (r.name == "asset-index") return r.bytes;
        return std::uint64_t{0};
    };
    const TempProject tp("db-pool");
    const std::uint64_t before = held();
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        const std::uint64_t empty = held();
        for (int i = 0; i < 50; ++i) JAGE_CHECK(tp.write("a_name_longer_than_a_string_keeps_inside_" + std::to_string(i) + ".json", R"({"type":"scene"})"));
        db.scan();
        JAGE_CHECK(db.save());
        const std::uint64_t full = held();
        JAGE_CHECK(empty >= before && full >= empty + 50 * (2 * sizeof(a::AssetRecord) + sizeof(a::ManifestEntry)));
        const a::Manifest copy = db.manifest();
        JAGE_CHECK(copy.entries().size() == 50 && held() == full);  // a copy shares its blocks: they count once
        std::printf("    asset-index: %llu bytes with nothing open, %llu for 50 entries\n", static_cast<unsigned long long>(before), static_cast<unsigned long long>(full - before));
    }
    JAGE_CHECK(held() == before);
}

JAGE_TEST(database, replaced_record_snapshots_are_freed_when_no_reader_holds_them) {
    TempProject tp("db-snapshot-reclaim");
    JAGE_CHECK(tp.write("docs/live.json", R"({"rev":0})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.records().size() == 1 && db.live_snapshot_count() == 1);
    for (int i = 1; i <= 100; ++i) {
        JAGE_CHECK(tp.write("docs/live.json", R"({"rev":)" + std::to_string(i) + ",\"pad\":\"" + std::string(static_cast<std::size_t>(i), 'x') + "\"}"));
        db.scan();
    }
    JAGE_CHECK(db.records().size() == 1 && db.live_snapshot_count() == 1);
    auto held = db.find_path("docs/live.json");
    JAGE_CHECK(held != nullptr && db.live_snapshot_count() == 1);
    const jage::core::Sha256 before = held->content_hash;
    JAGE_CHECK(tp.write("docs/live.json", R"({"rev":101,"pad":"final"})"));
    db.scan();
    JAGE_CHECK(db.live_snapshot_count() == 2 && held->content_hash == before);
    const auto latest = db.find_path("docs/live.json");
    JAGE_CHECK(latest != nullptr && !(latest->content_hash == before));
    held.reset();
    JAGE_CHECK(db.live_snapshot_count() == 1);
}

JAGE_TEST(database, concurrent_loader_manifest_reads_do_not_race_with_poll) {
    TempProject tp("db-loader-race");
    JAGE_CHECK(tp.write("docs/seed.json", R"({"ok":true})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    std::atomic<bool> stop{false};
    std::atomic<int> reader_iters{0};
    std::thread reader([&] {
        const a::AssetId missing_mesh = a::AssetId::parse("00000000dead0001");
        const a::AssetId missing_mat = a::AssetId::parse("00000000dead0002");
        while (!stop.load(std::memory_order_acquire)) {
            std::vector<a::MeshPrimitive> prims;
            jage::core::Sha256 hash;
            std::string err;
            (void)a::load_model_primitives(db, missing_mesh, prims, hash, err);
            a::ModelMaterial mat;
            (void)a::load_model_material(db, missing_mat, mat, err);
            reader_iters.fetch_add(1, std::memory_order_relaxed);
        }
    });
    for (int i = 0; i < 64; ++i) {
        JAGE_CHECK(tp.write("docs/f" + std::to_string(i) + ".json", R"({"i":)" + std::to_string(i) + "}"));
        (void)db.poll();
    }
    stop.store(true, std::memory_order_release);
    reader.join();
    JAGE_CHECK(reader_iters.load() > 0);
}

JAGE_TEST(database, poll_queued_import_and_ensure_imported_run_importer_once) {
    struct Gate {
        std::mutex m;
        std::condition_variable cv;
        int entered = 0;
        bool release = false;
        bool fail_run = false;
        std::atomic<int> calls{0};
    };
    static Gate* g_gate = nullptr;
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        a::Importer imp;
        imp.name = "test_gated";
        imp.extensions = {".jage_gated"};
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            Gate* g = g_gate;
            bool should_fail = false;
            if (g != nullptr) {
                g->calls.fetch_add(1, std::memory_order_relaxed);
                {
                    std::unique_lock lk(g->m);
                    ++g->entered;
                    g->cv.notify_all();
                    g->cv.wait(lk, [&] { return g->release; });
                    should_fail = g->fail_run;
                }
            }
            if (should_fail) {
                out.error = "gated fail";
                return;
            }
            (void)p::write_text(p::join(in.intermediate_dir, "partA.bin"), "AAA");
            (void)p::write_text(p::join(in.intermediate_dir, "partB.bin"), "BBB");
            out.kind = a::Kind::Other;
            out.files = {"partA.bin", "partB.bin"};
        };
        a::register_importer(std::move(imp));
    });
    Gate gate;
    gate.fail_run = true;
    g_gate = &gate;
    jage::jobs::start();
    TempProject tp("db-gated-single-producer");
    JAGE_CHECK(tp.write("data/item.jage_gated", "payload"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    (void)db.poll();
    {
        std::unique_lock lk(gate.m);
        JAGE_CHECK(gate.cv.wait_for(lk, std::chrono::seconds(5), [&] { return gate.entered >= 1; }));
    }
    const auto queued = db.find_path("data/item.jage_gated");
    JAGE_CHECK(queued != nullptr);
    const a::AssetId id = queued != nullptr ? queued->id : a::AssetId{};
    a::AssetRecord failed;
    std::atomic<bool> fail_ok{true};
    std::thread waiter_fail([&] {
        fail_ok.store(db.ensure_imported(id, failed), std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const int calls_while_fail_held = gate.calls.load(std::memory_order_relaxed);
    {
        std::lock_guard lk(gate.m);
        gate.release = true;
    }
    gate.cv.notify_all();
    waiter_fail.join();
    JAGE_CHECK(calls_while_fail_held == 1 && gate.calls.load() == 1 && !fail_ok.load() && !failed.imported && failed.error == "gated fail");
    {
        std::lock_guard lk(gate.m);
        gate.entered = 0;
        gate.release = false;
        gate.fail_run = false;
    }
    db.retry(id);
    {
        std::unique_lock lk(gate.m);
        JAGE_CHECK(gate.cv.wait_for(lk, std::chrono::seconds(5), [&] { return gate.entered >= 1; }));
    }
    a::AssetRecord ensured;
    std::atomic<bool> ensure_ok{false};
    std::atomic<bool> ensure_done{false};
    std::thread waiter([&] {
        ensure_ok.store(db.ensure_imported(id, ensured), std::memory_order_release);
        ensure_done.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const int calls_while_held = gate.calls.load(std::memory_order_relaxed);
    {
        std::lock_guard lk(gate.m);
        gate.release = true;
    }
    gate.cv.notify_all();
    waiter.join();
    db.scan();
    g_gate = nullptr;
    jage::jobs::stop();
    JAGE_CHECK(calls_while_held == 2 && gate.calls.load() == 2);
    JAGE_CHECK(ensure_done.load() && ensure_ok.load() && ensured.imported && ensured.intermediate_files.size() == 2);
    JAGE_CHECK(p::exists(p::join(ensured.intermediate_dir, "partA.bin")) && p::exists(p::join(ensured.intermediate_dir, "partB.bin")));
}

JAGE_TEST(database, reentrant_ensure_imported_loads_dependency_and_refuses_cycle) {
    struct Ctx {
        a::Database* db = nullptr;
        a::AssetId dep_id;
        a::AssetId self_id;
        bool dep_ok = false;
        bool self_ok = true;
    };
    static Ctx* g_ctx = nullptr;
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        a::Importer redep;
        redep.name = "test_redep";
        redep.extensions = {".jage_redep"};
        redep.version = 1;
        redep.kind = a::Kind::Other;
        redep.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            if (g_ctx != nullptr && g_ctx->db != nullptr) {
                a::AssetRecord dep;
                g_ctx->dep_ok = g_ctx->db->ensure_imported(g_ctx->dep_id, dep);
            }
            (void)p::write_text(p::join(in.intermediate_dir, "a.bin"), "A");
            out.kind = a::Kind::Other;
            out.files = {"a.bin"};
        };
        a::register_importer(std::move(redep));
        a::Importer recyc;
        recyc.name = "test_recyc";
        recyc.extensions = {".jage_recyc"};
        recyc.version = 1;
        recyc.kind = a::Kind::Other;
        recyc.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            if (g_ctx != nullptr && g_ctx->db != nullptr) {
                a::AssetRecord self;
                g_ctx->self_ok = g_ctx->db->ensure_imported(g_ctx->self_id, self);
            }
            (void)p::write_text(p::join(in.intermediate_dir, "c.bin"), "C");
            out.kind = a::Kind::Other;
            out.files = {"c.bin"};
        };
        a::register_importer(std::move(recyc));
    });
    TempProject tp("db-reentrant");
    JAGE_CHECK(tp.write("data/a.jage_redep", "A") && tp.write("data/b.json", R"({"b":1})") && tp.write("data/c.jage_recyc", "C"));
    const a::AssetId id_a = a::AssetId::parse("000000001357aa01");
    const a::AssetId id_b = a::AssetId::parse("000000001357aa02");
    const a::AssetId id_c = a::AssetId::parse("000000001357aa03");
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[)"
        R"({"id":"000000001357aa01","path":"data/a.jage_redep","licence":"proprietary","settings":{}},)"
        R"({"id":"000000001357aa02","path":"data/b.json","licence":"proprietary","settings":{}},)"
        R"({"id":"000000001357aa03","path":"data/c.jage_recyc","licence":"proprietary","settings":{}}]})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    Ctx ctx{&db, id_b, id_c, false, true};
    g_ctx = &ctx;
    a::AssetRecord rec_a, rec_c;
    const bool ok_a = db.ensure_imported(id_a, rec_a);
    const bool ok_c = db.ensure_imported(id_c, rec_c);
    g_ctx = nullptr;
    JAGE_CHECK(ok_a && ctx.dep_ok && rec_a.imported);
    const auto rec_b = db.find(id_b);
    JAGE_CHECK(rec_b != nullptr && rec_b->imported);
    JAGE_CHECK(ok_c && !ctx.self_ok && rec_c.imported);
}

JAGE_TEST(database, two_thread_import_cycle_is_refused_without_deadlock) {
    struct Ctx {
        a::Database* db = nullptr;
        a::AssetId id_a, id_b;
        std::mutex mu;
        std::condition_variable cv;
        int entered = 0;
        std::atomic<int> refused{0};
    };
    static Ctx* g_ctx = nullptr;
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        a::Importer imp;
        imp.name = "test_2tcyc";
        imp.extensions = {".jage_2tcyc"};
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            if (g_ctx != nullptr && g_ctx->db != nullptr) {
                {
                    std::unique_lock lk(g_ctx->mu);
                    ++g_ctx->entered;
                    g_ctx->cv.notify_all();
                    g_ctx->cv.wait(lk, [] { return g_ctx->entered >= 2; });
                }
                const a::AssetId peer = in.relative.find("a.jage_2tcyc") != std::string::npos ? g_ctx->id_b : g_ctx->id_a;
                a::AssetRecord peer_rec;
                if (!g_ctx->db->ensure_imported(peer, peer_rec)) g_ctx->refused.fetch_add(1, std::memory_order_acq_rel);
            }
            (void)p::write_text(p::join(in.intermediate_dir, "t.bin"), "T");
            out.kind = a::Kind::Other;
            out.files = {"t.bin"};
        };
        a::register_importer(std::move(imp));
    });
    TempProject tp("db-2t-cycle");
    JAGE_CHECK(tp.write("data/a.jage_2tcyc", "A") && tp.write("data/b.jage_2tcyc", "B"));
    const a::AssetId id_a = a::AssetId::parse("000000001357cc01");
    const a::AssetId id_b = a::AssetId::parse("000000001357cc02");
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[)"
        R"({"id":"000000001357cc01","path":"data/a.jage_2tcyc","licence":"proprietary","settings":{}},)"
        R"({"id":"000000001357cc02","path":"data/b.jage_2tcyc","licence":"proprietary","settings":{}}]})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    Ctx ctx;
    ctx.db = &db;
    ctx.id_a = id_a;
    ctx.id_b = id_b;
    g_ctx = &ctx;
    std::atomic<bool> ok_a{false}, ok_b{false};
    jage::test::Thread t1([&] { a::AssetRecord r; ok_a.store(db.ensure_imported(id_a, r), std::memory_order_release); });
    jage::test::Thread t2([&] { a::AssetRecord r; ok_b.store(db.ensure_imported(id_b, r), std::memory_order_release); });
    t1.join();
    t2.join();
    g_ctx = nullptr;
    JAGE_CHECK(ok_a.load() && ok_b.load() && ctx.refused.load() >= 1);
}

JAGE_TEST(database, poll_job_import_cycle_is_refused_without_deadlock) {
    struct Ctx {
        a::Database* db = nullptr;
        a::AssetId id_a, id_b;
        std::mutex mu;
        std::condition_variable cv;
        bool a_entered = false;
        bool b_entered = false;
        bool poll_done = false;
        std::atomic<int> refused{0};
    };
    static Ctx* g_ctx = nullptr;
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        a::Importer imp;
        imp.name = "test_pollcyc";
        imp.extensions = {".jage_pollcyc"};
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            if (g_ctx != nullptr && g_ctx->db != nullptr) {
                const bool is_a = in.relative.find("a.jage_pollcyc") != std::string::npos;
                {
                    std::unique_lock lk(g_ctx->mu);
                    if (is_a) g_ctx->a_entered = true;
                    else g_ctx->b_entered = true;
                    g_ctx->cv.notify_all();
                    g_ctx->cv.wait_for(lk, std::chrono::seconds(5), [] { return g_ctx->a_entered && g_ctx->b_entered && g_ctx->poll_done; });
                }
                const a::AssetId peer = is_a ? g_ctx->id_b : g_ctx->id_a;
                a::AssetRecord peer_rec;
                if (!g_ctx->db->ensure_imported(peer, peer_rec)) g_ctx->refused.fetch_add(1, std::memory_order_acq_rel);
            }
            (void)p::write_text(p::join(in.intermediate_dir, "p.bin"), "P");
            out.kind = a::Kind::Other;
            out.files = {"p.bin"};
        };
        a::register_importer(std::move(imp));
    });
    jage::jobs::start();
    TempProject tp("db-poll-cycle");
    JAGE_CHECK(tp.write("data/a.jage_pollcyc", "A") && tp.write("data/b.jage_pollcyc", "B"));
    const a::AssetId id_a = a::AssetId::parse("000000001357ee01");
    const a::AssetId id_b = a::AssetId::parse("000000001357ee02");
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[)"
        R"({"id":"000000001357ee01","path":"data/a.jage_pollcyc","licence":"proprietary","settings":{}},)"
        R"({"id":"000000001357ee02","path":"data/b.jage_pollcyc","licence":"proprietary","settings":{}}]})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    Ctx ctx;
    ctx.db = &db;
    ctx.id_a = id_a;
    ctx.id_b = id_b;
    g_ctx = &ctx;
    std::mutex done_mu;
    std::condition_variable done_cv;
    bool finished = false;
    std::atomic<bool> ok_a{false};
    std::thread importer_a([&] {
        a::AssetRecord r;
        ok_a.store(db.ensure_imported(id_a, r), std::memory_order_release);
        {
            std::lock_guard lk(done_mu);
            finished = true;
        }
        done_cv.notify_all();
    });
    {
        std::unique_lock lk(ctx.mu);
        JAGE_CHECK(ctx.cv.wait_for(lk, std::chrono::seconds(5), [&] { return ctx.a_entered; }));
    }
    (void)db.poll();
    {
        std::lock_guard lk(ctx.mu);
        ctx.poll_done = true;
    }
    ctx.cv.notify_all();
    bool completed = false;
    {
        std::unique_lock lk(done_mu);
        completed = done_cv.wait_for(lk, std::chrono::seconds(3), [&] { return finished; });
    }
    if (!completed) {
        std::printf("    poll-job import cycle timed out after 3s (deadlock)\n");
        std::fflush(stdout);
        JAGE_CHECK(completed);
        std::_Exit(1);
    }
    importer_a.join();
    db.scan();
    g_ctx = nullptr;
    jage::jobs::stop();
    const auto rec_b = db.find(id_b);
    JAGE_CHECK(ok_a.load() && rec_b != nullptr && rec_b->imported && ctx.refused.load() >= 1);
}

JAGE_TEST(database, manifest_settings_write_does_not_race_with_concurrent_import) {
    TempProject tp("db-manifest-settings-race");
    std::string manifest_entries;
    std::vector<a::AssetId> ids;
    for (int i = 0; i < 16; ++i) {
        const std::string name = "data/item_" + std::to_string(i) + ".json";
        JAGE_CHECK(tp.write(name, R"({"i":)" + std::to_string(i) + "}"));
        char hex[17];
        std::snprintf(hex, sizeof hex, "000000001357dd%02x", i);
        ids.push_back(a::AssetId::parse(hex));
        if (i != 0) manifest_entries += ",";
        manifest_entries += std::string(R"({"id":")") + hex + R"(","path":")" + name + R"(","licence":"proprietary","settings":{}})";
    }
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[)" + manifest_entries + "]}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    std::atomic<bool> stop{false};
    jage::test::Thread writer([&] {
        for (int iter = 0; !stop.load(std::memory_order_acquire) || iter < 20; ++iter) {
            jage::core::json::Object o;
            o.emplace_back("max_size", jage::core::json::Value(iter % 2 == 0 ? 512 : 1024));
            (void)db.set_entry_settings(ids[static_cast<std::size_t>(iter) % ids.size()], jage::core::json::Value(std::move(o)));
        }
    });
    std::atomic<int> imported{0};
    jage::test::Thread loader([&] {
        for (const a::AssetId id : ids) {
            a::AssetRecord rec;
            if (db.ensure_imported(id, rec) && rec.imported) imported.fetch_add(1, std::memory_order_relaxed);
            const auto snap = db.manifest_snapshot();
            JAGE_CHECK(snap != nullptr && snap->find(id) != nullptr);
        }
    });
    loader.join();
    stop.store(true, std::memory_order_release);
    writer.join();
    JAGE_CHECK(imported.load() == static_cast<int>(ids.size()));
}

JAGE_TEST(database, scan_does_not_deadlock_when_importer_calls_lookup) {
    struct Ctx {
        a::Database* db = nullptr;
        a::AssetId other;
        std::atomic<bool> looked_up{false};
    };
    static Ctx* g_ctx = nullptr;
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        a::Importer imp;
        imp.name = "test_scanlook";
        imp.extensions = {".jage_scanlook"};
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            if (g_ctx != nullptr && g_ctx->db != nullptr) {
                const auto r = g_ctx->db->lookup(g_ctx->other);
                g_ctx->looked_up.store(r != nullptr, std::memory_order_release);
            }
            (void)p::write_text(p::join(in.intermediate_dir, "s.bin"), "S");
            out.kind = a::Kind::Other;
            out.files = {"s.bin"};
        };
        a::register_importer(std::move(imp));
    });
    jage::jobs::start();
    TempProject tp("db-scan-lookup");
    JAGE_CHECK(tp.write("data/target.json", R"({"t":1})") && tp.write("data/caller.jage_scanlook", "X"));
    const a::AssetId id_target = a::AssetId::parse("000000001357bb01");
    const a::AssetId id_caller = a::AssetId::parse("000000001357bb02");
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[)"
        R"({"id":"000000001357bb01","path":"data/target.json","licence":"proprietary","settings":{}},)"
        R"({"id":"000000001357bb02","path":"data/caller.jage_scanlook","licence":"proprietary","settings":{}}]})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    Ctx ctx{&db, id_target, false};
    g_ctx = &ctx;
    db.scan();
    g_ctx = nullptr;
    jage::jobs::stop();
    const auto rec = db.find(id_caller);
    JAGE_CHECK(ctx.looked_up.load() && rec != nullptr && rec->imported);
}

JAGE_TEST(database, manifest_snapshot_publishes_missing_mark_across_open_poll_and_mutation) {
    TempProject tp("db-manifest-missing");
    JAGE_CHECK(tp.write("data/ghost.json", R"({"g":1})"));
    const a::AssetId id = a::AssetId::parse("000000001357aa01");
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"),
        R"({"version":1,"default_licence":"proprietary","entries":[)"
        R"({"id":"000000001357aa01","path":"data/ghost.json","licence":"proprietary","missing":true,"settings":{}}]})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    auto snap = db.manifest_snapshot();
    const a::ManifestEntry* entry = snap != nullptr ? snap->find_path("data/ghost.json") : nullptr;
    JAGE_CHECK(entry != nullptr && entry->missing);
    db.scan();
    snap = db.manifest_snapshot();
    entry = snap != nullptr ? snap->find_path("data/ghost.json") : nullptr;
    JAGE_CHECK(entry != nullptr && !entry->missing);
    JAGE_CHECK(db.set_entry_missing(id, true));
    snap = db.manifest_snapshot();
    entry = snap != nullptr ? snap->find_path("data/ghost.json") : nullptr;
    JAGE_CHECK(entry != nullptr && entry->missing);
    (void)db.poll();
    snap = db.manifest_snapshot();
    entry = snap != nullptr ? snap->find_path("data/ghost.json") : nullptr;
    JAGE_CHECK(entry != nullptr && !entry->missing);
    JAGE_CHECK(p::remove_file(p::join(tp.root, "assets/data/ghost.json")));
    (void)db.poll();
    snap = db.manifest_snapshot();
    entry = snap != nullptr ? snap->find_path("data/ghost.json") : nullptr;
    JAGE_CHECK(entry != nullptr && entry->missing);
}

JAGE_TEST(cache, derivations_are_content_addressed_locally_and_through_the_server) {
    TempProject tp("cache");
    a::DerivationCache local(p::join(tp.root, "cache/derived"));
    a::DerivationKey k;
    k.input("source", jage::core::sha256("hello"));
    k.input("tool", "bc7");
    k.input("version", std::uint64_t{3});
    const jage::core::Sha256 key = k.finish();
    a::DerivationKey k2;
    k2.input("source", jage::core::sha256("hello"));
    k2.input("tool", "bc7");
    k2.input("version", std::uint64_t{4});
    JAGE_CHECK(!(k2.finish() == key));
    int produced = 0;
    std::vector<std::uint8_t> out;
    JAGE_CHECK(local.derive(key, [&](std::vector<std::uint8_t>& o) { ++produced; o = {1, 2, 3}; return true; }, out));
    JAGE_CHECK(local.derive(key, [&](std::vector<std::uint8_t>& o) { ++produced; o = {9}; return true; }, out));
    JAGE_CHECK(produced == 1 && out.size() == 3 && local.hits() == 1 && local.misses() == 1 && local.has(key));
    // a cache server on a free port serves what one machine wrote to another
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    const std::string url = server.url();
    a::DerivationCache machine_a(p::join(tp.root, "cache-a"), a::testing::patient({url, "", ""}));
    a::DerivationCache machine_b(p::join(tp.root, "cache-b"), a::testing::patient({url, "", ""}));
    std::vector<std::uint8_t> a_out, b_out;
    JAGE_CHECK(machine_a.derive(key, [&](std::vector<std::uint8_t>& o) { o = {7, 7, 7, 7}; return true; }, a_out));
    int b_produced = 0;
    JAGE_CHECK(machine_b.derive(key, [&](std::vector<std::uint8_t>& o) { ++b_produced; o = {0}; return true; }, b_out));
    JAGE_CHECK(b_produced == 0 && b_out.size() == 4 && machine_b.server_hits() == 1 && machine_b.has(key));
}

JAGE_TEST(cache, derivation_cache_evicts_oldest_textures_and_glyph_sets_past_project_bound_and_rederives_identical_bytes) {
    TempProject tp("cache-evict");
    std::string fixtures;
    JAGE_CHECK(p::get_env("JAGE_ASSETS_FIXTURES", fixtures) && !fixtures.empty());
    std::vector<std::uint8_t> font_bytes;
    JAGE_CHECK(p::read_file(p::join(fixtures, "font/Roboto-Regular.ttf"), font_bytes));
    a::Font font;
    std::string error;
    JAGE_CHECK(font.load(font_bytes, error));
    const jage::core::Sha256 font_hash = jage::core::sha256(font_bytes);

    // Default bound when unset in project.json is 4 GiB; string sizes, 0 (unbounded) and invalid values all follow the documented rule.
    JAGE_CHECK(a::derivation_cache_max_bytes_for_project(tp.root) == a::kDefaultDerivationCacheMaxBytes);
    JAGE_CHECK(p::write_text(p::join(tp.root, "project.json"),
        R"({"format":"jage-project","version":1,"name":"Evict","documents":[],"settings":{"cache":{"derivation_max_bytes":"64K"}},"profiles":[]})"));
    JAGE_CHECK(a::derivation_cache_max_bytes_for_project(tp.root) == 65536u);
    JAGE_CHECK(p::write_text(p::join(tp.root, "project.json"),
        R"({"format":"jage-project","version":1,"name":"Evict","documents":[],"settings":{"cache":{"derivation_max_bytes":0}},"profiles":[]})"));
    JAGE_CHECK(a::derivation_cache_max_bytes_for_project(tp.root) == 0u);
    JAGE_CHECK(p::write_text(p::join(tp.root, "project.json"),
        R"({"format":"jage-project","version":1,"name":"Evict","documents":[],"settings":{"cache":{"derivation_max_bytes":-5}},"profiles":[]})"));
    JAGE_CHECK(a::derivation_cache_max_bytes_for_project(tp.root) == a::kDefaultDerivationCacheMaxBytes);

    // Small bound configured in project.json so derived textures and font glyph sets overflow it.
    constexpr std::uint64_t kBound = 65536u;
    JAGE_CHECK(p::write_text(p::join(tp.root, "project.json"),
        R"({"format":"jage-project","version":1,"name":"Evict","documents":[],"settings":{"cache":{"derivation_max_bytes":65536}},"profiles":[]})"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    a::DerivationCache& cache = db.derivations();
    JAGE_CHECK(cache.max_bytes() == kBound);

    std::vector<jage::core::Sha256> tex_keys, font_keys;
    std::vector<std::vector<std::uint8_t>> tex_bytes, font_atlas_bytes;
    std::vector<a::Image> tex_images;
    std::vector<jage::core::Sha256> tex_hashes;
    std::vector<a::TextureTarget> tex_targets;
    std::vector<a::AtlasTarget> font_targets;

    for (int i = 0; i < 6; ++i) {
        a::Image img;
        img.width = 64;
        img.height = 64;
        img.format = a::PixelFormat::RGBA8;
        img.srgb = true;
        img.pixels.resize(64u * 64u * 4u);
        for (std::size_t k = 0; k < img.pixels.size(); ++k) img.pixels[k] = static_cast<std::uint8_t>((k * 7 + static_cast<std::size_t>(i) * 31) & 0xFFu);
        const jage::core::Sha256 ih = jage::core::sha256(img.pixels);
        a::TextureTarget tt;
        tt.format = jage::rhi::Format::BC7Srgb;
        tt.quality = 0;
        tt.mips.enabled = true;
        a::TextureBlob tb;
        JAGE_CHECK(a::derive_texture(cache, img, a::TextureRole::Color, ih, tt, tb, error));
        tex_keys.push_back(a::texture_derivation_key(ih, tt));
        tex_bytes.push_back(a::serialize_texture(tb));
        tex_images.push_back(std::move(img));
        tex_hashes.push_back(ih);
        tex_targets.push_back(tt);

        a::AtlasTarget at;
        at.pixel_size = 24.0f + static_cast<float>(i) * 2.0f;
        at.radius = 4.0f;
        at.max_width = 256;
        at.ranges = {{0x41u, 0x5Au}};
        a::FontAtlas fa;
        JAGE_CHECK(a::derive_atlas(cache, font, font_hash, at, fa, error));
        font_keys.push_back(a::font_derivation_key(font_hash, at));
        font_atlas_bytes.push_back(a::serialize_atlas(fa));
        font_targets.push_back(at);
    }

    std::size_t dropped_textures = 0, dropped_fonts = 0;
    std::size_t first_dropped_tex = tex_keys.size(), first_dropped_font = font_keys.size();
    for (std::size_t i = 0; i < tex_keys.size(); ++i) {
        if (!cache.has(tex_keys[i])) {
            ++dropped_textures;
            if (first_dropped_tex == tex_keys.size()) first_dropped_tex = i;
        }
    }
    for (std::size_t i = 0; i < font_keys.size(); ++i) {
        if (!cache.has(font_keys[i])) {
            ++dropped_fonts;
            if (first_dropped_font == font_keys.size()) first_dropped_font = i;
        }
    }
    JAGE_CHECK(dropped_textures > 0 && dropped_fonts > 0 && cache.evictions() >= dropped_textures + dropped_fonts && cache.bytes() <= kBound);

    // Dropped texture and dropped glyph set re-derive on next use with identical bytes.
    if (first_dropped_tex < tex_keys.size()) {
        a::TextureBlob tb2;
        JAGE_CHECK(a::derive_texture(cache, tex_images[first_dropped_tex], a::TextureRole::Color, tex_hashes[first_dropped_tex], tex_targets[first_dropped_tex], tb2, error));
        JAGE_CHECK(a::serialize_texture(tb2) == tex_bytes[first_dropped_tex]);
    }
    if (first_dropped_font < font_keys.size()) {
        a::FontAtlas fa2;
        JAGE_CHECK(a::derive_atlas(cache, font, font_hash, font_targets[first_dropped_font], fa2, error));
        JAGE_CHECK(a::serialize_atlas(fa2) == font_atlas_bytes[first_dropped_font]);
    }

    // Oldest use is dropped first (LRU, not FIFO): reading an older entry keeps it alive ahead of a newer unused one.
    a::DerivationCache lru(p::join(tp.root, "lru-order"), std::string_view{}, 1000u);
    const jage::core::Sha256 ka = jage::core::sha256("lru-a"), kb = jage::core::sha256("lru-b"), kc = jage::core::sha256("lru-c");
    const std::vector<std::uint8_t> blob400(400u, 0x42u);
    JAGE_CHECK(lru.write(ka, blob400) && lru.write(kb, blob400));
    std::vector<std::uint8_t> read_back;
    JAGE_CHECK(lru.read(ka, read_back) && read_back.size() == 400u);  // ka is now newer than kb
    JAGE_CHECK(lru.write(kc, blob400));
    JAGE_CHECK(lru.has(ka) && !lru.has(kb) && lru.has(kc) && lru.bytes() == 800u);

    // Pinned entries held by a running build or player are never evicted (in-process or from a second handle on the same directory).
    a::DerivationCache pinned_cache(p::join(tp.root, "pinned"), std::string_view{}, 800u);
    a::DerivationCache peer_cache(p::join(tp.root, "pinned"), std::string_view{}, 800u);
    const jage::core::Sha256 kp = jage::core::sha256("pinned-entry"), ku1 = jage::core::sha256("unpinned-1"), ku2 = jage::core::sha256("unpinned-2");
    JAGE_CHECK(pinned_cache.write(kp, blob400));
    {
        a::DerivationCache::PinScope hold(pinned_cache);
        hold.pin(kp);
        JAGE_CHECK(peer_cache.write(ku1, blob400) && peer_cache.write(ku2, blob400));
        JAGE_CHECK(pinned_cache.has(kp) && !pinned_cache.has(ku1) && pinned_cache.has(ku2));
        // Even with a bound smaller than the pinned entry, the pinned entry stays while held.
        pinned_cache.set_max_bytes(300u);
        JAGE_CHECK(pinned_cache.has(kp) && !pinned_cache.has(ku2));
        hold.release();
    }
    JAGE_CHECK(pinned_cache.bytes() <= 300u && !pinned_cache.has(kp));

    // Read-only mounted cache is left alone and keeps derived bytes in memory.
    struct RoTree final : p::MountedTree {
        std::map<std::string, std::vector<std::uint8_t>> files;
        bool read(std::string_view r, std::vector<std::uint8_t>& out) const override {
            const auto it = files.find(std::string(r));
            if (it == files.end()) return false;
            out = it->second;
            return true;
        }
        bool stat(std::string_view r, p::FileInfo& out) const override {
            out = p::FileInfo{};
            if (r.empty()) { out.directory = true; return true; }
            const auto it = files.find(std::string(r));
            if (it == files.end()) return false;
            out.size = it->second.size();
            return true;
        }
        bool list(std::string_view, std::vector<p::FileInfo>& out) const override { out.clear(); return true; }
    };
    const std::string ro_mount = p::join(tp.root, "ro-mount");
    auto ro_tree = std::make_shared<RoTree>();
    const std::string kp_rel = kp.hex().substr(0, 2) + "/" + kp.hex();
    ro_tree->files[kp_rel] = blob400;
    p::mount(ro_mount, ro_tree);
    {
        a::DerivationCache ro_cache(ro_mount, std::string_view{}, 100u);
        JAGE_CHECK(ro_cache.read_only() && ro_cache.evict() == 0);
        std::vector<std::uint8_t> got;
        JAGE_CHECK(ro_cache.read(kp, got) && got == blob400);
        JAGE_CHECK(ro_cache.derive(ku1, [&](std::vector<std::uint8_t>& o) { o = blob400; return true; }, got) && got == blob400);
        JAGE_CHECK(ro_cache.evictions() == 0 && ro_cache.has(kp));
    }
    p::unmount(ro_mount);

    // A cache path that cannot be created (a regular file where a folder is expected) fails writes cleanly regardless of effective user.
    const std::string blocked_dir = p::join(tp.root, "blocked-by-file");
    JAGE_CHECK(p::write_text(blocked_dir, "not a directory"));
    {
        a::DerivationCache blocked(blocked_dir, std::string_view{}, 100u);
        JAGE_CHECK(blocked.evict() == 0);
        JAGE_CHECK(!blocked.write(kc, blob400));
        std::vector<std::uint8_t> got;
        JAGE_CHECK(blocked.derive(kc, [&](std::vector<std::uint8_t>& o) { o = blob400; return true; }, got) && got == blob400);
        JAGE_CHECK(!blocked.has(kc) && blocked.evictions() == 0);
    }

#if !defined(_WIN32)
    // A real directory the process cannot write is also left completely untouched; probe writeability instead of checking uid.
    const std::string ro_dir = p::join(tp.root, "ro-fs");
    {
        a::DerivationCache prep(ro_dir, std::string_view{}, 0u);
        JAGE_CHECK(prep.write(ka, blob400) && prep.write(kb, blob400));
    }
    JAGE_CHECK(::chmod(ro_dir.c_str(), 0555) == 0);
    const std::string ro_probe = p::join(ro_dir, ".jage-ro-probe");
    if (p::create_exclusive(ro_probe, {}, nullptr, false)) {
        (void)p::remove_file(ro_probe);
        std::printf("cache: skipping chmod 0555 directory sub-case (effective user can write a 0555 folder)\n");
    } else {
        a::DerivationCache ro_fs(ro_dir, std::string_view{}, 100u);
        JAGE_CHECK(ro_fs.evict() == 0);
        std::vector<std::uint8_t> got;
        JAGE_CHECK(ro_fs.read(ka, got) && got == blob400);
        JAGE_CHECK(ro_fs.read(kb, got) && got == blob400);
        JAGE_CHECK(ro_fs.derive(kc, [&](std::vector<std::uint8_t>& o) { o = blob400; return true; }, got) && got == blob400);
        JAGE_CHECK(ro_fs.has(ka) && ro_fs.has(kb) && !ro_fs.has(kc) && ro_fs.evictions() == 0);
    }
    (void)::chmod(ro_dir.c_str(), 0755);
#endif
}

// Bug: a cache folder whose listing broke off hid the hold of another process, and what that one uses was evicted.
JAGE_TEST(cache, a_cache_folder_that_is_not_read_whole_evicts_nothing) {
    TempProject tp("cache-listing-breaks");
    const std::string dir = p::join(tp.root, "derived");
    const jage::core::Sha256 ka = jage::core::sha256("cut-a"), kb = jage::core::sha256("cut-b");
    p::FileLock other;
    {
        a::DerivationCache writer(dir, std::string_view{}, 0u);
        const std::vector<std::uint8_t> blob(400u, 0x5Au);
        JAGE_CHECK(writer.write(ka, blob) && writer.write(kb, blob) && other.acquire(p::join(dir, ".hold-other-1.lock")) && other.write_note("*\n"));
    }
    a::DerivationCache cache(dir, std::string_view{}, 100u);
    JAGE_CHECK(cache.evict() == 0 && cache.has(ka) && cache.has(kb));
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/derived"); });
    const std::uint64_t evicted = cache.evict();
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(evicted == 0 && cache.has(ka) && cache.has(kb));
    other.release();
    JAGE_CHECK(cache.evict() > 0);
}

JAGE_TEST(cache_touch_child, touch) {
    std::string dir, tag;
    JAGE_CHECK(p::get_env("JAGE_TEST_CACHE_DIR", dir) && p::get_env("JAGE_TEST_CACHE_TAG", tag));
    const jage::core::Sha256 key = jage::core::sha256(tag);
    a::DerivationCache cache(dir, std::string_view{}, 0u);
    std::vector<std::uint8_t> out;
    JAGE_CHECK(cache.read(key, out) && out.size() == 400u);
}

JAGE_TEST(cache_evict_child, evict) {
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_TEST_CACHE_DIR", dir));
    a::DerivationCache cache(dir, std::string_view{}, 900u);
    const jage::core::Sha256 ka = jage::core::sha256("proc-lru-a");
    const jage::core::Sha256 kb = jage::core::sha256("proc-lru-b");
    const jage::core::Sha256 kc = jage::core::sha256("proc-lru-c");
    const std::vector<std::uint8_t> blob400(400u, 0x5Au);
    JAGE_CHECK(cache.write(kc, blob400));
    JAGE_CHECK(cache.has(ka) && !cache.has(kb) && cache.has(kc) && cache.bytes() <= 900u);
}

// A build of another process: it holds the whole cache, finds none of what a clearing moved away and makes it again.
JAGE_TEST(cache_hold_child, hold) {
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_TEST_CACHE_DIR", dir));
    a::DerivationCache cache(dir, std::string_view{}, 0u);
    const a::DerivationCache::PinScope build(cache, true, true);
    for (const char* name : {"clear-a", "clear-b"}) {
        const jage::core::Sha256 key = jage::core::sha256(name);
        JAGE_CHECK(!cache.has(key) && cache.write(key, std::vector<std::uint8_t>(400u, 0x44u)));
    }
}

JAGE_TEST(cache, derivation_cache_lru_persists_across_processes_and_invalid_setting_warns_once) {
    TempProject tp("cache-lru-procs");
    // Invalid derivation_max_bytes setting warns once per process for a project, not on every call.
    JAGE_CHECK(p::write_text(p::join(tp.root, "project.json"),
        R"({"format":"jage-project","version":1,"name":"WarnOnce","documents":[],"settings":{"cache":{"derivation_max_bytes":"bad-size"}},"profiles":[]})"));
    int warnings = 0;
    void* prev_user = nullptr;
    const auto prev_sink = jage::core::diagnostic_sink(&prev_user);
    struct SinkCtx { int* count; jage::core::DiagnosticSink prev; void* prev_user; } ctx{&warnings, prev_sink, prev_user};
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto& c = *static_cast<SinkCtx*>(u);
        if (d.severity == jage::core::Severity::Warning && d.message.find("derivation_max_bytes") != std::string::npos) ++(*c.count);
        if (c.prev != nullptr) c.prev(d, c.prev_user);
    }, &ctx);
    JAGE_CHECK(a::derivation_cache_max_bytes_for_project(tp.root) == a::kDefaultDerivationCacheMaxBytes);
    JAGE_CHECK(a::derivation_cache_max_bytes_for_project(tp.root) == a::kDefaultDerivationCacheMaxBytes);
    jage::core::set_diagnostic_sink(prev_sink, prev_user);
    JAGE_CHECK(warnings == 1);

    // A local hit renews a file time older than a day, so another process evicts by oldest use; a younger one is no write.
    const std::string lru_dir = p::join(tp.root, "lru-procs");
    const jage::core::Sha256 ka = jage::core::sha256("proc-lru-a");
    const jage::core::Sha256 kb = jage::core::sha256("proc-lru-b");
    const jage::core::Sha256 kc = jage::core::sha256("proc-lru-c");
    const std::vector<std::uint8_t> blob400(400u, 0x5Au);
    {
        a::DerivationCache writer(lru_dir, std::string_view{}, 0u);
        JAGE_CHECK(writer.write(ka, blob400));
        p::sleep_ns(25'000'000);
        JAGE_CHECK(writer.write(kb, blob400));
        p::sleep_ns(25'000'000);
        constexpr std::int64_t kHourNs = 3600ll * 1'000'000'000;
        const std::int64_t now = p::wall_ns();
        JAGE_CHECK(p::set_modified_time(writer.path_of(ka), now - 48 * kHourNs) && p::set_modified_time(writer.path_of(kb), now - 23 * kHourNs));
        p::FileInfo ia, ib, read;
        JAGE_CHECK(p::stat(writer.path_of(ka), ia) && p::stat(writer.path_of(kb), ib) && ib.modified_ns > ia.modified_ns);
        std::vector<std::uint8_t> out;
        JAGE_CHECK(writer.read(kb, out) && p::stat(writer.path_of(kb), read) && read.modified_ns == ib.modified_ns);
    }
    const std::string exe = p::executable_path();
    JAGE_CHECK(!exe.empty());
    JAGE_CHECK(p::set_env("JAGE_TEST_CACHE_DIR", lru_dir) && p::set_env("JAGE_TEST_CACHE_TAG", "proc-lru-a"));
    p::ProcessResult touch_res;
    const std::string_view touch_args[] = {"cache_touch_child"};
    JAGE_CHECK(jage::test::run_process(exe, touch_args, touch_res));
    (void)p::unset_env("JAGE_TEST_CACHE_TAG");
    {
        a::DerivationCache probe(lru_dir, std::string_view{}, 0u);
        p::FileInfo ia, ib;
        JAGE_CHECK(p::stat(probe.path_of(ka), ia) && p::stat(probe.path_of(kb), ib) && ia.modified_ns > ib.modified_ns);
    }
    p::ProcessResult evict_res;
    const std::string_view evict_args[] = {"cache_evict_child"};
    JAGE_CHECK(jage::test::run_process(exe, evict_args, evict_res));
    (void)p::unset_env("JAGE_TEST_CACHE_DIR");
    a::DerivationCache verify(lru_dir, std::string_view{}, 0u);
    JAGE_CHECK(verify.has(ka) && !verify.has(kb) && verify.has(kc));
}

JAGE_TEST(cache, clear_removes_every_entry_nothing_holds_and_none_while_a_build_or_a_player_does) {
    TempProject tp("cache-clear");
    const std::string dir = p::join(tp.root, "derived");
    const std::vector<std::uint8_t> blob(400u, 0x43u);
    const jage::core::Sha256 ka = jage::core::sha256("clear-a"), kb = jage::core::sha256("clear-b");
    a::DerivationCache session(dir, std::string_view{}, 0u), other(dir, std::string_view{}, 0u);
    JAGE_CHECK(a::DerivationCache(p::join(tp.root, "none"), std::string_view{}, 0u).clear().entries == 0 && !p::exists(p::join(tp.root, "none")));
    JAGE_CHECK(session.write(ka, blob) && session.write(kb, blob));
    {
        const a::DerivationCache::PinScope build(session, true);
        const a::DerivationCache::Cleared held = other.clear();
        JAGE_CHECK(held.held && held.entries == 0 && other.has(ka) && other.has(kb));
    }
    {
        a::DerivationCache::PinScope one(session);
        one.pin(ka);
        const a::DerivationCache::Cleared some = other.clear();
        JAGE_CHECK(!some.held && some.entries == 1 && some.bytes == 400u && some.left == 1 && other.has(ka) && !other.has(kb));
    }
    const a::DerivationCache::Cleared rest = other.clear();
    JAGE_CHECK(rest.entries == 1 && rest.bytes == 400u && rest.left == 0 && !session.has(ka));
    // the handle that was open the whole time makes the entry again
    std::vector<std::uint8_t> got;
    JAGE_CHECK(session.derive(ka, [&](std::vector<std::uint8_t>& o) { o = blob; return true; }, got) && got == blob && other.has(ka));
}

// "Clear, then build": a build that begins once the holds were looked at finds an empty cache and state and keeps what it makes, in this process
// and in another one; the first build of a project without a cache folder is seen as well.
JAGE_TEST(cache, a_build_that_begins_while_the_cache_is_cleared_loses_nothing_it_made) {
    TempProject tp("cache-clear-build");
    const std::string dir = p::join(tp.root, "cache/derived"), state = p::join(tp.root, "cache/build"), file = p::join(state, "state.json");
    const std::vector<std::uint8_t> old(400u, 0x43u), made(400u, 0x44u);
    const jage::core::Sha256 ka = jage::core::sha256("clear-a"), kb = jage::core::sha256("clear-b");
    struct Build {
        std::string dir, file, exe;
        std::vector<std::uint8_t> made;
        bool other_process = false, begun = false, clean = false;
        std::unique_ptr<a::DerivationCache> cache{};
        std::unique_ptr<a::DerivationCache::PinScope> hold{};
    };
    const auto begin = [](void* user, std::string_view) {
        Build& b = *static_cast<Build*>(user);
        if (std::exchange(b.begun, true)) return;
        b.clean = !p::exists(b.file);
        if (b.other_process) {
            p::ProcessResult r;
            const std::string_view args[] = {"cache_hold_child"};
            b.clean = b.clean && jage::test::run_process(b.exe, args, r) && r.exit_code == 0;
        } else {
            b.cache = std::make_unique<a::DerivationCache>(b.dir, std::string_view{}, 0u);
            b.hold = std::make_unique<a::DerivationCache::PinScope>(*b.cache, true, true);
            for (const char* name : {"clear-a", "clear-b"}) {
                const jage::core::Sha256 key = jage::core::sha256(name);
                b.clean = b.clean && !b.cache->has(key) && b.cache->write(key, b.made);
            }
        }
        b.clean = b.clean && p::create_directories(std::string(p::parent_path(b.file))) && p::write_text(b.file, "new");
    };
    JAGE_CHECK(p::set_env("JAGE_TEST_CACHE_DIR", dir));
    for (const bool other_process : {false, true}) {
        a::DerivationCache cache(dir, std::string_view{}, 0u);
        JAGE_CHECK(cache.write(ka, old) && cache.write(kb, old) && p::create_directories(state) && p::write_text(file, "old"));
        Build b{dir, file, p::executable_path(), made, other_process};
        p::detail::set_remove_pause(begin, &b);
        const std::string beside[] = {state};
        const a::DerivationCache::Cleared cleared = cache.clear(beside);
        p::detail::set_remove_pause(nullptr, nullptr);
        JAGE_CHECK(b.begun && b.clean && !cleared.held && cleared.entries == 3 && cleared.left == 0);
        std::string text;
        std::vector<std::uint8_t> got;
        for (const jage::core::Sha256& key : {ka, kb}) JAGE_CHECK(p::read_file(cache.path_of(key), got) && got == made);
        JAGE_CHECK(p::read_text(file, text) && text == "new");
        // while it runs nothing goes, the folders beside the cache neither
        if (!other_process) JAGE_CHECK(cache.clear(beside).held && cache.has(ka) && p::exists(file));
    }
    (void)p::unset_env("JAGE_TEST_CACHE_DIR");
    // a fresh clone: the first build's hold is a file another process sees
    const std::string fresh = p::join(tp.root, "clone/cache/derived");
    a::DerivationCache first(fresh, std::string_view{}, 0u);
    const a::DerivationCache::PinScope hold(first, true, true);
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(fresh, files) && std::any_of(files.begin(), files.end(), [](const p::FileInfo& f) { return f.name.starts_with(".hold-"); }));
}

// A hold file whose process has ended (its lock can be taken) is removed by the next process that opens the cache, whatever the
// cache's size; a live hold stays, and this process's own hold files go without a destructor on the quit watchdog's path.
JAGE_TEST(cache, touch_marks_writable_hits_used_and_a_session_counts_them) {
    TempProject tp("cache-touch");
    const std::string dir = p::join(tp.root, "derived");
    const jage::core::Sha256 ka = jage::core::sha256("touch-a");
    const jage::core::Sha256 kb = jage::core::sha256("touch-b");
    const jage::core::Sha256 kc = jage::core::sha256("touch-c");
    const jage::core::Sha256 km = jage::core::sha256("touch-missing");
    const std::vector<std::uint8_t> blob(400u, 0x41u);
    {
        a::DerivationCache writer(dir, std::string_view{}, 0u);
        JAGE_CHECK(writer.write(ka, blob));
        p::sleep_ns(25000000);
        JAGE_CHECK(writer.write(kb, blob));
        p::sleep_ns(25000000);
        JAGE_CHECK(!writer.touch(km));
        a::DerivationCache::UseSession session(writer, "touch", false);
        JAGE_CHECK(writer.touch(ka));
        session.started();
        const a::DerivationCache::UseSession::Use use = session.finish();
        JAGE_CHECK(use.entries == 1u && use.bytes == 400u);
        JAGE_CHECK(p::remove_directory(p::join(dir, ".used")));  // the file's time alone from here on
    }
    // Evicting past 900 bytes after writing kc drops untouched kb and keeps touched ka.
    {
        a::DerivationCache evictor(dir, std::string_view{}, 900u);
        JAGE_CHECK(evictor.write(kc, blob));
        JAGE_CHECK(evictor.has(ka) && !evictor.has(kb) && evictor.has(kc));
    }
    // A read-only mounted cache answers touch without mutating anything.
    struct RoTouchTree final : p::MountedTree {
        std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
        bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
            const auto it = files.find(rel);
            if (it == files.end()) return false;
            out = it->second;
            return true;
        }
        bool stat(std::string_view rel, p::FileInfo& out) const override {
            const auto it = files.find(rel);
            if (it == files.end()) return false;
            out.size = it->second.size();
            return true;
        }
        bool list(std::string_view, std::vector<p::FileInfo>& out) const override { out.clear(); return true; }
    };
    const std::string ro_mount = p::join(tp.root, "ro-touch");
    auto ro_tree = std::make_shared<RoTouchTree>();
    ro_tree->files[ka.hex().substr(0, 2) + "/" + ka.hex()] = blob;
    p::mount(ro_mount, ro_tree);
    {
        a::DerivationCache ro(ro_mount, std::string_view{}, 900u);
        JAGE_CHECK(ro.read_only() && ro.touch(ka) && !ro.touch(km));
    }
    p::unmount(ro_mount);
#if !defined(_WIN32)
    // An unwritable directory leaves the file mtime untouched on touch.
    const std::string ro_dir = p::join(tp.root, "ro-touch-fs");
    {
        a::DerivationCache prep(ro_dir, std::string_view{}, 0u);
        JAGE_CHECK(prep.write(ka, blob));
    }
    const std::string ro_file = p::join(p::join(ro_dir, ka.hex().substr(0, 2)), ka.hex());
    p::FileInfo before_ro;
    JAGE_CHECK(p::stat(ro_file, before_ro));
    JAGE_CHECK(::chmod(ro_dir.c_str(), 0555) == 0);
    const std::string ro_probe = p::join(ro_dir, ".jage-ro-touch-probe");
    if (p::create_exclusive(ro_probe, {}, nullptr, false)) {
        (void)p::remove_file(ro_probe);
    } else {
        p::sleep_ns(25000000);
        a::DerivationCache ro_fs(ro_dir, std::string_view{}, 900u);
        JAGE_CHECK(ro_fs.touch(ka) && !ro_fs.touch(km));
        p::FileInfo after_ro;
        JAGE_CHECK(p::stat(ro_file, after_ro) && after_ro.modified_ns == before_ro.modified_ns);
    }
    (void)::chmod(ro_dir.c_str(), 0755);
#endif
}

JAGE_TEST(cache, a_session_and_a_hold_before_the_folder_is_made_see_writes_across_a_symlink) {
#if !defined(_WIN32)
    TempProject tp("cache-symlink-cold");
    const std::string real_parent = p::join(tp.root, "real-parent");
    const std::string link_parent = p::join(tp.root, "link-parent");
    JAGE_CHECK(p::create_directories(real_parent));
    JAGE_CHECK(::symlink(real_parent.c_str(), link_parent.c_str()) == 0);
    const std::string link_dir = p::join(link_parent, "cache/derived");
    const std::string real_dir = p::join(real_parent, "cache/derived");
    JAGE_CHECK(!p::exists(link_dir) && !p::exists(real_dir));

    const jage::core::Sha256 k = jage::core::sha256("cold-symlink-entry");
    const std::vector<std::uint8_t> blob(400u, 0x5Au);
    a::DerivationCache scope_cache(link_dir, std::string_view{}, 0u);
    a::DerivationCache::PinScope scope(scope_cache, true);
    a::DerivationCache::UseSession session(scope_cache, "symlink", false);
    {
        a::DerivationCache writer(real_dir, std::string_view{}, 0u);
        JAGE_CHECK(writer.write(k, blob));
    }
    session.started();
    const a::DerivationCache::UseSession::Use use = session.finish();
    JAGE_CHECK(use.entries == 1u && use.bytes == 400u);
    {
        a::DerivationCache evictor(real_dir, std::string_view{}, 1u);
        JAGE_CHECK(evictor.evict() == 0u && evictor.has(k));
    }
#endif
}

JAGE_TEST(cache, hold_files_of_ended_processes_are_reclaimed_at_open) {
    TempProject tp("holds");
    const std::string dir = p::join(tp.root, "derived");
    JAGE_CHECK(p::create_directories(dir));
    const std::string dead = p::join(dir, ".hold-999999999-0.lock");
    JAGE_CHECK(p::write_text(dead, "*\n"));
    const std::string live = p::join(dir, ".hold-live-0.lock");
    p::FileLock live_lock;
    JAGE_CHECK(live_lock.acquire(live) && live_lock.write_note("*\n"));
    {
        a::DerivationCache cache(dir);
        JAGE_CHECK(!p::exists(dead));
        JAGE_CHECK(p::exists(live));
        JAGE_CHECK(cache.reclaim_holds_of_ended_processes() == 0u);
    }
    live_lock.release();
    {
        a::DerivationCache cache(dir);
        JAGE_CHECK(!p::exists(live));
        a::DerivationCache::PinScope hold(cache, true);
        std::vector<p::FileInfo> top;
        std::string own;
        JAGE_CHECK(p::list_directory(dir, top));
        for (const p::FileInfo& e : top) if (e.name.starts_with(".hold-" + std::to_string(p::current_process_id()) + "-")) own = e.name;
        JAGE_CHECK(!own.empty());
        a::DerivationCache::remove_process_hold_files();
        JAGE_CHECK(!own.empty() && !p::exists(p::join(dir, own)));
    }
}

// Bug: a cache folder born while a runtime narrowed the process's mask stayed closed to its owner: every start derived everything again.
JAGE_TEST(cache, a_cache_folder_closed_to_its_owner_is_opened_again_at_the_next_start) {
#if defined(_WIN32)
    std::printf("skipped: Windows has no file mode mask\n");
#else
    TempProject tp("closed-cache");
    const std::string cache = p::join(tp.root, "cache"), dir = p::join(cache, "derived");
    const std::vector<std::uint8_t> blob(64u, 0x5Au);
    const jage::core::Sha256 kept = jage::core::sha256("kept"), next = jage::core::sha256("next");
    JAGE_CHECK(a::DerivationCache(dir).write(kept, blob));
    std::vector<std::string> lines;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    const auto start = [&] {
        lines.clear();
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) { static_cast<std::vector<std::string>*>(u)->emplace_back(d.message); }, &lines);
        std::vector<std::uint8_t> out;
        a::DerivationCache again(dir);
        const bool ok = again.read(kept, out) && out == blob && again.write(next, blob) && again.write(kept, blob);
        jage::core::set_diagnostic_sink(previous, user);
        for (const std::string& line : lines) std::printf("    %s\n", line.c_str());
        return ok;
    };
    const auto opened = [&](std::size_t i, const std::string& folder) { return i < lines.size() && lines[i].starts_with("the cache folder " + folder + " was closed") && p::file_mode(folder) == 0700u; };
    JAGE_CHECK(p::set_file_mode(dir, 0600) && start() && lines.size() == 1 && opened(0, dir));
    JAGE_CHECK(p::set_file_mode(dir, 0600) && p::set_file_mode(cache, 0600) && start() && lines.size() == 2 && opened(0, cache) && opened(1, dir));
    JAGE_CHECK(start() && lines.empty());
    // a cache its user made read-only stays read-only
    for (const std::uint32_t locked : {0555u, 0500u}) {
        JAGE_CHECK(p::set_file_mode(dir, locked));
        { const a::DerivationCache reads(dir); }
        JAGE_CHECK(p::file_mode(dir) == locked && p::set_file_mode(dir, 0700));
    }
    if (::geteuid() == 0) {
        std::printf("skipped: root enters a closed folder of entries as well\n");
        return;
    }
    const std::string shard = p::join(dir, next.hex().substr(0, 2));
    JAGE_CHECK(p::set_file_mode(shard, 0600) && a::DerivationCache(dir).write(next, blob) && p::file_mode(shard) == 0700u);
#endif
}

// Bug: Stop held the editor's frame for the removal of the play's hold file. A play hold makes and removes it on jobs, in any order of them.
JAGE_TEST(cache, a_play_hold_comes_and_goes_on_jobs) {
    TempProject tp("play-hold");
    const std::string dir = p::join(tp.root, "derived");
    const auto holds = [&] {
        std::vector<p::FileInfo> top;
        (void)p::list_directory(dir, top);
        return std::count_if(top.begin(), top.end(), [](const p::FileInfo& e) { return e.name.starts_with(".hold-" + std::to_string(p::current_process_id()) + "-"); });
    };
    JAGE_CHECK(p::create_directories(dir));
    a::DerivationCache cache(dir);
    {
        a::DerivationCache::PlayHold hold(cache);
        cache.finish_holds();
        JAGE_CHECK(holds() == 1);
    }
    cache.finish_holds();
    JAGE_CHECK(holds() == 0);
    for (int i = 0; i < 20; ++i) const a::DerivationCache::PlayHold hold(cache);
    cache.finish_holds();
    JAGE_CHECK(holds() == 0);
}

// A build lists nothing: a refusing database leaves a source the manifest does not name out, whatever the local index knew of it (manual 10, "Listing").
JAGE_TEST(database, a_refusing_database_lists_no_source_and_names_the_unlisted) {
    TempProject tp("refuse");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("docs/listed.json", "{\"a\": 1}") && tp.write("docs/old.json", "{\"o\": 2}"));
    std::string listed_id;
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save() && db.find_path("docs/listed.json") != nullptr && db.find_path("docs/old.json") != nullptr);
        listed_id = db.find_path("docs/listed.json")->id.str();
    }
    // the commit's manifest names listed.json alone; the warm index still knows old.json, and two new files come
    JAGE_CHECK(p::write_text(manifest, R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": ")" + listed_id + R"(", "path": "docs/listed.json", "licence": "proprietary"}]})"));
    JAGE_CHECK(tp.write("docs/b.json", "{\"b\": 3}") && tp.write("docs/a.json", "{\"c\": 4}"));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        JAGE_CHECK((db.unlisted_sources() == std::vector<std::string>{"docs/a.json", "docs/b.json", "docs/old.json"}));
        db.set_listing(a::Listing::Refuse);
        db.scan();
        JAGE_CHECK(db.save());
        JAGE_CHECK(db.records().size() == 1 && db.records()[0].path == "docs/listed.json" && db.find_path("docs/old.json") == nullptr);
        JAGE_CHECK(db.manifest().entries().size() == 1 && db.issues().empty());
    }
    a::Manifest back;
    JAGE_CHECK(back.load(manifest) && back.entries().size() == 1 && back.entries()[0].path == "docs/listed.json" && back.entries()[0].id.str() == listed_id);
}

// A file moved outside the working copy that imported it: the refusal names the new path and the entry it left; the authoring scan of that copy keeps the id.
JAGE_TEST(database, a_refusing_database_names_a_moved_source_and_the_entry_it_left) {
    TempProject tp("moved");
    JAGE_CHECK(tp.write("docs/before.json", "{\"m\": 1}"));
    a::AssetId id;
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save() && db.find_path("docs/before.json") != nullptr);
        id = db.find_path("docs/before.json")->id;
    }
    JAGE_CHECK(p::rename(p::join(tp.root, "assets/docs/before.json"), p::join(tp.root, "assets/docs/after.json")));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        JAGE_CHECK((db.unlisted_sources() == std::vector<std::string>{"docs/after.json"}) && (db.entries_without_source() == std::vector<std::string>{"docs/before.json"}));
        const std::string text = a::unlisted_refusal(db);
        JAGE_CHECK(text == "1 source below assets/ has no entry in assets.manifest.json: docs/after.json. A build assigns no asset ids: list them with \"" + a::listing_command(db.root()) +
                               "\" (in the editor: Rescan in the Assets panel, command asset.scan), then commit assets.manifest.json. A file that is no asset belongs in assets/.ignore. 1 entry names a source that is not there: docs/before.json. "
                               "A file moved outside the working copy that imported it keeps its id when the entry's path is edited to the new path before the scan.");
        JAGE_CHECK(a::is_unlisted_refusal(text) && !a::is_unlisted_refusal("asset docs/before.json: source missing"));
    }
    // the root pastes into cmd, PowerShell and a POSIX shell: bare, in double quotes for a space, single quotes only where double quotes would expand
    JAGE_CHECK(a::listing_command("C:/Users/J\xc3\xb6rg/RUNNER~1/game") == "jage assets scan --project C:/Users/J\xc3\xb6rg/RUNNER~1/game");
    JAGE_CHECK(a::listing_command("C:\\Users\\John Smith\\game") == "jage assets scan --project \"C:/Users/John Smith/game\"");
    JAGE_CHECK(a::listing_command("/tmp/pay $5/game") == "jage assets scan --project '/tmp/pay $5/game'");
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save() && db.find_path("docs/after.json") != nullptr && db.find_path("docs/after.json")->id == id && db.manifest().entries().size() == 1);
        JAGE_CHECK(a::unlisted_refusal(db).empty());
    }
}

// A save leaves no index that holds a record the database no longer holds: a database that only polled and lost its last source writes none
JAGE_TEST(database, a_save_after_the_last_source_went_leaves_no_stale_index) {
    TempProject tp("stale-index");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    const std::string index = p::join(tp.root, "cache/index.json");
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        (void)db.poll();
        JAGE_CHECK(db.records().size() == 1 && db.save() && p::exists(index));
        JAGE_CHECK(p::remove_file(p::join(tp.root, "assets/docs/a.json")));
        (void)db.poll();
        JAGE_CHECK(db.records().empty());
        JAGE_CHECK(db.save());
    }
    a::Database fresh(tp.root);
    JAGE_CHECK(fresh.open());
    fresh.ensure_indexed();
    if (!fresh.records().empty()) std::printf("    the index still holds %s\n", fresh.records()[0].path.c_str());
    JAGE_CHECK(fresh.records().empty());
}

// A save of a database that never indexed and holds no record leaves an index another database wrote as it is, byte for byte
JAGE_TEST(database, a_save_keeps_an_index_another_database_wrote) {
    TempProject tp("other-index");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    const std::string manifest = p::join(tp.root, "assets.manifest.json"), index = p::join(tp.root, "cache/index.json");
    JAGE_CHECK(p::write_text(manifest, R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000f1", "path": "docs/a.json", "licence": "proprietary"}]})"));
    a::Database first(tp.root);
    JAGE_CHECK(first.open());
    {
        a::Database second(tp.root);
        JAGE_CHECK(second.open());
        second.scan();
        JAGE_CHECK(second.save());
    }
    std::string written, after;
    JAGE_CHECK(p::read_text(index, written) && written.find("docs/a.json") != std::string::npos);
    JAGE_CHECK(first.records().empty() && first.save());
    JAGE_CHECK(p::read_text(index, after) && after == written);
}

// A source the scan cannot read is named by the scan, which exits 1: the build's remedy does not leave the user without a word
JAGE_TEST(database, the_scan_names_a_source_it_cannot_read) {
#if defined(_WIN32)
    std::printf("    skipped: a file mode the owner cannot read does not exist on Windows (a file held open exclusively is the case there)\n");
#else
    TempProject tp("unreadable");
    JAGE_CHECK(tp.write("docs/listed.json", "{\"a\": 1}") && tp.write("docs/locked.json", "{\"l\": 2}"));
    const std::string locked = p::join(tp.root, "assets/docs/locked.json");
    JAGE_CHECK(::chmod(locked.c_str(), 0) == 0);
    std::vector<std::uint8_t> probe;
    if (p::read_file(locked, probe)) {
        std::printf("    skipped: this user reads a file of mode 000\n");
    } else {
        const std::string_view scan[] = {"scan", "--project", tp.root};
        JAGE_CHECK(a::assets_command(scan) == 1);
        a::Manifest m;
        JAGE_CHECK(m.load(p::join(tp.root, "assets.manifest.json")) && m.find_path("docs/listed.json") != nullptr && m.find_path("docs/locked.json") == nullptr);
    }
    JAGE_CHECK(::chmod(locked.c_str(), 0644) == 0);
#endif
}

// jage assets status reads: it names a source the manifest does not list and returns 1, and writes neither the manifest nor the index.
JAGE_TEST(database, status_reads_and_names_unlisted_sources) {
    TempProject tp("status");
    const std::string manifest = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(tp.write("docs/listed.json", "{\"a\": 1}") && tp.write("docs/new.json", "{\"n\": 2}"));
    const std::string one = R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000e1", "path": "docs/listed.json", "licence": "proprietary"}]})";
    JAGE_CHECK(p::write_text(manifest, one));
    const std::string_view status[] = {"status", "--project", tp.root};
    JAGE_CHECK(a::assets_command(status) == 1);
    std::string after;
    JAGE_CHECK(p::read_text(manifest, after) && after == one && !p::exists(p::join(tp.root, "cache/index.json")));
    JAGE_CHECK(p::write_text(manifest, R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000e1", "path": "docs/listed.json", "licence": "proprietary"}, {"id": "00000000000000e2", "path": "docs/new.json", "licence": "proprietary"}]})"));
    JAGE_CHECK(a::assets_command(status) == 0);
}

JAGE_TEST(database, open_does_not_create_cache_and_assets_command_refuses_non_project) {
    const jage::test::TempDir dir_tmp_1("assets-nonproj", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(dir));
    // jage assets refuses a folder without project.json and writes neither cache/ nor assets.manifest.json
    const std::string_view scan[] = {"scan", "--project", dir};
    const std::string_view status[] = {"status", "--project", dir};
    const std::string_view prune[] = {"prune", "--project", dir};
    JAGE_CHECK(a::assets_command(scan) == 1 && a::assets_command(status) == 1 && a::assets_command(prune) == 1);
    JAGE_CHECK(!p::exists(p::join(dir, "cache")) && !p::exists(p::join(dir, "assets")) && !p::exists(p::join(dir, "assets.manifest.json")));
    // opening a Database without writing creates neither cache/ nor cache/derived/
    JAGE_CHECK(p::create_directories(p::join(dir, "assets")));
    JAGE_CHECK(p::write_text(p::join(dir, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"test\"}\n"));
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.ensure_indexed();
    }
    JAGE_CHECK(!p::exists(p::join(dir, "cache")) && !p::exists(p::join(dir, "cache/derived")));
    (void)p::remove_directory(dir);
}

// Bug: a database without a project folder (an unopened scene::Project) refused to open once the manifest went through manifest_file.
JAGE_TEST(database, a_database_without_a_project_folder_opens_with_an_empty_manifest) {
    a::Database db(std::shared_ptr<const p::ResolvedRoot>{});
    JAGE_CHECK(db.open());
    JAGE_CHECK(db.manifest().entries().empty());
}

// The stores a published state shares: a change clones one block, and the copies taken before keep what they had.
JAGE_TEST(database, a_copy_of_a_shared_store_keeps_its_state) {
    a::SharedList<int, 4> list;
    a::SharedIndex index;
    for (int i = 0; i < 11; ++i) { list.push_back(i); index.add(static_cast<std::uint64_t>(i % 3), static_cast<std::size_t>(i)); }
    const a::SharedList<int, 4> was = list;
    const a::SharedIndex named = index;
    JAGE_CHECK(list.shares(was));
    list.edit(5) = 50;
    list.pop_back();
    index.remove(2, 2);
    JAGE_CHECK(!list.shares(was) && was.size() == 11 && was[5] == 5 && was.back() == 10 && list.size() == 10 && list[5] == 50 && list.back() == 9);
    const auto any = [](std::size_t) { return true; };
    JAGE_CHECK(named.find(2, any) == 2 && index.find(2, any) == 5 && index.find(7, any) == a::SharedIndex::npos);
    std::size_t seen = 0;
    index.each(0, [&](std::size_t at) { seen += at; });
    JAGE_CHECK(seen == 0 + 3 + 6 + 9);
    for (int i = 0; i < 10; ++i) list.pop_back();
    JAGE_CHECK(list.empty() && std::ranges::equal(was, std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}));
}

// Bug: taking the last element off a copy also took its bytes from the list that still held it.
JAGE_TEST(database, an_element_a_copy_drops_stays_counted_in_the_list_that_keeps_it) {
    const std::uint64_t before = a::asset_index_bytes().load();
    a::ManifestEntries list;
    for (int i = 0; i < 3; ++i) {
        a::ManifestEntry entry;
        entry.path = "a_name_longer_than_a_string_keeps_inside_" + std::to_string(i) + ".json";
        list.push_back(std::move(entry));
    }
    const std::uint64_t counted = a::asset_index_bytes().load();
    JAGE_CHECK(counted > before + 16 * sizeof(a::ManifestEntry) + 3 * 40);  // the room of a block and the three long paths
    {
        a::ManifestEntries copy = list;
        JAGE_CHECK(a::asset_index_bytes().load() == counted);
        copy.pop_back();
        JAGE_CHECK(copy.size() == 2 && list.size() == 3 && a::asset_index_bytes().load() > counted);
    }
    JAGE_CHECK(a::asset_index_bytes().load() == counted);
}

// An element whose copy lets the list's other holder go, as a job that ends beside a change does.
struct LetsGo {
    explicit LetsGo(int v) : value(v) {}
    LetsGo(const LetsGo& o) : value(o.value) { if (copies-- == 0) other->clear(); }
    LetsGo& operator=(const LetsGo&) = default;
    ~LetsGo() { value = -1; }
    volatile int value;
    static inline int copies = -1;
    static inline a::SharedList<LetsGo, 4>* other = nullptr;
};

// Bug: a record put in the place of one that went was read from a block the change had just freed.
JAGE_TEST(database, an_element_takes_anothers_place_while_the_last_other_holder_lets_go) {
    for (int at = 0; at < 6; ++at) {
        a::SharedList<LetsGo, 4> list;
        for (int i = 1; i <= 4; ++i) list.push_back(LetsGo(i));
        a::SharedList<LetsGo, 4> other = list;
        LetsGo::other = &other;
        LetsGo::copies = at;
        list.set(0, list[3]);
        LetsGo::copies = -1;
        JAGE_CHECK(list.size() == 4 && list[0].value == 4 && list[1].value == 2 && list[3].value == 4);
    }
}

// Bug: a retry read the changed source but keyed and named its import by the hash of an earlier read (manual 10, "Watched folder").
JAGE_TEST(database, a_retry_of_a_changed_source_imports_under_the_hash_of_the_bytes_it_read) {
    TempProject tp("retry-hash");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto before = db.find_path("docs/a.json");
    JAGE_CHECK(before != nullptr && before->imported);
    if (before == nullptr) return;
    const std::string changed = "{\"a\": 2, \"b\": 3}";
    JAGE_CHECK(tp.write("docs/a.json", changed));
    db.retry(before->id);
    const auto after = db.find_path("docs/a.json");
    JAGE_CHECK(after != nullptr && after->content_hash == jage::core::sha256(changed) && after->intermediate_dir != before->intermediate_dir);
}

// An importer whose source names the one file it reads, and a held worker: what a pass leaves to jobs has not begun when it returns.
struct ReadsOne {
    ReadsOne() {
        static std::once_flag once;
        std::call_once(once, [] {
            a::Importer imp;
            imp.name = "test_reads_one";
            imp.extensions = {".jage_reads"};
            imp.version = 1;
            imp.kind = a::Kind::Other;
            imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
                { const std::lock_guard lock(ran_mutex()); ++ran()[std::string(in.relative)]; }
                (void)p::write_file(p::join(in.intermediate_dir, "t.bin"), in.bytes);
                out.kind = a::Kind::Other;
                out.files = {"t.bin"};
                if (!in.bytes.empty() && in.bytes.front() != '-') out.dependencies = {std::string(in.bytes.begin(), in.bytes.end())};
            };
            a::register_importer(std::move(imp));
        });
        jage::jobs::start(2);
    }
    ~ReadsOne() { release(); jage::jobs::stop(); }
    static std::mutex& ran_mutex() { static std::mutex m; return m; }
    static std::map<std::string, int>& ran() { static std::map<std::string, int> r; return r; }  // under the mutex: a source and how often it was imported
    void hold() {
        std::atomic<bool> began{false};
        go.store(false);
        jage::jobs::run(jage::jobs::JobDesc{"holds", "test", [this, &began] { began.store(true); while (!go.load()) p::sleep_ns(1'000'000); }, &held});
        while (!began.load()) p::sleep_ns(1'000'000);
    }
    void release() { go.store(true); jage::jobs::wait(held); }
    std::atomic<bool> go{true};
    jage::jobs::Counter held;
};

// Every way to a record leads to the one the database holds: its list, its indexes and what it published.
bool in_step(a::Database& db) {
    const auto by_id = db.manifest_snapshot();
    for (const a::AssetRecord& r : db.records()) {
        const auto one = db.find(r.id), other = db.find_path(r.path);
        const a::ManifestEntry* e = by_id->find(r.id);
        if (one == nullptr || one != other || one->path != r.path || one->content_hash != r.content_hash || one->imported != r.imported || one->in_flight != r.in_flight || one->error != r.error) return false;
        if (e == nullptr || e->path != r.path || by_id->find_path(r.path) != e) return false;
    }
    return true;
}
// A frame's part of the watcher, turn after turn, until nothing is open or in flight.
std::size_t take_turns(a::Database& db, a::Database::Walk walk, std::int64_t budget_ns) {
    std::size_t turns = 1;
    (void)db.poll(std::move(walk), false, budget_ns);
    for (const jage::test::HangDeadline wait(60); wait.open() && (db.pass_open() || db.in_flight() > 0); ++turns) {
        JAGE_CHECK(in_step(db));
        (void)db.poll_on(budget_ns);
        if (!db.pass_open()) p::sleep_ns(100'000);
    }
    return turns;
}

// Bug: each pass of the watcher searched the whole manifest for every new source, so a share cost what the project holds.
JAGE_TEST(database, a_pass_searches_the_manifest_for_its_share_not_for_the_project) {
    const auto compared = [](std::size_t project, std::size_t share) {
        TempProject tp("pass-searches");
        a::Manifest listed;
        JAGE_CHECK(listed.load(p::join(tp.root, "assets.manifest.json")));
        const std::int64_t back = stamp_back();
        for (std::size_t i = 0; i < project; ++i) {
            const std::string rel = "docs/a" + std::to_string(i) + ".json";
            JAGE_CHECK(tp.write(rel, std::to_string(i)) && force_stamp(tp.file(rel), back) == back);
        }
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        for (std::size_t i = 0; i < share; ++i) JAGE_CHECK(tp.write("new/b" + std::to_string(i) + ".json", "{\"b\": " + std::to_string(i) + "}"));
        a::Database::Walk walk = db.walker()();
        const std::uint64_t before = a::Manifest::entries_compared();
        JAGE_CHECK(db.poll(std::move(walk), false) > 0);
        const std::uint64_t cost = a::Manifest::entries_compared() - before;
        JAGE_CHECK(db.records().size() == project + share && in_step(db));
        std::printf("    %zu new sources in a project of %zu: %llu entries compared\n", share, project, static_cast<unsigned long long>(cost));
        return cost;
    };
    const std::uint64_t small = compared(30, 8), large = compared(600, 8), twice = compared(600, 16);
    JAGE_CHECK(large <= small + small / 4 && twice > large && twice <= large * 2 + large / 4);
}

// The reading waits while queued imports hold one share's bytes, and goes on where it stopped when they have ended.
JAGE_TEST(database, a_walk_reads_no_further_than_one_share_beside_the_imports_that_wait) {
    TempProject tp("share-held");
    constexpr int kSources = 9;
    const std::int64_t back = stamp_back();
    const auto source = [](int i) { return "data/s" + std::to_string(i) + ".jage_reads"; };
    for (int i = 0; i < kSources; ++i) JAGE_CHECK(tp.write(source(i), "-" + std::string(39, static_cast<char>('a' + i))) && force_stamp(tp.file(source(i)), back) == back);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    ReadsOne jobs;
    jobs.hold();
    jage::jobs::Counter second;
    std::atomic<bool> go{false}, began{false};
    jage::jobs::run(jage::jobs::JobDesc{"holds", "test", [&] { began.store(true); while (!go.load()) p::sleep_ns(1'000'000); }, &second});
    const jage::test::HangDeadline wait(60);
    const a::Database::WalkShare share{.stop = nullptr, .bytes = 100, .sources = 64};
    const auto pass = [&] { (void)db.poll(db.walker(a::ScanMode::Stamps, share)(), false); };
    pass();
    JAGE_CHECK(db.reads_on(share));
    for (int i = 0; i < 3; ++i) pass();
    std::printf("    four walks beside held imports: %llu bytes held, %zu sources left\n", static_cast<unsigned long long>(db.queued_bytes()), db.sources_left());
    JAGE_CHECK(db.queued_bytes() <= share.bytes && db.records().size() == 2 && db.sources_left() == kSources - 2);
    JAGE_CHECK(!db.imports_full(share) && !db.reads_on(share));  // the next one does not fit: a walk would list the folder for nothing
    go.store(true);
    jage::jobs::wait(second);
    jobs.release();
    std::uint64_t most = 0;
    while (wait.open() && (db.sources_left() > 0 || db.in_flight() > 0)) { pass(); most = std::max(most, db.queued_bytes()); }
    JAGE_CHECK(db.sources_left() == 0 && most <= share.bytes && db.queued_bytes() == 0);
    for (int i = 0; i < kSources; ++i) JAGE_CHECK(db.find_path(source(i)) != nullptr && db.find_path(source(i))->imported && ReadsOne::ran()[source(i)] == 1);
}

// A turn without time takes one source whole; between the turns the database is one a reader can use, and the last turn leaves what one pass leaves.
JAGE_TEST(database, a_pass_in_turns_takes_what_a_pass_at_once_takes) {
    TempProject tp("pass-turns");
    const std::int64_t back = stamp_back();
    const auto put = [&](const std::string& rel, std::string_view text) { JAGE_CHECK(tp.write(rel, text) && force_stamp(tp.file(rel), back) == back); };
    for (int i = 0; i < 12; ++i) put("docs/a" + std::to_string(i) + ".json", std::to_string(i));
    put("data/shared.jage_heap", "one");
    for (int i = 0; i < 4; ++i) put("data/r" + std::to_string(i) + ".jage_reads", "data/shared.jage_heap");
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    ReadsOne jobs;
    ReadsOne::ran().clear();
    std::size_t turns = take_turns(db, db.walker()(), 0);
    JAGE_CHECK(turns > 17 && db.records().size() == 17 && in_step(db));
    const a::AssetId moved = db.find_path("docs/a3.json")->id;
    // a change three assets read, a source that moved, one that went and a new one
    ReadsOne::ran().clear();
    put("data/shared.jage_heap", "three");
    JAGE_CHECK(p::create_directories(tp.file("other")) && p::rename(tp.file("docs/a3.json"), tp.file("other/a3.json")) && p::remove_file(tp.file("docs/a5.json")));
    put("docs/b.json", "{\"b\": 1}");
    (void)db.take_events();
    turns = take_turns(db, db.walker()(), 0);
    std::size_t removed = 0, added = 0;
    for (const a::ChangeEvent& e : db.take_events()) { removed += e.type == a::ChangeEvent::Removed; added += e.type == a::ChangeEvent::Added; }
    JAGE_CHECK(turns > 4 && removed == 2 && added == 2 && db.records().size() == 17 && in_step(db));
    JAGE_CHECK(db.find_path("other/a3.json") != nullptr && db.find_path("other/a3.json")->id == moved && db.find_path("docs/a3.json") == nullptr && db.find_path("docs/a5.json") == nullptr);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(ReadsOne::ran()["data/r" + std::to_string(i) + ".jage_reads"] == 1);
    JAGE_CHECK(db.poll(db.walker()(), false, 0) == 0 && !db.pass_open());
    JAGE_CHECK(db.save());
    a::Database again(tp.root);
    JAGE_CHECK(again.open() && again.records().size() == 17 && in_step(again));
}

// Bug: a scan's walk that another pass had overtaken was made again by the caller, on the editor window's thread.
JAGE_TEST(database, a_scan_in_turns_takes_what_a_scan_takes_and_asks_for_another_walk_when_a_pass_came_between) {
    TempProject tp("scan-turns");
    for (int i = 0; i < 6; ++i) JAGE_CHECK(tp.write("docs/a" + std::to_string(i) + ".json", std::to_string(i)));
    const jage::jobs::ScopedStart pool;
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    a::Database::Walk late = db.walker(a::ScanMode::Unsure)();
    (void)db.poll(db.walker(a::ScanMode::Stamps, {.stop = nullptr, .sources = 1})(), false);
    const std::uint64_t read = db.sources_read();
    JAGE_CHECK(!db.begin_scan(std::move(late), a::ScanMode::Unsure, 0) && db.records().size() == 1 && db.sources_read() == read);
    const jage::test::HangDeadline wait(60);
    const auto ends = [&] { while (wait.open()) if (db.scan_ended(0)) return true; return false; };
    JAGE_CHECK(ends() && db.begin_scan(db.walker(a::ScanMode::Unsure)(), a::ScanMode::Unsure, 0) && db.pass_open() && db.records().size() < 6);
    JAGE_CHECK(!db.begin_scan(db.walker(a::ScanMode::Unsure)(), a::ScanMode::Unsure, 0));
    JAGE_CHECK(ends() && db.records().size() == 6 && db.in_flight() == 0 && in_step(db));
    for (const a::AssetRecord& r : db.records()) JAGE_CHECK(r.imported);
}

// The manifest as another program writes it: the next walk reads it anew.
bool written_by_another(const TempProject& tp, std::string_view licence) {
    a::Manifest other;
    if (!other.load(p::join(tp.root, "assets.manifest.json"))) return false;
    other.set_default_licence(licence);
    return other.save();
}
// A pass whose look at that file no longer stands, because this program's manifest has changed since.
void poll_overtaken(a::Database& db, a::AssetId id) {
    a::Database::Walk walk = db.walker()();
    JAGE_CHECK(db.set_entry_missing(id, false));
    (void)db.poll(std::move(walk), false, 0);
}

// Bug: when a save had merged that file before the next walk, the walk found nothing, the wait never ended and a scan never began.
JAGE_TEST(database, a_scan_begins_after_a_save_merged_the_manifest_a_pass_waited_for) {
    TempProject tp("manifest-merged");
    const std::int64_t back = stamp_back();
    for (int i = 0; i < 3; ++i) JAGE_CHECK(tp.write("docs/a" + std::to_string(i) + ".json", std::to_string(i)) && force_stamp(tp.file("docs/a" + std::to_string(i) + ".json"), back) == back);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save() && written_by_another(tp, "CC0-1.0"));
    poll_overtaken(db, db.find_path("docs/a0.json")->id);
    JAGE_CHECK(db.save() && db.begin_scan(db.walker(a::ScanMode::Unsure)(), a::ScanMode::Unsure, 0));
    const jage::test::HangDeadline wait(60);
    bool ended = false;
    while (wait.open() && !(ended = db.scan_ended(0))) {}
    JAGE_CHECK(ended && db.manifest_snapshot()->default_licence() == "CC0-1.0" && in_step(db));
}

// Bug: a scan was over while imports it had asked for still waited for the look at such a file.
JAGE_TEST(database, a_scan_ends_with_the_imports_that_waited_for_a_changed_manifest) {
    TempProject tp("scan-manifest");
    constexpr int kSources = 5;
    const auto source = [](int i) { return "docs/a" + std::to_string(i) + ".json"; };
    for (int i = 0; i < kSources; ++i) JAGE_CHECK(tp.write(source(i), std::to_string(i)));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    for (int i = 0; i < kSources; ++i) JAGE_CHECK(db.set_entry_settings(db.find_path(source(i))->id, jage::core::json::Value(jage::core::json::Object{{"note", jage::core::json::Value("again")}})));
    const auto ran = [&] { int n = 0; for (const a::AssetRecord& r : db.records()) n += r.imported && r.import_settings.find("again") != std::string::npos; return n; };
    JAGE_CHECK(db.begin_scan(db.walker(a::ScanMode::Unsure)(), a::ScanMode::Unsure, 0) && db.pass_open() && written_by_another(tp, "CC0-1.0"));
    const jage::test::HangDeadline wait(60);
    while (wait.open() && db.pass_open()) poll_overtaken(db, db.find_path(source(0))->id);
    std::printf("    %d of %d imports ran before the wait\n", ran(), kSources);
    JAGE_CHECK(ran() < kSources && !db.scan_ended(0));
    (void)db.poll(db.walker()(), false, 0);
    bool ended = false;
    while (wait.open() && !(ended = db.scan_ended(0))) {}
    JAGE_CHECK(ended && ran() == kSources && in_step(db));
}

// The files this thread asks for while it takes a walk's pass to its end.
std::uint64_t files_a_pass_asks_for(a::Database& db, a::Database::Walk walk) {
    std::uint64_t asked = 0;
    const auto counted = [&](const auto& turn) { const std::uint64_t before = p::detail::files_asked(); turn(); asked += p::detail::files_asked() - before; };
    counted([&] { (void)db.poll(std::move(walk), false, 0); });
    for (const jage::test::HangDeadline wait(60); wait.open() && (db.pass_open() || db.in_flight() > 0);) {
        counted([&] { (void)db.poll_on(0); });
        if (!db.pass_open()) p::sleep_ns(100'000);
    }
    return asked;
}

// Bug: a pass checked the path of every source it imported, folder for folder: on a drive that sleeps one question holds the window for seconds.
JAGE_TEST(database, a_pass_asks_for_no_file_on_the_thread_that_takes_it) {
    TempProject tp("pass-asks");
    const std::int64_t back = stamp_back();
    const auto put = [&](const std::string& rel, std::string_view text) { JAGE_CHECK(tp.write(rel, text) && force_stamp(tp.file(rel), back) == back); };
    const auto source = [](int i) { return "a/b/c/d" + std::to_string(i % 3) + "/s" + std::to_string(i) + ".jage_reads"; };
    for (int i = 0; i < 12; ++i) put(source(i), "-" + std::to_string(i));
    put("a/shared.jage_heap", "one");
    for (int i = 0; i < 3; ++i) put("a/b/r" + std::to_string(i) + ".jage_reads", "a/shared.jage_heap");
    put("a/b/none.jage_reads", "a/b/not_there.bin");
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    ReadsOne jobs;
    const std::uint64_t first = files_a_pass_asks_for(db, db.walker()());
    JAGE_CHECK(db.records().size() == 17 && in_step(db));
    for (const a::AssetRecord& r : db.records()) JAGE_CHECK(r.imported);

    for (int i = 0; i < 6; ++i) put(source(i), "-changed" + std::to_string(i));
    const std::uint64_t changed = files_a_pass_asks_for(db, db.walker()());

    const a::AssetId moved = db.find_path(source(7))->id;
    JAGE_CHECK(p::create_directories(tp.file("a/e")) && p::rename(tp.file(source(7)), tp.file("a/e/s7.jage_reads")) && p::remove_file(tp.file(source(8))));
    const std::uint64_t moves = files_a_pass_asks_for(db, db.walker()());
    JAGE_CHECK(db.records().size() == 16 && db.find_path("a/e/s7.jage_reads") != nullptr && db.find_path("a/e/s7.jage_reads")->id == moved);

    // the assets that read a changed file, one of them changed again before its import reads it; and one that reads what is not there
    put("a/shared.jage_heap", "three");
    put("a/b/none.jage_reads", "a/b/nor_is_this.bin");
    a::Database::Walk walk = db.walker()();
    put("a/b/r1.jage_reads", "-reads none");
    const std::uint64_t readers = files_a_pass_asks_for(db, std::move(walk));
    JAGE_CHECK(db.find_path("a/b/r1.jage_reads")->imported && db.find_path("a/b/r1.jage_reads")->dependencies.empty() && db.find_path("a/b/none.jage_reads")->imported);

    // another program lists a source under another id
    JAGE_CHECK(db.save());
    std::string manifest;
    const std::string id = db.find_path(source(9))->id.str(), other = a::AssetId::random().str(), file = p::join(tp.root, "assets.manifest.json");
    JAGE_CHECK(p::read_text(file, manifest) && manifest.find(id) != std::string::npos);
    manifest.replace(manifest.find(id), id.size(), other);
    // the ids are of one length: the stamp alone tells this write from the save before it
    JAGE_CHECK(p::write_text(file, manifest) && force_stamp(file, back) == back);
    const std::uint64_t listed = files_a_pass_asks_for(db, db.walker()());
    JAGE_CHECK(db.find_path(source(9))->id.str() == other && in_step(db));

    std::printf("    files a pass asked for on its thread: %llu new, %llu changed, %llu moved, %llu for readers, %llu listed anew\n", static_cast<unsigned long long>(first), static_cast<unsigned long long>(changed),
                static_cast<unsigned long long>(moves), static_cast<unsigned long long>(readers), static_cast<unsigned long long>(listed));
    JAGE_CHECK(first == 0 && changed == 0 && moves == 0 && readers == 0 && listed == 0);
}

// Bug: when the packages stopped reading while sources were left, a window made one walk after the other until project.json was repaired.
JAGE_TEST(database, no_walk_reads_on_while_the_packages_do_not_read) {
    TempProject tp("packages-refused");
    for (int i = 0; i < 4; ++i) JAGE_CHECK(tp.write("docs/a" + std::to_string(i) + ".json", std::to_string(i)));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    const a::Database::WalkShare share{.stop = nullptr, .sources = 1};
    const auto pass = [&] { (void)db.poll(db.walker(a::ScanMode::Stamps, share)(), false); };
    pass();
    JAGE_CHECK(db.sources_left() == 3 && db.reads_on(share));
    std::string project;
    const std::string file = p::join(tp.root, "project.json");
    JAGE_CHECK(p::read_text(file, project) && p::write_text(file, "not json"));
    for (int i = 0; i < 3; ++i) {
        pass();
        JAGE_CHECK(db.sources_left() == 3 && !db.reads_on(share));
    }
    JAGE_CHECK(p::write_text(file, project));
    const jage::test::HangDeadline wait(60);
    do pass(); while (wait.open() && db.reads_on(share));
    JAGE_CHECK(db.sources_left() == 0 && db.records().size() == 4);
}

// An import that ends between a walk and its pass read a file the walk found changed: the walk could not know, the pass does.
JAGE_TEST(database, an_import_applied_between_a_walk_and_its_pass_runs_again_for_a_file_the_walk_found_changed) {
    TempProject tp("applied-between");
    const std::int64_t back = stamp_back();
    const auto put = [&](const std::string& rel, std::string_view text) { JAGE_CHECK(tp.write(rel, text) && force_stamp(tp.file(rel), back) == back); };
    put("data/shared.jage_heap", "one");
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    ReadsOne jobs;
    db.scan();
    put("data/r.jage_reads", "data/shared.jage_heap");
    ReadsOne::ran().clear();
    jobs.hold();
    (void)db.poll(db.walker()(), false);
    JAGE_CHECK(db.find_path("data/r.jage_reads") != nullptr && db.find_path("data/r.jage_reads")->in_flight);
    const std::function<a::Database::Walk()> look = db.walker();
    jobs.release();
    const jage::test::HangDeadline wait(60);
    while (wait.open() && db.in_flight() > 0) (void)db.poll_on(a::Database::kNoEnd);
    JAGE_CHECK(db.find_path("data/r.jage_reads")->imported);
    ReadsOne::ran().clear();
    put("data/shared.jage_heap", "three");
    (void)db.poll(look(), false);
    while (wait.open() && db.in_flight() > 0) (void)db.poll_on(a::Database::kNoEnd);
    JAGE_CHECK(ReadsOne::ran()["data/r.jage_reads"] == 1 && db.find_path("data/r.jage_reads")->imported && in_step(db));
}

// Bug: a source that went while its import ran stayed listed, and a pass over named files alone is not followed by another look.
JAGE_TEST(database, a_source_that_goes_while_its_import_runs_goes_with_the_pass_that_misses_it) {
    TempProject tp("gone-in-flight");
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    ReadsOne jobs;
    db.scan();
    const std::string path = "data/a.jage_reads";
    const auto pass = [&] { (void)db.poll(db.walk_of({path}), false); return db.find_path(path); };
    const auto ended = [&] { for (const jage::test::HangDeadline wait(60); wait.open() && db.in_flight() > 0;) (void)db.poll_on(a::Database::kNoEnd); };
    for (const bool back : {false, true}) {
        jobs.hold();
        JAGE_CHECK(tp.write(path, "-one"));
        const auto first = pass();
        JAGE_CHECK(first != nullptr && first->in_flight && p::remove_file(tp.file(path)));
        if (first == nullptr) return;
        JAGE_CHECK(pass() == nullptr && db.find(first->id) == nullptr && in_step(db));
        const std::vector<a::ManifestEntry> taken = db.take_entries(std::span<const a::AssetId>(&first->id, 1));
        JAGE_CHECK(taken.size() == 1);
        if (back) {
            // the same bytes under the same id, beside the import of the source that went
            db.put_entries(taken);
            JAGE_CHECK(tp.write(path, "-one"));
            const auto again = pass();
            JAGE_CHECK(again != nullptr && again->in_flight && again->id == first->id);
        }
        jobs.release();
        ended();
        const auto now = db.find_path(path);
        JAGE_CHECK(back ? now != nullptr && now->imported && !now->in_flight && now->error.empty() : now == nullptr);
        JAGE_CHECK(in_step(db));
    }
}

// Bug: a source that moved while its import ran took its id along and waited for ever for the import of the old place.
JAGE_TEST(database, a_source_that_moves_while_its_import_runs_is_imported_where_it_is) {
    for (const bool told : {false, true}) {  // by another program, and by a step of the editor
        TempProject tp("moved-in-flight");
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        ReadsOne jobs;
        db.scan();
        JAGE_CHECK(tp.write("data/a.jage_reads", "-one"));
        jobs.hold();
        (void)db.poll(db.walker()(), false);
        const auto first = db.find_path("data/a.jage_reads");
        JAGE_CHECK(first != nullptr && first->in_flight && move_file(tp, "data/a.jage_reads", "data/b.jage_reads"));
        if (first == nullptr) return;
        const std::vector<a::SourceMove> moves{{"data/a.jage_reads", "data/b.jage_reads"}};
        if (told) db.sources_moved(moves, false); else (void)db.poll(db.walker()(), false);
        const auto moved = db.find_path("data/b.jage_reads");
        JAGE_CHECK(db.find_path("data/a.jage_reads") == nullptr && moved != nullptr && moved->id == first->id && moved->in_flight && in_step(db));
        jobs.release();
        for (const jage::test::HangDeadline wait(60); wait.open() && db.in_flight() > 0;) (void)db.poll_on(a::Database::kNoEnd);
        const auto now = db.find_path("data/b.jage_reads");
        JAGE_CHECK(now != nullptr && now->imported && !now->in_flight && now->error.empty() && in_step(db));
    }
}

// A model whose importer moved its root: placed copies of it are moved along.
void register_moved_root() {
    static std::once_flag once;
    std::call_once(once, [] {
        a::Importer imp;
        imp.name = "test_moved_root";
        imp.extensions = {".jage_moved_root"};
        imp.kind = a::Kind::Model;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            (void)p::write_file(p::join(in.intermediate_dir, "m"), in.bytes);
            out.kind = a::Kind::Model;
            out.files = {"m"};
            out.subassets = {"mesh:Hull"};
            jage::core::json::ParseError error;
            (void)jage::core::json::parse(R"({"rebased":{"roots":[{"node":"Hull","basis":[1,-0.7071067811865475,0,0,0.7071067811865476],"transform":{"position":[0,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]}}]}})", out.metadata, error);
        };
        a::register_importer(std::move(imp));
    });
}
std::string placed_copy(a::AssetId model, std::string_view name) {
    return R"({"name":")" + std::string(name) + R"(","components":{"Transform":{}},"children":[{"name":"Hull","components":{"Transform":{"rotation":[-0.7071067811865475,0,0,0.7071067811865476]},"MeshRenderer":{"mesh":")" +
           a::AssetId::sub(model, "mesh:Hull").str() + R"("}},"children":[]}]})";
}

// Bug: each model that moved its root read every scene and prefab on the pass's thread, one model after the other.
JAGE_TEST(database, placed_copies_of_all_models_are_moved_in_one_look_a_file_a_turn) {
    register_moved_root();
    TempProject tp("moved-roots");
    const jage::jobs::ScopedStart pool;
    JAGE_CHECK(tp.write("models/one.jage_moved_root", "one") && tp.write("models/two.jage_moved_root", "two"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    (void)db.take_events();
    const a::AssetId one = db.find_path("models/one.jage_moved_root")->id, two = db.find_path("models/two.jage_moved_root")->id;
    const std::string scene = p::join(tp.root, "scenes/main/scene.json"), prefab = p::join(tp.root, "prefabs/both.json"), other = p::join(tp.root, "prefabs/other.json");
    const auto file_of = [](const std::string& copies) { return R"({"name":"file","children":[)" + copies + "]}"; };
    const std::string both = file_of(placed_copy(one, "first") + "," + placed_copy(two, "second")), strange = file_of(placed_copy(a::AssetId{7}, "strange"));
    JAGE_CHECK(p::create_directories(p::join(tp.root, "scenes/main")) && p::create_directories(p::join(tp.root, "prefabs")));
    JAGE_CHECK(p::write_text(scene, both) && p::write_text(prefab, both) && p::write_text(other, strange));
    JAGE_CHECK(tp.write("models/one.jage_moved_root", "one again") && tp.write("models/two.jage_moved_root", "two again"));
    const auto text = [](const std::string& file) { std::string out; JAGE_CHECK(p::read_text(file, out)); return out; };
    (void)db.poll(db.walker()(), false, 0);
    const jage::test::HangDeadline wait(60);
    while (wait.open() && text(scene) == both) (void)db.poll_on(0);
    // the look read both files at once; one was written, and another program writes the second before its turn
    JAGE_CHECK(text(prefab) == both && db.in_flight() > 0);
    JAGE_CHECK(p::write_text(prefab, file_of(placed_copy(one, "first") + "," + placed_copy(two, "renamed"))));
    while (wait.open() && db.in_flight() > 0) (void)db.poll_on(0);
    const auto old_turns = [&](const std::string& file) { const std::string t = text(file); std::size_t n = 0; for (std::size_t at = t.find("0.7071067811865475"); at != std::string::npos; at = t.find("0.7071067811865475", at + 1)) ++n; return n; };
    std::size_t rebased = 0, rewrites = 0;
    for (const a::ChangeEvent& e : db.take_events()) if (e.type == a::ChangeEvent::Rebased) { ++rebased; rewrites += e.rewrites.size(); }
    std::printf("    %zu events, %zu files written, old turns left: scene %zu, prefab %zu\n", rebased, rewrites, old_turns(scene), old_turns(prefab));
    JAGE_CHECK(rebased == 4 && rewrites == 2 && old_turns(scene) == 0 && old_turns(prefab) == 0);
    JAGE_CHECK(text(prefab).find("renamed") != std::string::npos && text(other) == strange && in_step(db));
}

// A player's look-up imports without a watcher: it moves the placed copies itself, and its index does not ask for that again.
JAGE_TEST(database, a_lookup_that_imports_a_model_with_a_moved_root_moves_its_copies) {
    register_moved_root();
    TempProject tp("moved-root-lookup");
    a::AssetId id;
    {
        a::Database db(tp.root);
        JAGE_CHECK(tp.write("models/one.jage_moved_root", "one") && db.open());
        db.scan();
        id = db.find_path("models/one.jage_moved_root")->id;
        JAGE_CHECK(db.save());
    }
    const std::string prefab = p::join(tp.root, "prefabs/one.json"), placed = placed_copy(id, "first");
    JAGE_CHECK(p::create_directories(p::join(tp.root, "prefabs")) && p::write_text(prefab, placed) && p::remove_file(p::join(tp.root, "cache/index.json")));
    a::Database db(tp.root);
    a::AssetRecord record;
    std::string moved;
    JAGE_CHECK(db.open() && db.ensure_imported(id, record) && record.imported && !record.rebases_from);
    JAGE_CHECK(p::read_text(prefab, moved) && moved != placed && moved.find("0.7071067811865475") == std::string::npos && in_step(db));
}

// A source that changes before every walk took each share, and those behind it were never read.
JAGE_TEST(database, a_walk_reads_first_what_the_last_one_left) {
    TempProject tp("left-first");
    for (const char* name : {"docs/a.json", "docs/b.json", "docs/c.json"}) JAGE_CHECK(tp.write(name, "{}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    for (int i = 1; i <= 3; ++i) {
        JAGE_CHECK(tp.write("docs/a.json", std::string(static_cast<std::size_t>(i), ' ') + "{}"));
        (void)db.poll(db.walker(a::ScanMode::Stamps, {.stop = nullptr, .bytes = 1000, .sources = 1})(), false);
    }
    JAGE_CHECK(db.find_path("docs/b.json") != nullptr && db.find_path("docs/c.json") != nullptr);
}

// An import whose source could not be read runs again once it can be, though its stamp never moved.
JAGE_TEST(database, an_asset_whose_source_could_not_be_read_is_imported_when_it_can_be) {
#if defined(_WIN32)
    std::printf("    skipped: a file mode the owner cannot read does not exist on Windows (a file held open exclusively is the case there)\n");
#else
    TempProject tp("unreadable-import");
    const std::int64_t back = stamp_back();
    JAGE_CHECK(tp.write("data/a.jage_reads", "-one") && force_stamp(tp.file("data/a.jage_reads"), back) == back);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    ReadsOne jobs;
    db.scan();
    const std::string locked = tp.file("data/a.jage_reads");
    JAGE_CHECK(::chmod(locked.c_str(), 0) == 0);
    std::vector<std::uint8_t> probe;
    if (p::read_file(locked, probe)) {
        std::printf("    skipped: this user reads a file of mode 000\n");
        JAGE_CHECK(::chmod(locked.c_str(), 0644) == 0);
        return;
    }
    db.retry(db.find_path("data/a.jage_reads")->id);
    db.scan();
    JAGE_CHECK(!db.find_path("data/a.jage_reads")->imported && !db.find_path("data/a.jage_reads")->error.empty());
    JAGE_CHECK(::chmod(locked.c_str(), 0644) == 0 && force_stamp(locked, back) == back);
    db.scan();
    JAGE_CHECK(db.find_path("data/a.jage_reads")->imported && db.issues().empty());
#endif
}

// The pass over a changed file reads neither the sources that depend on it nor that file again for each of them.
JAGE_TEST(database, a_pass_leaves_the_reading_of_dependents_to_their_jobs) {
    constexpr std::size_t kDependents = 24;
    TempProject tp("dependents-beside");
    std::string shared(std::size_t{32} << 20u, 'a');
    // settled at the first scan: a pass reads a younger source once more
    const std::int64_t back = stamp_back();
    JAGE_CHECK(tp.write("data/shared.jage_heap", shared) && force_stamp(tp.file("data/shared.jage_heap"), back) == back);
    for (std::size_t i = 0; i < kDependents; ++i) {
        const std::string path = "data/d" + std::to_string(i) + ".jage_reads";
        JAGE_CHECK(tp.write(path, "data/shared.jage_heap") && force_stamp(tp.file(path), back) == back);
    }
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    ReadsOne jobs;
    db.scan();
    const auto one = db.find_path("data/d0.jage_reads");
    JAGE_CHECK(one != nullptr && one->imported && one->dependencies.size() == 1);
    ReadsOne::ran().clear();
    shared.assign(shared.size() + 1, 'b');
    JAGE_CHECK(tp.write("data/shared.jage_heap", shared));
    a::Database::Walk walk = db.walker()();
    const std::int64_t before_hash = p::thread_cpu_ns();
    const jage::core::Sha256 now = jage::core::sha256(shared);
    const std::int64_t once = p::thread_cpu_ns() - before_hash;
    jobs.hold();
    const std::uint64_t reads = db.sources_read();
    const std::int64_t before_pass = p::thread_cpu_ns();
    JAGE_CHECK(db.poll(std::move(walk), false) > 0);
    const std::int64_t pass = p::thread_cpu_ns() - before_pass;
    std::printf("    a pass with %zu dependents to import: %.2f ms of its thread, %llu sources read; hashing the changed file once: %.2f ms\n", kDependents, static_cast<double>(pass) / 1e6,
                static_cast<unsigned long long>(db.sources_read() - reads), static_cast<double>(once) / 1e6);
    JAGE_CHECK(db.sources_read() - reads == 1);
    JAGE_CHECK(jage::test::hang_guard("assets.database thread time of a pass with 24 dependents", static_cast<double>(pass) / static_cast<double>(once), 4, "hashes of the changed file"));
    jobs.release();
    db.scan();
    JAGE_CHECK(db.find_path("data/shared.jage_heap")->content_hash == now);
    for (std::size_t i = 0; i < kDependents; ++i) {
        const std::string path = "data/d" + std::to_string(i) + ".jage_reads";
        if (ReadsOne::ran()[path] != 1) std::printf("    %s ran %d times\n", path.c_str(), ReadsOne::ran()[path]);
        JAGE_CHECK(ReadsOne::ran()[path] == 1 && db.find_path(path)->imported);
    }
}

// A file an import reads that is no source of the project enters its key by the hash the walk took.
JAGE_TEST(database, a_pass_reads_no_file_of_an_import_that_is_no_source) {
    TempProject tp("reads-no-source");
    JAGE_CHECK(tp.write(".ignore", "*.part\n") && tp.write("data/shared.part", "first") && tp.write("data/a.jage_reads", "data/shared.part") && tp.write("data/b.jage_reads", "data/shared.part"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    ReadsOne jobs;
    db.scan();
    const auto one = db.find_path("data/a.jage_reads"), two = db.find_path("data/b.jage_reads");
    JAGE_CHECK(one != nullptr && one->imported && one->dependencies.size() == 1 && two != nullptr && two->imported && db.find_path("data/shared.part") == nullptr);
    if (one == nullptr || two == nullptr) return;
    // one source changes, and the settings of the other
    JAGE_CHECK(tp.write("data/a.jage_reads", "-none"));
    JAGE_CHECK(db.set_entry_settings(two->id, jage::core::json::Value(jage::core::json::Object{{"x", jage::core::json::Value(1.0)}})));
    a::Database::Walk walk = db.walker(a::ScanMode::Unsure)();
    jobs.hold();
    jage::core::reset();
    { JAGE_PROFILE_ZONE("test.reads", "test"); JAGE_CHECK(db.poll(std::move(walk), false) > 0); }
    std::size_t reads = 0;
    const auto shot = jage::core::capture();
    for (const auto& t : shot.zones) if (t.name == "test.reads") for (const auto& z : shot.zones) if (z.thread == t.thread && z.start >= t.start && z.end <= t.end && z.name == "file.read") ++reads;
    std::printf("    the pass that queues %zu imports reads %zu files\n", db.in_flight(), reads);
    JAGE_CHECK(db.in_flight() == 2 && reads == 0);
    // one that is another by the time the import reads it is found there, and the import runs again
    JAGE_CHECK(tp.write("data/shared.part", "second"));
    jobs.release();
    db.scan();
    const auto after = db.find_path("data/b.jage_reads");
    JAGE_CHECK(after->imported && after->error.empty() && after->intermediate_dir != two->intermediate_dir && db.find_path("data/a.jage_reads")->imported);
}

JAGE_TEST(database, a_source_that_changes_before_its_import_reads_it_is_imported_once_as_it_is) {
    TempProject tp("changed-before-read");
    JAGE_CHECK(tp.write("data/a.jage_reads", "-one"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    ReadsOne jobs;
    db.scan();
    const auto before = db.find_path("data/a.jage_reads");
    JAGE_CHECK(before != nullptr && before->imported);
    if (before == nullptr) return;
    const std::size_t runs = db.imports_run();
    jobs.hold();
    db.retry(before->id);
    JAGE_CHECK(tp.write("data/a.jage_reads", "-another"));
    jobs.release();
    db.scan();
    const auto after = db.find_path("data/a.jage_reads");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(after != nullptr && after->imported && after->content_hash == jage::core::sha256("-another") && db.imports_run() == runs + 1);
    JAGE_CHECK(p::read_file(p::join(after->intermediate_dir, "t.bin"), bytes) && std::string(bytes.begin(), bytes.end()) == "-another");
}

// A changed source under a restored old stamp and equal size is told by its change time.
JAGE_TEST(database, a_scan_finds_a_same_size_change_under_a_restored_stamp_by_its_change_time) {
    TempProject tp("verify-restored");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    const std::int64_t back = stamp_back();
    JAGE_CHECK(force_stamp(tp.file("docs/a.json"), back) == back);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.find_path("docs/a.json") != nullptr && db.find_path("docs/a.json")->stamp_settled);
    const std::size_t runs = db.imports_run();
    p::sleep_ns(50'000'000);
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 2}") && force_stamp(tp.file("docs/a.json"), back) == back);
    db.scan();
    JAGE_CHECK(db.imports_run() == runs + 1 && db.find_path("docs/a.json")->content_hash == jage::core::sha256("{\"a\": 2}"));
    // the stamp set once more on the same bytes
    const std::uint64_t reads = db.sources_read();
    p::sleep_ns(50'000'000);
    JAGE_CHECK(force_stamp(tp.file("docs/a.json"), back) == back);
    (void)db.poll();
    (void)db.poll();
    JAGE_CHECK(db.sources_read() == reads + 1 && db.imports_run() == runs + 1);
    p::sleep_ns(50'000'000);
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 3}") && force_stamp(tp.file("docs/a.json"), back) == back);
    (void)db.poll();
    db.scan();
    JAGE_CHECK(db.find_path("docs/a.json")->content_hash == jage::core::sha256("{\"a\": 3}") && db.save());
    // an index from before the change time
    jage::core::json::Value index;
    JAGE_CHECK(read_index(tp.root, index) && index_record(index, "docs/a.json") != nullptr && index_record(index, "docs/a.json")->find("changed") != nullptr);
    for (auto& [key, value] : index.as_object())
        if (key == "records") for (jage::core::json::Value& r : value.as_array()) std::erase_if(r.as_object(), [](const auto& f) { return f.first == "changed"; });
    JAGE_CHECK(p::write_text(p::join(tp.root, "cache/index.json"), jage::core::json::write(index)));
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 4}") && force_stamp(tp.file("docs/a.json"), back) == back);
    a::Database old(tp.root);
    JAGE_CHECK(old.open());
    old.scan();
    JAGE_CHECK(old.sources_read() == 0 && old.imports_run() == 0);
    old.scan(a::ScanMode::Verify);
    JAGE_CHECK(old.imports_run() == 1 && old.find_path("docs/a.json")->content_hash == jage::core::sha256("{\"a\": 4}"));
}

// The look beside the frame, one source a walk here: what it leaves is counted, comes with the next one, and the index waits for all of it.
JAGE_TEST(database, a_windows_walks_read_what_moved_within_their_budget_and_count_the_rest) {
    TempProject tp("walks-moved");
    const std::int64_t back = stamp_back();
    const char* const files[] = {"docs/a.json", "docs/b.json", "docs/c.json"};
    for (const char* f : files) JAGE_CHECK(tp.write(f, "{\"x\": 1}") && force_stamp(tp.file(f), back) == back);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    p::sleep_ns(50'000'000);
    for (const char* f : files) JAGE_CHECK(tp.write(f, f == files[1] ? "{\"x\": 2}" : "{\"x\": 1}") && force_stamp(tp.file(f), back) == back);
    p::FileInfo now;
    JAGE_CHECK(p::stat_with_change_time(tp.file("docs/a.json"), now));
    const auto kept = [&] {
        jage::core::json::Value index;
        const jage::core::json::Value* const r = read_index(tp.root, index) ? index_record(index, "docs/a.json") : nullptr;
        const jage::core::json::Value* const changed = r != nullptr ? r->find("changed") : nullptr;
        return changed != nullptr && changed->as_int() == now.changed_ns;
    };
    const std::uint64_t reads = db.sources_read();
    db.set_poll_verify_budget(1);
    for (std::uint64_t walk = 1; walk <= 3; ++walk) {
        JAGE_CHECK(!kept());
        (void)db.poll(db.walker()());
        JAGE_CHECK(db.sources_read() == reads + walk && db.unsure_pending().count == 3 - walk);
    }
    JAGE_CHECK(kept() && db.find_path("docs/b.json")->content_hash == jage::core::sha256("{\"x\": 2}"));
    (void)db.poll(db.walker()());
    JAGE_CHECK(db.sources_read() == reads + 3);
}

// A window's watcher looks once a second, on a job: over a folder nobody changed the pass takes nothing, and the next change is still seen.
JAGE_TEST(database, a_pass_over_an_unchanged_folder_ends_at_once) {
    TempProject tp("quiet-pass");
    const std::int64_t back = stamp_back();
    for (const char* name : {"docs/a.json", "docs/b.json"}) JAGE_CHECK(tp.write(name, "{\"a\": 1}") && force_stamp(tp.file(name), back) == back);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    struct Pass { std::size_t changes = 0; bool looked = false; };
    const auto pass = [&] {
        const jage::core::Nanoseconds since = jage::core::now();
        Pass out;
        out.changes = db.poll(db.walker()(), false);
        for (const auto capture = jage::core::capture(); const jage::core::Zone& z : capture.zones) out.looked = out.looked || (z.start >= since && z.subsystem == "assets" && z.name == "poll");
        return out;
    };
    // passes until one found nothing to do; then the next one looks at nothing
    const auto rests = [&] {
        for (int i = 0; i < 4; ++i) if (const Pass one = pass(); one.changes == 0 && !one.looked) return true;
        return false;
    };
    const auto seen = [&](bool made) { const Pass one = pass(); return made && one.looked; };
    JAGE_CHECK(rests());
    JAGE_CHECK(seen(tp.write("docs/a.json", "{\"a\": 22}") && force_stamp(tp.file("docs/a.json"), back + 1'000'000'000) != -1));
    JAGE_CHECK(db.find_path("docs/a.json")->content_hash == jage::core::sha256("{\"a\": 22}") && rests());
    JAGE_CHECK(seen(tp.write("docs/c.json", "{}") && force_stamp(tp.file("docs/c.json"), back) == back) && db.find_path("docs/c.json") != nullptr && rests());
    JAGE_CHECK(seen(p::remove_file(tp.file("docs/b.json"))) && db.find_path("docs/b.json") == nullptr && rests());
    JAGE_CHECK(seen(p::create_directories(tp.file("empty"))) && rests());
    // a stamp that cannot settle is the walk's to look at
    JAGE_CHECK(seen(force_stamp(tp.file("docs/c.json"), stamp_ahead()) != -1) && rests());
    JAGE_CHECK(seen(force_stamp(tp.file("docs/c.json"), back) == back) && rests());
    // another program rewrote the manifest
    a::Manifest other;
    JAGE_CHECK(db.save() && rests() && other.load(p::join(tp.root, "assets.manifest.json")));
    other.set_default_licence("CC0-1.0");
    JAGE_CHECK(seen(other.save()) && rests());
}

// Bug: an import the quitting program never finished stayed unimported under a settled stamp, and the build of a copied project failed on it.
JAGE_TEST(database, an_import_that_never_ended_runs_again_at_the_next_scan) {
    TempProject tp("import-never-ended");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    const std::int64_t back = stamp_back();
    JAGE_CHECK(force_stamp(tp.file("docs/a.json"), back) == back);
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.find_path("docs/a.json") != nullptr && db.find_path("docs/a.json")->imported && db.save());
    }
    // the index as a program leaves it that quit while the import ran: queued, not imported, no error
    const std::string index = p::join(tp.root, "cache/index.json");
    std::string text;
    JAGE_CHECK(p::read_text(index, text) && text.find("\"imported\": true") != std::string::npos && index_settled(tp.root, "docs/a.json"));
    text.replace(text.find("\"imported\": true"), 16, "\"imported\": false");
    JAGE_CHECK(p::write_text(index, text));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    JAGE_CHECK(db.find_path("docs/a.json") != nullptr && !db.find_path("docs/a.json")->imported);
    db.scan();
    JAGE_CHECK(db.find_path("docs/a.json")->imported && db.imports_run() == 1);
}

namespace {
// Its first import raises the flag, as a quit does while a pass queues imports.
std::shared_ptr<std::atomic<bool>> g_first_import_stops;
std::atomic<int> g_stop_imports{0};
void register_stop_importer() {
    static std::once_flag once;
    std::call_once(once, [] {
        a::Importer imp;
        imp.name = "test_pass_stop";
        imp.extensions = {".jage_pstop"};
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            ++g_stop_imports;
            if (g_first_import_stops != nullptr) g_first_import_stops->store(true, std::memory_order_release);
            (void)p::write_text(p::join(in.intermediate_dir, "ok.bin"), "OK");
            out.kind = a::Kind::Other;
            out.files = {"ok.bin"};
            out.dependencies = {"docs/shared.json"};
        };
        a::register_importer(std::move(imp));
    });
}
}  // namespace

// Bug: a pass that nobody waited for any more still read every source whose import had not ended, and a quit waited for it.
JAGE_TEST(database, a_pass_nobody_waits_for_queues_no_further_import) {
    register_stop_importer();
    JAGE_CHECK(!jage::jobs::started());  // an import runs where it is queued
    TempProject tp("pass-stops");
    constexpr int kSources = 12;
    const std::int64_t back = stamp_back();
    const auto source = [](int i) { return "docs/s" + std::to_string(i) + ".jage_pstop"; };
    const auto put = [&](const std::string& rel, std::string_view bytes) { JAGE_CHECK(tp.write(rel, bytes) && force_stamp(tp.file(rel), back) == back); };
    for (int i = 0; i < kSources; ++i) put(source(i), std::to_string(i));
    put("docs/shared.json", "{}");
    const auto stopped_pass = [&](const char* when) {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        const auto stop = std::make_shared<std::atomic<bool>>(false);
        a::Database::Walk walk = db.walker(a::ScanMode::Stamps, {.stop = stop})();
        g_first_import_stops = stop;
        g_stop_imports = 0;
        (void)db.poll(std::move(walk), false);
        g_first_import_stops.reset();
        std::printf("    %s: %d of %d imports ran, %d sources read\n", when, g_stop_imports.load(), kSources, static_cast<int>(db.sources_read()));
        JAGE_CHECK(g_stop_imports == 1 && db.sources_read() <= 2);  // the shared file's own import raises no flag
    };
    stopped_pass("without an index");
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    const std::string index = p::join(tp.root, "cache/index.json"), manifest = p::join(tp.root, "assets.manifest.json");
    std::string whole, listed;
    JAGE_CHECK(p::read_text(index, whole) && p::read_text(manifest, listed));
    const auto index_with = [&](std::string_view was, std::string_view is) {
        std::string text = whole;
        int changed = 0;
        for (std::size_t at = text.find(was); at != std::string::npos; at = text.find(was, at + is.size())) { text.replace(at, was.size(), is); ++changed; }
        JAGE_CHECK(changed == kSources + 1 && p::write_text(index, text));
    };
    index_with("\"importer_version\": ", "\"importer_version\": 9");
    stopped_pass("after an engine update");
    JAGE_CHECK(p::write_text(index, whole));
    for (int i = 0; i < kSources; ++i) edit_manifest_entry(manifest, source(i), [](jage::core::json::Value& e) { e.set("settings", jage::core::json::Value(jage::core::json::Object{{"note", jage::core::json::Value("other")}})); });
    stopped_pass("under other import settings");
    JAGE_CHECK(p::write_text(manifest, listed));
    put("docs/shared.json", "{\"a\": 1}");
    stopped_pass("after a change of the file they share");
    put("docs/shared.json", "{}");
    index_with("\"imported\": true", "\"imported\": false");
    stopped_pass("with an index of unfinished imports");
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.drop_queued_imports();
        (void)db.poll();
        JAGE_CHECK(db.sources_read() == 0);
    }
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    for (int i = 0; i < kSources; ++i) JAGE_CHECK(db.find_path(source(i)) != nullptr && db.find_path(source(i))->imported);
}

// Bug: a new source larger than a walk's share that could not be read took the share of every walk, so no source behind it was ever listed.
JAGE_TEST(database, walks_with_a_share_come_past_a_source_that_cannot_be_read) {
#if defined(_WIN32)
    std::printf("    skipped: a file mode the owner cannot read does not exist on Windows (a file held open exclusively is the case there)\n");
#else
    TempProject tp("share-unreadable");
    const std::string large(4096, ' ');
    const std::int64_t back = stamp_back();
    const auto put = [&](const char* name, const std::string& text) { JAGE_CHECK(tp.write(name, text) && force_stamp(tp.file(name), back) == back); };
    for (const char* name : {"docs/b.json", "docs/c.json", "docs/d.json", "docs/e.json", "docs/f.json"}) put(name, "{\"a\":1}");
    put("docs/a_locked.json", "{}" + large);
    put("docs/g_large.json", "[]" + large);
    const std::string locked = tp.file("docs/a_locked.json");
    JAGE_CHECK(::chmod(locked.c_str(), 0) == 0);
    std::vector<std::uint8_t> probe;
    if (p::read_file(locked, probe)) {
        std::printf("    skipped: this user reads a file of mode 000\n");
        JAGE_CHECK(::chmod(locked.c_str(), 0644) == 0);
        return;
    }
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    const auto pass = [&] {
        a::Database::Walk walk = db.walker(a::ScanMode::Stamps, {.stop = nullptr, .bytes = 100, .sources = 2})();
        const std::size_t left = walk.left.size();
        JAGE_CHECK(walk.sources.size() <= 2);
        (void)db.poll(std::move(walk));
        return left;
    };
    // two small ones a pass, from the first one left; a large one is the first of a pass of its own, the locked one too
    for (const std::size_t left : {4u, 3u, 2u, 1u, 0u}) JAGE_CHECK(pass() == left);
    for (const char* name : {"docs/b.json", "docs/c.json", "docs/d.json", "docs/e.json", "docs/f.json", "docs/g_large.json"}) JAGE_CHECK(db.find_path(name) != nullptr);
    JAGE_CHECK(db.find_path("docs/a_locked.json") == nullptr);
    JAGE_CHECK(::chmod(locked.c_str(), 0644) == 0);
    JAGE_CHECK(pass() == 0 && db.find_path("docs/a_locked.json") != nullptr);
#endif
}

// An index of an older binary vouches for no stamp: the first scan hashes every source once, imports the stale one, and saves marks.
JAGE_TEST(database, an_index_without_settled_marks_is_verified_once_and_a_stale_record_imports_again) {
    TempProject tp("verify-old-index");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}") && tp.write("docs/b.json", "{\"b\": 1}"));
    const std::int64_t back = stamp_back();
    JAGE_CHECK(force_stamp(tp.file("docs/a.json"), back) == back && force_stamp(tp.file("docs/b.json"), back) == back);
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 2}") && force_stamp(tp.file("docs/a.json"), back) == back && make_version_1(tp.root));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 1 && db.sources_hashed() == 2 && db.find_path("docs/a.json")->content_hash == jage::core::sha256("{\"a\": 2}"));
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(index_settled(tp.root, "docs/a.json") && index_settled(tp.root, "docs/b.json"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.sources_hashed() == 0 && db.imports_run() == 0);
}

// Bug: a cold scan read every source twice (the hash, then the import); a warm scan reads no settled source.
JAGE_TEST(database, a_warm_scan_reads_no_settled_source_and_a_cold_scan_reads_each_once) {
    TempProject tp("reads");
    const std::int64_t back = stamp_back();
    for (const char* f : {"docs/a.json", "docs/b.json", "docs/c.json"}) JAGE_CHECK(tp.write(f, "{\"x\": 1}") && force_stamp(tp.file(f), back) == back);
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 3 && db.sources_read() == 3);
        db.scan();
        JAGE_CHECK(db.sources_read() == 3);
        JAGE_CHECK(db.save());
    }
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.sources_read() == 0);
}

// The author's path: the editor's poll finds a same-size change under the recorded stamp of an index that vouches for none.
JAGE_TEST(database, a_poll_finds_a_same_size_change_under_the_recorded_stamp_once_the_record_can_settle) {
    TempProject tp("poll-unsure");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    const std::int64_t back = stamp_back();
    JAGE_CHECK(force_stamp(tp.file("docs/a.json"), back) == back);
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(make_version_1(tp.root) && tp.write("docs/a.json", "{\"a\": 2}") && force_stamp(tp.file("docs/a.json"), back) == back);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    JAGE_CHECK(db.poll() > 0);
    bool modified = false;
    for (const a::ChangeEvent& e : db.take_events()) modified |= e.type == a::ChangeEvent::Modified && e.path == "docs/a.json";
    JAGE_CHECK(modified && db.imports_run() == 1 && db.find_path("docs/a.json")->content_hash == jage::core::sha256("{\"a\": 2}"));
}

// A source stamped in the future cannot settle: read once by the database, never again by the poll, and no probe is written.
JAGE_TEST(database, a_poll_reads_no_unsure_source_it_has_read_and_that_cannot_settle_and_writes_no_probe) {
    TempProject tp("poll-future");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    const std::int64_t ahead = stamp_ahead();
    JAGE_CHECK(force_stamp(tp.file("docs/a.json"), ahead) == ahead);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const std::uint64_t hashed = db.sources_hashed();
    JAGE_CHECK(hashed == 1 && !db.find_path("docs/a.json")->stamp_settled);
    (void)db.poll();
    (void)db.poll();
    JAGE_CHECK(db.sources_hashed() == hashed && !p::exists(a::volume_clock_file(db.cache_dir())));
}

// A pass that only settles a record publishes it, with no event.
JAGE_TEST(database, a_pass_that_only_settles_publishes_the_record) {
    TempProject tp("poll-settle");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    const std::int64_t back = stamp_back();
    JAGE_CHECK(force_stamp(tp.file("docs/a.json"), back) == back);
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(make_version_1(tp.root));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    JAGE_CHECK(db.find_path("docs/a.json") != nullptr && !db.find_path("docs/a.json")->stamp_settled);
    JAGE_CHECK(db.poll() == 0 && db.find_path("docs/a.json")->stamp_settled);
}

// No probe, no settle: a record read without the volume's clock stays unsure, and one the loaded index settled is not read.
JAGE_TEST(database, a_probe_that_cannot_be_written_settles_nothing) {
    TempProject tp("probe-fails");
    const std::int64_t back = stamp_back();
    JAGE_CHECK(tp.write("docs/b.json", "{\"b\": 1}") && force_stamp(tp.file("docs/b.json"), back) == back);
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(p::create_directories(a::volume_clock_file(p::join(tp.root, "cache"))));
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}") && force_stamp(tp.file("docs/a.json"), back) == back);
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto rec = db.find_path("docs/a.json");
    JAGE_CHECK(rec != nullptr && rec->imported && !rec->stamp_settled && db.find_path("docs/b.json")->stamp_settled && db.sources_read() == 1);
}

// The editor verifies an old index within its byte budget, one source a pass here, and writes the index once when none is left.
JAGE_TEST(database, a_poll_verifies_an_old_index_within_its_byte_budget_and_saves_once_when_done) {
    TempProject tp("poll-budget");
    const std::int64_t back = stamp_back();
    for (const char* f : {"docs/a.json", "docs/b.json", "docs/c.json"}) JAGE_CHECK(tp.write(f, "{\"x\": 1}") && force_stamp(tp.file(f), back) == back);
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(make_version_1(tp.root));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.set_poll_verify_budget(1);
    JAGE_CHECK(db.unsure_pending().count == 3);
    for (std::uint64_t pass = 1; pass <= 3; ++pass) {
        JAGE_CHECK(!index_settled(tp.root, "docs/a.json"));
        (void)db.poll();
        JAGE_CHECK(db.sources_read() == pass && db.unsure_pending().count == 3 - pass);
    }
    JAGE_CHECK(index_settled(tp.root, "docs/a.json") && index_settled(tp.root, "docs/b.json") && index_settled(tp.root, "docs/c.json"));
}

// A mounted build (records with "modified": 0) is never read for a verify, by a scan or by source_matches on immutable content.
JAGE_TEST(database, a_read_only_project_is_never_read_for_a_verify) {
    const jage::test::TempDir base("assets-ro-verify", false);
    const std::string root = p::normalize(base.child("built"));
    p::mount(root, built_project("{\"a\": 1}"));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto rec = db.find_path("docs/a.json");
        JAGE_CHECK(rec != nullptr && rec->imported && db.sources_read() == 0);
        bool read = true;
        if (rec != nullptr) JAGE_CHECK(a::source_matches(p::join(db.assets_dir(), "docs/a.json"), *rec, true, nullptr, nullptr, &read) == a::SourceMatch::Same && !read);
    }
    p::unmount(root);
}

namespace {
std::vector<std::uint8_t> text_bytes(std::string_view s) { return {s.begin(), s.end()}; }
// The built project of built_project whose packs say what a lookup misses; a part a test adds reaches readers at grew().
struct SealedTree final : p::MountedTree {
    std::shared_ptr<PackTree> inner = built_project("{\"a\": 1}");
    std::string note = "the encrypted pack story is locked: unlock it with its key before reading it";
    bool read(std::string_view r, std::vector<std::uint8_t>& out) const override { return inner->read(r, out); }
    bool stat(std::string_view r, p::FileInfo& out) const override { return inner->stat(r, out); }
    bool list(std::string_view r, std::vector<p::FileInfo>& out) const override { return inner->list(r, out); }
    std::string miss_note() const override { return note; }
};
std::string story_index(std::string_view path, std::string_view id, std::span<const std::uint8_t> bytes) {
    const a::Importer* imp = a::importer_for(path);
    return std::string(R"({"version": 1, "records": [{"id": ")") + std::string(id) + R"(", "path": ")" + std::string(path) + R"(", "hash": ")" + jage::core::sha256(bytes).hex() +
        R"(", "size": )" + std::to_string(bytes.size()) + R"(, "modified": 0, "importer_version": )" + std::to_string(imp != nullptr ? imp->version : 1) +
        R"(, "kind": "document", "intermediate_dir": "", "files": [], "imported": true, "subassets": []}]})";
}
}  // namespace

// Acceptance (manual 28, "Sealed parts"): a part that appears at a new revision of the mount reaches the database, the texture and sprite tables; a writable project's sealed/ is no part.
JAGE_TEST(database, a_part_that_appears_at_a_new_revision_reaches_every_reader) {
    const jage::test::TempDir base("assets-sealed-parts", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<SealedTree>();
    a::TextureTable clear_textures;
    clear_textures.profile = "desktop";
    clear_textures.textures["docs/a.json"] = a::TextureTableEntry{true, {jage::core::sha256("a")}, {}, false};
    tree->inner->files[std::string(a::kTextureTablePath)] = text_bytes(a::texture_table_json(clear_textures));
    p::mount(root, tree);
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        const std::uint64_t revision = db.revision();
        JAGE_CHECK(db.find_path("docs/a.json") != nullptr && db.find_path("story/b.json") == nullptr && a::part_files(root, "assets.manifest.json").size() == 1);
        const a::TextureTableView before = a::project_texture_table(root, *db.manifest_snapshot());
        JAGE_CHECK(before.state == a::TextureTableState::Ready && before.table->textures.size() == 1);
        JAGE_CHECK(a::project_sprite_table(root).state == a::SpriteBuildTableState::Absent);
        // a miss before the pack opens ends with the mount's note, once per asset and requester
        struct Capture { std::vector<std::string> warnings; jage::core::DiagnosticSink prev = nullptr; void* prev_user = nullptr; } cap;
        cap.prev = jage::core::diagnostic_sink(&cap.prev_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* c = static_cast<Capture*>(u);
            if (d.subsystem == "assets") c->warnings.emplace_back(d.message);
            if (c->prev != nullptr) c->prev(d, c->prev_user);
        }, &cap);
        db.report_missing_reference("story/b.json", a::AssetRequester::engine("test", "a sealed member"));
        db.report_missing(a::AssetId::parse("00000000000000b2"), a::AssetRequester::engine("test", "a sealed member"));
        jage::core::set_diagnostic_sink(cap.prev, cap.prev_user);
        std::printf("    miss before the unlock: %s\n", cap.warnings.empty() ? "(none)" : cap.warnings.front().c_str());
        JAGE_CHECK(cap.warnings.size() == 2 && std::ranges::all_of(cap.warnings, [&](const std::string& w) { return w.ends_with("; " + tree->note); }));
        // the pack opens: its parts appear below sealed/story/ and the tree grows
        const std::vector<std::uint8_t> doc = text_bytes("{\"b\": 2}");
        tree->inner->files["assets/story/b.json"] = doc;
        tree->inner->files["sealed/story/assets.manifest.json"] = text_bytes(R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000b2", "path": "story/b.json", "licence": "proprietary"}]})");
        tree->inner->files["sealed/story/cache/index.json"] = text_bytes(story_index("story/b.json", "00000000000000b2", doc));
        a::TextureTable sealed_textures;
        sealed_textures.profile = "desktop";
        sealed_textures.textures["story/b.json"] = a::TextureTableEntry{true, {jage::core::sha256("b")}, {}, false};
        tree->inner->files["sealed/story/" + std::string(a::kTextureTablePath)] = text_bytes(a::texture_table_json(sealed_textures));
        a::SpriteBuildTable sprites;
        sprites.profile = "desktop";
        a::SpriteBuildSprite sprite;
        sprite.id = a::AssetId::parse("00000000000000c3");
        sprite.texture = a::AssetId::parse("00000000000000b2");
        sprite.width = sprite.untrimmed_width = sprite.page_width = 16;
        sprite.height = sprite.untrimmed_height = sprite.page_height = 8;
        sprites.sprites.push_back(sprite);
        tree->inner->files["sealed/story/" + std::string(a::kSpriteBuildTablePath)] = text_bytes(a::sprite_build_table_json(sprites));
        tree->grew();
        const auto rec = db.find_path("story/b.json");
        const auto by_id = db.find(a::AssetId::parse("00000000000000b2"));
        const auto snapshot = db.manifest_snapshot();
        std::printf("    after the growth: record %s, entry %s, revision %llu -> %llu\n", rec != nullptr ? "found" : "missing", snapshot->find_path("story/b.json") != nullptr ? "found" : "missing",
                    static_cast<unsigned long long>(revision), static_cast<unsigned long long>(db.revision()));
        JAGE_CHECK(rec != nullptr && by_id != nullptr && rec == by_id && rec->imported && db.revision() > revision);
        JAGE_CHECK(snapshot->find_path("story/b.json") != nullptr && snapshot->find_path("docs/a.json") != nullptr && db.find_path("docs/a.json") != nullptr);
#if defined(_WIN32) || defined(__APPLE__)
        JAGE_CHECK(db.canonical_path("Story/B.json") == "story/b.json");  // the folded index holds the part's records too
#endif
        JAGE_CHECK(a::part_files(root, "assets.manifest.json") == (std::vector<std::string>{p::join(root, "assets.manifest.json"), p::join(root, "sealed/story/assets.manifest.json")}));
        const a::TextureTableView after = a::project_texture_table(root, *snapshot);
        JAGE_CHECK(after.state == a::TextureTableState::Ready && after.table->textures.size() == 2 && after.table->textures.contains("story/b.json") && after.generation != before.generation);
        const a::SpriteBuildTableView sprite_view = a::project_sprite_table(root);
        JAGE_CHECK(sprite_view.state == a::SpriteBuildTableState::Read && sprite_view.table->sprite(sprite.id) != nullptr);
    }
    p::unmount(root);
    // a writable project's sealed/ is a folder like any other: no reader merges it
    const std::string project = base.child("project");
    JAGE_CHECK(p::create_directories(p::join(project, "sealed/story")) && p::write_text(p::join(project, "sealed/story/assets.manifest.json"), "{}"));
    JAGE_CHECK(a::part_files(project, "assets.manifest.json").size() == 1 && p::sealed_parts(project).empty());
}

namespace {
// pack `pack` with one document at `path`: its file, manifest part and index part, the record's metadata if given
void add_pack(PackTree& tree, std::string_view pack, std::string_view path, std::string_view id, std::string_view metadata = {}) {
    const std::vector<std::uint8_t> doc = text_bytes("{\"p\": 1}");
    tree.files["assets/" + std::string(path)] = doc;
    const std::string dir = "sealed/" + std::string(pack) + "/";
    tree.files[dir + "assets.manifest.json"] = text_bytes(R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": ")" + std::string(id) + R"(", "path": ")" + std::string(path) + R"(", "licence": "proprietary"}]})");
    std::string index = story_index(path, id, doc);
    if (!metadata.empty()) index.insert(index.size() - 3, ", \"metadata\": " + std::string(metadata));
    tree.files[dir + "cache/index.json"] = text_bytes(index);
}
// the Error lines core::emit says while it lives, passed on to the sink before it
struct SaidErrors {
    std::vector<std::string> lines;
    jage::core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    SaidErrors() {
        prev = jage::core::diagnostic_sink(&prev_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* s = static_cast<SaidErrors*>(u);
            if (d.severity == jage::core::Severity::Error) s->lines.emplace_back(d.message);
            if (s->prev != nullptr) s->prev(d, s->prev_user);
        }, this);
    }
    ~SaidErrors() { jage::core::set_diagnostic_sink(prev, prev_user); }
    SaidErrors(const SaidErrors&) = delete;
    SaidErrors& operator=(const SaidErrors&) = delete;
};
}  // namespace

// Acceptance (manual 28, "Sealed parts"): a texture table a reader checked against a manifest from before the growth binds once the refreshed manifest is handed in, at the same revision.
JAGE_TEST(database, a_texture_table_checked_against_a_manifest_from_before_the_growth_binds_with_the_refreshed_one) {
    const jage::test::TempDir base("assets-sealed-stale-manifest", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<SealedTree>();
    a::TextureTable clear_textures;
    clear_textures.profile = "desktop";
    clear_textures.textures["docs/a.json"] = a::TextureTableEntry{true, {jage::core::sha256("a")}, {}, false};
    tree->inner->files[std::string(a::kTextureTablePath)] = text_bytes(a::texture_table_json(clear_textures));
    p::mount(root, tree);
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        const std::shared_ptr<const a::Manifest> stale = db.manifest_snapshot();
        JAGE_CHECK(a::project_texture_table(root, *stale).state == a::TextureTableState::Ready);
        add_pack(*tree->inner, "story", "story/b.json", "00000000000000b2");
        a::TextureTable sealed_textures;
        sealed_textures.profile = "desktop";
        sealed_textures.textures["story/b.json"] = a::TextureTableEntry{true, {jage::core::sha256("b")}, {}, false};
        tree->inner->files["sealed/story/" + std::string(a::kTextureTablePath)] = text_bytes(a::texture_table_json(sealed_textures));
        tree->grew();
        SaidErrors said;
        // a reader that took its snapshot before the growth asks at the new revision first
        const a::TextureTableView broken = a::project_texture_table(root, *stale);
        const a::TextureTableView fresh = a::project_texture_table(root, *db.manifest_snapshot());
        const a::TextureTableView again = a::project_texture_table(root, *stale);
        std::printf("    stale manifest: %s; refreshed: %s with %zu rows; errors said %zu\n", broken.state == a::TextureTableState::Broken ? "Broken" : "not Broken",
                    fresh.state == a::TextureTableState::Ready ? "Ready" : "not Ready", fresh.table != nullptr ? fresh.table->textures.size() : std::size_t{0}, said.lines.size());
        JAGE_CHECK(broken.state == a::TextureTableState::Broken && said.lines.size() == 1);
        JAGE_CHECK(fresh.state == a::TextureTableState::Ready && fresh.table != nullptr && fresh.table->textures.size() == 2 && fresh.generation != broken.generation);
        JAGE_CHECK(again.state == a::TextureTableState::Ready && again.generation == fresh.generation && said.lines.size() == 1);
    }
    p::unmount(root);
}

// Acceptance (manual 10, "Lists of a built game"): however many readers a start has, a mounted build's manifest and index are parsed once; a part that
// opens in between reaches the next database, and another build mounted at the same place is read anew.
JAGE_TEST(database, a_mounted_builds_lists_are_parsed_once_whoever_reads_them) {
    const jage::test::TempDir base("assets-shared-lists", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<SealedTree>();
    p::mount(root, tree);
    const std::uint64_t before = a::asset_lists_read();
    {
        a::Database host(root), reader(root), callers(root);
        JAGE_CHECK(host.open() && reader.open() && callers.open());
        a::Manifest alone;
        JAGE_CHECK(alone.load(p::join(root, "assets.manifest.json")) && alone.find_path("docs/a.json") != nullptr);
        std::printf("    three databases and a manifest: %llu lists parsed\n", static_cast<unsigned long long>(a::asset_lists_read() - before));
        JAGE_CHECK(a::asset_lists_read() - before == 2);
        const auto first = host.find_path("docs/a.json"), second = reader.find_path("docs/a.json");
        JAGE_CHECK(first != nullptr && first == second && reader.records().size() == 1 && callers.find(first->id) == first && reader.manifest_snapshot()->find(first->id) != nullptr);
        // the manifest of a build names all it ships: nobody walks its folder for more
        JAGE_CHECK(host.listed() && reader.listed());
        add_pack(*tree->inner, "story", "story/b.json", "00000000000000b2");
        tree->grew();
        a::Database late(root);
        JAGE_CHECK(late.open() && late.find_path("story/b.json") != nullptr && late.find_path("docs/a.json") == first && late.records().size() == 2);
        JAGE_CHECK(host.find_path("story/b.json") != nullptr && reader.manifest_snapshot()->find_path("story/b.json") != nullptr && alone.find_path("story/b.json") == nullptr);
    }
    p::unmount(root);
    auto other = std::make_shared<SealedTree>();
    other->inner = built_project("{\"a\": 2}");
    p::mount(root, other);
    // a start's readers come one after the other, each closed before the next: its hold keeps the lists between them
    for (const bool held : {false, true}) {
        std::optional<a::ListsHold> start;
        if (held) start.emplace();
        const std::uint64_t from = a::asset_lists_read();
        for (int k = 0; k < 2; ++k) {
            a::Manifest alone;
            JAGE_CHECK(alone.load(p::join(root, "assets.manifest.json")));
        }
        for (int k = 0; k < 2; ++k) {
            a::Database db(root);
            JAGE_CHECK(db.open());
        }
        const std::uint64_t read = a::asset_lists_read() - from;
        std::printf("    four readers in turn, %s: %llu lists parsed\n", held ? "held" : "not held", static_cast<unsigned long long>(read));
        JAGE_CHECK(read == (held ? 2u : 6u));
    }
    {
        const std::uint64_t again = a::asset_lists_read();
        a::Database db(root);
        JAGE_CHECK(db.open() && a::asset_lists_read() - again == 2 && db.find_path("docs/a.json")->content_hash == jage::core::sha256(text_bytes("{\"a\": 2}")));
    }
    p::unmount(root);
}

// Acceptance (manual 10, "Sealed parts"): a pack that opens while the database opens, after it read the parts and before its watcher registered, is read before open returns.
JAGE_TEST(database, a_pack_that_opens_while_the_database_opens_is_read_before_open_returns) {
    const jage::test::TempDir base("assets-sealed-open-race", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<SealedTree>();
    p::mount(root, tree);
    {
        a::Database db(root);
        a::detail::set_open_parts_pause([](void* u) {
            auto* t = static_cast<SealedTree*>(u);
            add_pack(*t->inner, "story", "story/b.json", "00000000000000b2");
            t->grew();
        }, tree.get());
        const bool opened = db.open();
        a::detail::set_open_parts_pause(nullptr, nullptr);
        std::printf("    the pack opened inside open(): record %s, entry %s\n", db.find_path("story/b.json") != nullptr ? "found" : "missing", db.manifest_snapshot()->find_path("story/b.json") != nullptr ? "found" : "missing");
        JAGE_CHECK(opened && db.find_path("story/b.json") != nullptr && db.manifest_snapshot()->find_path("story/b.json") != nullptr);
    }
    p::unmount(root);
}

// Acceptance (manual 10, "Sealed parts"): a part's record read at open gets its warnings once and no Added event, as a clear record; one read at a growth gets both once.
JAGE_TEST(database, a_part_record_read_at_open_gets_its_warnings_once_like_a_clear_one) {
    const jage::test::TempDir base("assets-sealed-warnings", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<SealedTree>();
    add_pack(*tree->inner, "story", "story/b.json", "00000000000000b2", R"({"warnings": ["texture story/b.png missing"]})");
    p::mount(root, tree);
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        const auto count = [&](std::string_view path) { return std::ranges::count_if(db.issues(), [&](const a::Issue& i) { return i.path == path; }); };
        const std::vector<a::ChangeEvent> at_open = db.take_events();
        const auto added = [](const std::vector<a::ChangeEvent>& ev, std::string_view path) { return std::ranges::count_if(ev, [&](const a::ChangeEvent& e) { return e.type == a::ChangeEvent::Added && e.path == path; }); };
        add_pack(*tree->inner, "tales", "tales/c.json", "00000000000000c3", R"({"warnings": ["texture tales/c.png missing"]})");
        tree->grew();
        const std::vector<a::ChangeEvent> at_growth = db.take_events();
        std::printf("    at open: %lld warning(s), %lld Added; at the growth: %lld warning(s), %lld Added\n", static_cast<long long>(count("story/b.json")), static_cast<long long>(added(at_open, "story/b.json")),
                    static_cast<long long>(count("tales/c.json")), static_cast<long long>(added(at_growth, "tales/c.json")));
        JAGE_CHECK(count("story/b.json") == 1 && added(at_open, "story/b.json") == 0);
        JAGE_CHECK(count("tales/c.json") == 1 && added(at_growth, "tales/c.json") == 1);
    }
    p::unmount(root);
}

// Acceptance (manual 10, "Sealed parts"): an index part that names a record the database already has, by id or by path, refuses its pack whole with one Error.
JAGE_TEST(database, an_index_part_that_names_a_held_record_again_refuses_its_pack) {
    const jage::test::TempDir base("assets-sealed-index-clash", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = std::make_shared<SealedTree>();
    add_pack(*tree->inner, "story", "story/b.json", "00000000000000b2");
    // a stray row for the clear document under another id
    const std::vector<std::uint8_t> doc = tree->inner->files["assets/docs/a.json"];
    std::string index = story_index("story/b.json", "00000000000000b2", doc);
    const std::string stray = story_index("docs/a.json", "00000000000000f1", doc);
    const std::size_t row = stray.find("{\"id\"");
    index.insert(index.size() - 2, ", " + stray.substr(row, stray.size() - row - 2));
    tree->inner->files["sealed/story/cache/index.json"] = text_bytes(index);
    p::mount(root, tree);
    {
        SaidErrors said;
        a::Database db(root);
        JAGE_CHECK(db.open());
        const auto a_records = std::ranges::count_if(db.records(), [](const a::AssetRecord& r) { return r.path == "docs/a.json"; });
        std::printf("    records of docs/a.json %lld, story/b.json %s, entry %s; errors: %s\n", static_cast<long long>(a_records), db.find_path("story/b.json") != nullptr ? "found" : "missing",
                    db.manifest_snapshot()->find_path("story/b.json") != nullptr ? "found" : "missing", said.lines.empty() ? "(none)" : said.lines.front().c_str());
        JAGE_CHECK(a_records == 1 && db.find_path("story/b.json") == nullptr && db.manifest_snapshot()->find_path("story/b.json") == nullptr);
        JAGE_CHECK(said.lines.size() == 1 && said.lines.front().find("assets/docs/a.json a second time") != std::string::npos && said.lines.front().ends_with("the assets of pack story stay unknown"));
    }
    p::unmount(root);
}

// Acceptance (manual 10, "Sealed parts"): the entries and records of parts follow the clear ones in path order, whichever pack opened first.
JAGE_TEST(database, parts_follow_the_clear_entries_in_path_order_whichever_pack_opened_first) {
    const jage::test::TempDir base("assets-sealed-order", false);
    const auto order = [&](std::string_view name, bool tales_first) {
        const std::string root = p::normalize(base.child(name));
        auto tree = std::make_shared<SealedTree>();
        p::mount(root, tree);
        std::vector<std::string> out;
        {
            a::Database db(root);
            JAGE_CHECK(db.open());
            add_pack(*tree->inner, tales_first ? "tales" : "story", tales_first ? "tales/c.json" : "story/b.json", tales_first ? "00000000000000c3" : "00000000000000b2");
            tree->grew();
            add_pack(*tree->inner, tales_first ? "story" : "tales", tales_first ? "story/b.json" : "tales/c.json", tales_first ? "00000000000000b2" : "00000000000000c3");
            tree->grew();
            for (const a::ManifestEntry& e : db.manifest_snapshot()->entries()) out.push_back("entry " + e.path);
            for (const a::AssetRecord& r : db.records()) out.push_back("record " + r.path);
        }
        p::unmount(root);
        return out;
    };
    const std::vector<std::string> story_first = order("story-first", false), tales_first = order("tales-first", true);
    std::string said;
    for (const std::string& s : tales_first) said += (said.empty() ? "" : ", ") + s;
    std::printf("    tales first: %s\n", said.c_str());
    JAGE_CHECK(story_first == tales_first);
    JAGE_CHECK(tales_first == (std::vector<std::string>{"entry docs/a.json", "entry story/b.json", "entry tales/c.json", "record docs/a.json", "record story/b.json", "record tales/c.json"}));
}

// Acceptance (manual 10, "Sealed parts"): a manifest part path that differs from a clear one only in ASCII case is refused where the file system folds case (macOS, Windows) and is its own path elsewhere.
JAGE_TEST(manifest, a_manifest_part_path_that_differs_only_in_case_is_refused_where_case_folds) {
    const jage::test::TempDir dir("assets-part-case", false);
    const std::string clear = p::join(dir.path(), "assets.manifest.json"), part = p::join(dir.path(), "part.json");
    JAGE_CHECK(p::create_directories(dir.path()));
    JAGE_CHECK(p::write_text(clear, R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "docs/a.json", "licence": "proprietary"}]})"));
    JAGE_CHECK(p::write_text(part, R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000b2", "path": "Docs/A.json", "licence": "proprietary"}]})"));
    a::Manifest m;
    JAGE_CHECK(m.load(clear));
    std::string error;
    const bool added = m.add_part(part, error);
    std::printf("    Docs/A.json beside docs/a.json: %s %s\n", added ? "added" : "refused", error.c_str());
#if defined(_WIN32) || defined(__APPLE__)
    JAGE_CHECK(!added && error.ends_with("assets/Docs/A.json is listed twice") && m.entries().size() == 1);
#else
    JAGE_CHECK(added && m.entries().size() == 2);
#endif
}

// The probe's stamp is the volume's clock: not older than a file written before it.
JAGE_TEST(database, the_volume_clock_is_not_older_than_a_file_written_before_it) {
    const jage::test::TempDir dir("assets-volume-clock", false);
    JAGE_CHECK(p::create_directories(dir.path()));
    const std::string before = p::join(dir.path(), "before.txt");
    JAGE_CHECK(p::write_text(before, "x"));
    p::FileInfo fi;
    std::int64_t clock = 0;
    JAGE_CHECK(p::stat(before, fi) && a::volume_clock_ns(dir.path(), clock) && clock >= fi.modified_ns && p::exists(a::volume_clock_file(dir.path())));
}

namespace {
// A project of the given documents, stamped one day back, scanned and saved, its index then rewritten as version 1.
void old_index_project(const TempProject& tp, std::initializer_list<const char*> docs) {
    const std::int64_t back = stamp_back();
    for (const char* f : docs) JAGE_CHECK(tp.write(f, std::string("{\"") + f + "\": 1}") && force_stamp(tp.file(f), back) == back);
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(make_version_1(tp.root));
}
a::SourceMatch current(a::Database& db, std::string_view path) {
    const auto rec = db.find_path(path);
    return rec != nullptr ? db.source_current(*rec) : a::SourceMatch::Missing;
}
}  // namespace

// Ruling 3: a reader (jage play) persists what it verified, and the next reader reads nothing.
JAGE_TEST(database, a_reader_saves_what_it_verified_once_and_the_next_reader_reads_nothing) {
    TempProject tp("reader-saves");
    old_index_project(tp, {"docs/a.json"});
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.ensure_indexed();
        JAGE_CHECK(current(db, "docs/a.json") == a::SourceMatch::Same && db.sources_read() == 1 && db.verified_notes() == 1);
        JAGE_CHECK(db.save_settled() && db.verified_notes() == 0);
    }
    JAGE_CHECK(index_settled(tp.root, "docs/a.json"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    JAGE_CHECK(db.find_path("docs/a.json")->stamp_settled && current(db, "docs/a.json") == a::SourceMatch::Same && db.sources_hashed() == 0);
}

// A built game's reader reads nothing for a verify and writes nothing: no attempt at a lock, a probe or the index.
JAGE_TEST(database, a_reader_of_read_only_content_writes_nothing) {
    const jage::test::TempDir base("assets-ro-reader", false);
    const std::string root = p::normalize(base.child("built"));
    auto tree = built_project("{\"a\": 1}");
    const std::vector<std::uint8_t> index_before = tree->files["cache/index.json"];
    p::mount(root, tree);
    struct Seen { int warnings = 0; } seen;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { if (d.severity >= jage::core::Severity::Warning) ++static_cast<Seen*>(user)->warnings; }, &seen);
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.ensure_indexed();
        bool read = true;
        const auto rec = db.find_path("docs/a.json");
        JAGE_CHECK(rec != nullptr && db.source_current(*rec, nullptr, nullptr, &read) == a::SourceMatch::Same && !read && db.sources_read() == 0);
        JAGE_CHECK(!db.save_settled() && db.verified_notes() == 0);
    }
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    p::unmount(root);
    JAGE_CHECK(seen.warnings == 0 && tree->files.size() == 3 && tree->files["cache/index.json"] == index_before);
}

// While an editor holds the project's index a reader writes nothing and does not wait; its notes are written once the editor is gone.
JAGE_TEST(database, a_reader_writes_nothing_and_does_not_wait_while_an_editor_holds_the_project) {
    TempProject tp("reader-editor");
    old_index_project(tp, {"docs/a.json"});
    auto editor = std::make_unique<a::Database>(tp.root);
    JAGE_CHECK(editor->open() && editor->hold_owner() && editor->hold_owner());
    std::string before, after;
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), before));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    JAGE_CHECK(current(db, "docs/a.json") == a::SourceMatch::Same);
    JAGE_CHECK(!db.save_settled() && db.verified_notes() == 1);
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), after) && after == before);
    editor.reset();
    JAGE_CHECK(db.save_settled() && index_settled(tp.root, "docs/a.json"));
}

// A reader adds marks to the index on disk only where it still names a source as the reader read it; what others wrote stays.
JAGE_TEST(database, a_reader_marks_only_records_the_index_on_disk_still_names_as_it_read_them) {
    TempProject tp("reader-merge");
    old_index_project(tp, {"docs/a.json", "docs/b.json"});
    a::Database reader(tp.root);
    JAGE_CHECK(reader.open());
    reader.ensure_indexed();
    JAGE_CHECK(current(reader, "docs/a.json") == a::SourceMatch::Same && current(reader, "docs/b.json") == a::SourceMatch::Same && reader.verified_notes() == 2);
    const std::int64_t ahead = stamp_ahead();
    JAGE_CHECK(force_stamp(tp.file("docs/b.json"), ahead) == ahead && tp.write("docs/c.json", "{\"c\": 1}"));
    {
        // another tool saves in between, settling nothing itself: its volume clock lies behind every stamp
        const a::ClockSeam behind{0, 0, stamp_back() - 10'000'000'000};
        a::Database other(tp.root);
        other.set_clock_seam(&behind);
        JAGE_CHECK(other.open());
        other.scan();
        JAGE_CHECK(other.save());
    }
    JAGE_CHECK(!index_settled(tp.root, "docs/a.json"));
    JAGE_CHECK(reader.save_settled());
    jage::core::json::Value index;
    JAGE_CHECK(read_index(tp.root, index));
    const auto* b = index_record(index, "docs/b.json");
    JAGE_CHECK(index_settled(tp.root, "docs/a.json") && !index_settled(tp.root, "docs/b.json") && b != nullptr && b->find("modified")->as_int() == ahead && index_record(index, "docs/c.json") != nullptr);
}

// The volume's clock failing, the poll reads each unsure source of an old index once and then never again.
JAGE_TEST(database, a_poll_with_a_probe_that_fails_reads_each_unsure_source_once) {
    TempProject tp("poll-probe-fails");
    old_index_project(tp, {"docs/a.json", "docs/b.json"});
    JAGE_CHECK(p::create_directories(a::volume_clock_file(p::join(tp.root, "cache"))));
    std::string before, now;
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), before));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    (void)db.poll();
    JAGE_CHECK(db.sources_read() == 2);
    (void)db.poll();
    JAGE_CHECK(db.sources_read() == 2 && !db.find_path("docs/a.json")->stamp_settled && !db.find_path("docs/b.json")->stamp_settled);
    // nothing settled, so the poll writes no index
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), now) && now == before);
}

// The rule: a stamp settles only by more than the margin, never by a clock at or behind it.
JAGE_TEST(database, a_stamp_settles_only_when_the_clock_is_more_than_the_margin_past_it) {
    static_assert(!a::stamp_settles(0, a::kStampSettleNs) && a::stamp_settles(0, a::kStampSettleNs + 1) && !a::stamp_settles(10, 5) && !a::stamp_settles(10, 10));
    const std::int64_t s = 1'700'000'000'000'000'000LL;
    JAGE_CHECK(!a::stamp_settles(s, s + a::kStampSettleNs) && a::stamp_settles(s, s + a::kStampSettleNs + 1) && !a::stamp_settles(s, s - 1));
    p::FileInfo now;
    now.size = 4;
    now.modified_ns = s;
    JAGE_CHECK(a::stamp_verdict(now, 4, s, true, 0) == a::StampVerdict::Same && a::stamp_verdict(now, 4, s, false, 0) == a::StampVerdict::Unsure);
    JAGE_CHECK(a::stamp_verdict(now, 5, s, true, 0) == a::StampVerdict::Differs && a::stamp_verdict(now, 4, s + 1, true, 0) == a::StampVerdict::Differs && a::stamp_verdict(now, 4, s - 1, true, 0) == a::StampVerdict::Differs);
    now.changed_ns = s + 5;
    JAGE_CHECK(a::stamp_verdict(now, 4, s, true, s + 5) == a::StampVerdict::Same && a::stamp_verdict(now, 4, s, true, 0) == a::StampVerdict::Same && a::stamp_verdict(now, 4, s, true, s + 4) == a::StampVerdict::Unsure);
}

// A probe a reader keeps is not used once the wall clock went behind the moment it was taken: a source stamped after the step is not noted.
JAGE_TEST(database, a_kept_probe_is_not_used_after_the_wall_clock_went_behind_it) {
    TempProject tp("kept-probe");
    old_index_project(tp, {"docs/a.json", "docs/b.json"});
    const std::int64_t real = p::wall_ns();
    const std::int64_t stepped = real - 3'600'000'000'000;
    // b written after the step: 2.5 s behind the wall clock, 1.5 s behind the volume's
    const std::int64_t b_stamp = stepped - 2'500'000'000;
    JAGE_CHECK(force_stamp(tp.file("docs/b.json"), b_stamp) == b_stamp);
    {
        const a::ClockSeam behind{0, 0, stamp_back() - 10'000'000'000};
        a::Database other(tp.root);
        other.set_clock_seam(&behind);
        JAGE_CHECK(other.open());
        other.scan();
        JAGE_CHECK(other.save());
    }
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    a::ClockSeam seam{real, 1'000'000'000, real};
    db.set_clock_seam(&seam);
    JAGE_CHECK(current(db, "docs/a.json") == a::SourceMatch::Same && db.verified_notes() == 1);
    seam = a::ClockSeam{stepped, 2'000'000'000, stepped - 1'000'000'000};
    JAGE_CHECK(current(db, "docs/b.json") == a::SourceMatch::Same && db.sources_read() == 2 && db.verified_notes() == 1);
}

// The walk of a save beside a reader: a verifying scan saves another hash under the same size and stamp, and the reader does not put its old view back.
JAGE_TEST(database, a_verify_saved_beside_a_reader_is_not_put_back) {
    TempProject tp("reader-verify");
    old_index_project(tp, {"docs/a.json"});
    a::Database reader(tp.root);
    JAGE_CHECK(reader.open());
    reader.ensure_indexed();
    JAGE_CHECK(current(reader, "docs/a.json") == a::SourceMatch::Same && reader.verified_notes() == 1);
    p::FileInfo fi;
    JAGE_CHECK(p::stat(tp.file("docs/a.json"), fi));
    const std::string changed = "{\"docs/a.json\": 2}";
    JAGE_CHECK(changed.size() == fi.size && tp.write("docs/a.json", changed) && force_stamp(tp.file("docs/a.json"), fi.modified_ns) == fi.modified_ns);
    {
        // the verify settles nothing itself here, so a mark on the record could only come from the reader
        const a::ClockSeam behind{0, 0, stamp_back() - 10'000'000'000};
        a::Database other(tp.root);
        other.set_clock_seam(&behind);
        JAGE_CHECK(other.open());
        other.scan(a::ScanMode::Verify);
        JAGE_CHECK(other.imports_run() == 1 && other.save());
    }
    JAGE_CHECK(!reader.save_settled());
    jage::core::json::Value index;
    JAGE_CHECK(read_index(tp.root, index));
    const auto* rec = index_record(index, "docs/a.json");
    JAGE_CHECK(rec != nullptr && rec->find("hash")->as_string() == jage::core::sha256(changed).hex() && !index_settled(tp.root, "docs/a.json"));
}

// Bug: a source the poll could not read used up the verify budget of every pass, so the editor never verified the sources behind it.
JAGE_TEST(database, a_source_that_cannot_be_read_leaves_the_verify_budget_to_the_others) {
#if defined(_WIN32)
    std::printf("    skipped: a file mode the owner cannot read does not exist on Windows (a file held open exclusively is the case there)\n");
#else
    TempProject tp("poll-unreadable");
    old_index_project(tp, {"docs/a.json", "docs/b.json"});
    const std::string locked = tp.file("docs/a.json");
    JAGE_CHECK(::chmod(locked.c_str(), 0) == 0);
    std::vector<std::uint8_t> probe;
    if (p::read_file(locked, probe)) {
        std::printf("    skipped: this user reads a file of mode 000\n");
    } else {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.set_poll_verify_budget(1);
        (void)db.poll();
        JAGE_CHECK(db.sources_read() == 1 && db.find_path("docs/b.json")->stamp_settled && db.unsure_pending().count == 1);
    }
    JAGE_CHECK(::chmod(locked.c_str(), 0644) == 0);
#endif
}

// The editor's poll does not write the index while another writer holds cache/index.lock: it tries again at its next pass.
JAGE_TEST(database, a_poll_skips_its_index_write_while_the_index_lock_is_held_and_writes_at_the_next_pass) {
    TempProject tp("poll-index-lock");
    old_index_project(tp, {"docs/a.json", "docs/b.json"});
    std::string before, now;
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), before));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    {
        p::FileLock writer;
        JAGE_CHECK(writer.acquire(p::join(tp.root, "cache/index.lock")));
        for (int pass = 0; pass < 4 && db.unsure_pending().count > 0; ++pass) (void)db.poll();
        JAGE_CHECK(db.unsure_pending().count == 0 && db.find_path("docs/a.json")->stamp_settled);
        (void)db.poll();
        JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), now) && now == before);
    }
    (void)db.poll();
    JAGE_CHECK(index_settled(tp.root, "docs/a.json") && index_settled(tp.root, "docs/b.json"));
}

// A reader writes nothing while cache/index.lock stays busy (after the rule's 1 s of tries) and keeps its notes for the exit save.
JAGE_TEST(database, a_reader_writes_nothing_while_the_index_lock_is_held_and_keeps_its_notes) {
    TempProject tp("reader-index-lock");
    old_index_project(tp, {"docs/a.json"});
    std::string before, now;
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), before));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    JAGE_CHECK(current(db, "docs/a.json") == a::SourceMatch::Same && db.verified_notes() == 1);
    {
        p::FileLock writer;
        JAGE_CHECK(writer.acquire(p::join(tp.root, "cache/index.lock")));
        JAGE_CHECK(!db.save_settled() && db.verified_notes() == 1);
        JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), now) && now == before);
    }
    JAGE_CHECK(db.save_settled() && db.verified_notes() == 0 && index_settled(tp.root, "docs/a.json"));
}

// The merge keeps what it does not mark: numbers of every kind in a record's metadata come out as they went in.
JAGE_TEST(database, a_reader_merge_keeps_the_numbers_it_does_not_mark) {
    TempProject tp("reader-numbers");
    old_index_project(tp, {"docs/a.json"});
    const std::string file = p::join(tp.root, "cache/index.json");
    std::string text;
    jage::core::json::Value v;
    jage::core::json::ParseError err;
    JAGE_CHECK(p::read_text(file, text) && jage::core::json::parse(text, v, err));
    jage::core::json::Object meta;
    meta.emplace_back("big", jage::core::json::Value(std::int64_t{9007199254740993}));
    meta.emplace_back("huge", jage::core::json::Value(std::uint64_t{18446744073709551615u}));
    meta.emplace_back("tenth", jage::core::json::Value(0.1));
    meta.emplace_back("far", jage::core::json::Value(1.5e300));
    meta.emplace_back("negative", jage::core::json::Value(-2.25e-300));
    for (auto& [k, val] : v.as_object()) if (k == "records") for (auto& r : val.as_array()) for (auto& [f, x] : r.as_object()) if (f == "metadata") x = jage::core::json::Value(meta);
    JAGE_CHECK(p::write_text(file, jage::core::json::write(v)));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    JAGE_CHECK(current(db, "docs/a.json") == a::SourceMatch::Same && db.save_settled());
    jage::core::json::Value after;
    JAGE_CHECK(read_index(tp.root, after));
    const auto* rec = index_record(after, "docs/a.json");
    const auto* m = rec != nullptr ? rec->find("metadata") : nullptr;
    JAGE_CHECK(m != nullptr && m->find("big")->as_int() == 9007199254740993 && m->find("huge")->as_uint() == 18446744073709551615u);
    JAGE_CHECK(m != nullptr && m->find("tenth")->as_double() == 0.1 && m->find("far")->as_double() == 1.5e300 && m->find("negative")->as_double() == -2.25e-300);
}

namespace {
// A project whose assets/docs/a.json is listed; `place` lays the file out, the import's answer is returned.
bool imports_listed_document(const char* tag, const std::function<bool(const std::string& root, const std::string& outside)>& place) {
    jage::test::TempDir dir(std::string("assets-") + tag, false);
    const std::string root = p::join(dir.path(), "project"), outside = p::join(dir.path(), "outside");
    bool ok = p::create_directories(root) && p::create_directories(outside) && p::write_text(p::join(root, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"test\"}\n");
    ok = ok && place(root, outside);
    JAGE_CHECK(ok);
    a::Database db(root);
    JAGE_CHECK(db.open());
    a::AssetRecord rec;
    return db.ensure_imported_path("docs/a.json", rec);
}
const char* kListedDocument = R"({"version": 1, "default_licence": "CC0", "entries": [{"id": "00000000000000a1", "path": "docs/a.json", "licence": "CC0"}]})";
}  // namespace

JAGE_TEST(database, a_listed_source_below_a_link_out_of_the_project_is_not_read) {
    jage::jobs::start();
    JAGE_CHECK(!imports_listed_document("link-below", [](const std::string& root, const std::string& outside) {
        return p::write_text(p::join(outside, "a.json"), "{}") && p::create_directories(p::join(root, "assets")) && p::create_directory_link(outside, p::join(root, "assets/docs")) &&
               p::write_text(p::join(root, "assets.manifest.json"), kListedDocument);
    }));
    jage::jobs::stop();
}

JAGE_TEST(database, an_assets_folder_that_links_out_of_the_project_is_not_read) {
    jage::jobs::start();
    JAGE_CHECK(!imports_listed_document("assets-link", [](const std::string& root, const std::string& outside) {
        return p::create_directories(p::join(outside, "docs")) && p::write_text(p::join(outside, "docs/a.json"), "{}") && p::create_directory_link(outside, p::join(root, "assets")) &&
               p::write_text(p::join(root, "assets.manifest.json"), kListedDocument);
    }));
    jage::jobs::stop();
}

JAGE_TEST(database, a_listed_source_below_a_link_inside_the_project_is_read) {
    jage::jobs::start();
    JAGE_CHECK(imports_listed_document("link-inside", [](const std::string& root, const std::string&) {
        return p::create_directories(p::join(root, "assets/real")) && p::write_text(p::join(root, "assets/real/a.json"), "{}") && p::create_directory_link(p::join(root, "assets/real"), p::join(root, "assets/docs")) &&
               p::write_text(p::join(root, "assets.manifest.json"), kListedDocument);
    }));
    jage::jobs::stop();
}

#if !defined(_WIN32)
JAGE_TEST(database, an_asset_path_that_starts_with_a_drive_is_not_read_on_any_host) {
    jage::jobs::start();
    jage::test::TempDir dir("assets-drive", false);
    const std::string root = dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/C:")));
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), "{\"format\": \"jage-project\", \"version\": 1, \"name\": \"test\"}\n"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/C:/a.json"), "{}"));
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), R"({"version": 1, "default_licence": "CC0", "entries": [{"id": "00000000000000a2", "path": "C:/a.json", "licence": "CC0"}]})"));
    a::Database db(root);
    JAGE_CHECK(db.open());
    a::AssetRecord rec;
    JAGE_CHECK(!db.ensure_imported_path("C:/a.json", rec));
    jage::jobs::stop();
}
#endif

JAGE_TEST(manifest, a_texture_table_key_folds_and_may_hold_a_backslash_on_posix) {
    const std::string hex(64, 'a');
    const auto table = [&](const std::string& key) {
        return R"({"format": 2, "profile": "desktop", "textures": {")" + key + R"(": {"source": true, "keys": [")" + hex + R"("]}}, "model_textures": {}})";
    };
    a::TextureTable t;
    std::string error;
    JAGE_CHECK(a::parse_texture_table(table("ui/../ui/a.png"), t, error) && t.textures.contains("ui/a.png"));
#if !defined(_WIN32)
    JAGE_CHECK(a::parse_texture_table(table("ui\\\\b.png"), t, error) && t.textures.contains("ui\\b.png"));
#endif
    JAGE_CHECK(!a::parse_texture_table(table("../a.png"), t, error));
}

namespace {
struct FolderSwap {
    std::string folder, moved, outside;
    bool done = false;
};
void swap_folder_for_link_out(void* user) {
    FolderSwap& s = *static_cast<FolderSwap*>(user);
    s.done = p::rename(s.folder, s.moved) && p::create_directory_link(s.outside, s.folder);
}
std::span<const std::uint8_t> bytes_of(std::string_view text) { return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}; }
}  // namespace

JAGE_TEST(database, a_folder_swapped_for_a_link_out_between_the_check_and_the_write_takes_no_byte) {
    jage::test::TempDir dir("assets-write-swap", false);
    const std::string root = p::join(dir.path(), "project"), outside = p::join(dir.path(), "outside");
    JAGE_CHECK(p::create_directories(p::join(root, "assets/docs")) && p::create_directories(outside));
    const p::ResolvedRoot project(root);
    std::string error;
    JAGE_CHECK(a::write_project_file(project, "docs/a.json", bytes_of("{}"), error));
    JAGE_CHECK(p::exists(p::join(root, "assets/docs/a.json")));
    // a link that stays inside the project is followed
    JAGE_CHECK(p::create_directory_link(p::join(root, "assets/docs"), p::join(root, "assets/inner")));
    JAGE_CHECK(a::write_project_file(project, "inner/b.json", bytes_of("{}"), error));
    JAGE_CHECK(p::exists(p::join(root, "assets/docs/b.json")));
    FolderSwap swap{p::join(root, "assets/docs"), p::join(root, "assets/docs-moved"), outside};
    p::detail::set_write_below_pause(swap_folder_for_link_out, &swap);
    error.clear();
    const bool wrote = a::write_project_file(project, "docs/c.json", bytes_of("{}"), error);
    p::detail::set_write_below_pause(nullptr, nullptr);
    JAGE_CHECK(swap.done);
    JAGE_CHECK(!wrote && !p::exists(p::join(outside, "c.json")));
    JAGE_CHECK(error.find("outside") != std::string::npos);
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(outside, left) && left.empty());
}

JAGE_TEST(database, save_snapshot_does_not_overwrite_newer_import_index) {
    static std::atomic<bool> g_allow_import{false};
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        a::Importer imp;
        imp.name = "test_save_gen";
        imp.extensions = {".jage_savegen"};
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            if (!g_allow_import.load(std::memory_order_acquire)) { out.error = "not ready"; return; }
            (void)p::write_text(p::join(in.intermediate_dir, "ok.bin"), "OK");
            out.kind = a::Kind::Other;
            out.files = {"ok.bin"};
        };
        a::register_importer(std::move(imp));
    });
    g_allow_import.store(false, std::memory_order_release);
    TempProject tp("db-save-gen");
    JAGE_CHECK(tp.write("data/keep.json", R"({"ok":true})"));
    JAGE_CHECK(tp.write("data/item.jage_savegen", "payload"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto rec_before = db.find_path("data/item.jage_savegen");
    JAGE_CHECK(rec_before != nullptr && !rec_before->imported);
    if (rec_before == nullptr) return;
    const a::AssetId item_id = rec_before->id;

    struct PauseCtx {
        std::mutex m;
        std::condition_variable cv;
        bool paused = false;
        bool release = false;
    } ctx;
    a::detail::set_save_index_pause([](void* u) {
        auto& c = *static_cast<PauseCtx*>(u);
        std::unique_lock lk(c.m);
        c.paused = true;
        c.cv.notify_all();
        c.cv.wait(lk, [&] { return c.release; });
    }, &ctx);

    bool save_ok = false;
    std::thread saver([&] { save_ok = db.save(); });
    {
        std::unique_lock lk(ctx.m);
        ctx.cv.wait(lk, [&] { return ctx.paused; });
    }
    // Complete a real import while save() is paused between releasing records_mutex_ and writing its older snapshot.
    g_allow_import.store(true, std::memory_order_release);
    a::AssetRecord imported;
    JAGE_CHECK(db.ensure_imported(item_id, imported) && imported.imported && !imported.intermediate_files.empty());
    {
        std::lock_guard lk(ctx.m);
        ctx.release = true;
    }
    ctx.cv.notify_all();
    saver.join();
    a::detail::set_save_index_pause(nullptr, nullptr);
    JAGE_CHECK(save_ok);

    // Reopen from index.json on disk: the newer import must survive, not be overwritten by save()'s older snapshot.
    a::Database reopened(tp.root);
    JAGE_CHECK(reopened.open());
    const auto rec_after = reopened.find(item_id);
    JAGE_CHECK(rec_after != nullptr && rec_after->imported && rec_after->intermediate_files.size() == 1 && rec_after->intermediate_files[0] == "ok.bin");
}

// On a named-volumes platform, project_file and write_project_file refuse <name>:/... as absolute (Climbs).
JAGE_TEST(database, project_file_refuses_named_volume_paths_as_absolute) {
    jage::test::TempDir dir("assets-named-vol", false);
    const std::string root = p::join(dir.path(), "project");
    JAGE_CHECK(p::create_directories(p::join(root, "assets")));
    const p::ResolvedRoot project(root);
    const p::ScopedNamedVolumes enable(true);
    std::string full, error;
    p::PathRefusal why = p::PathRefusal::None;
    JAGE_CHECK(!a::project_file(project, "vol:/x.png", full, error, &why) && why == p::PathRefusal::Climbs && error.find("is absolute") != std::string::npos);
    why = p::PathRefusal::None;
    error.clear();
    JAGE_CHECK(!a::write_project_file(project, "vol:/x.png", bytes_of("data"), error, &why) && why == p::PathRefusal::Climbs && error.find("is absolute") != std::string::npos);
    JAGE_CHECK(!p::exists(p::join(root, "assets/vol:")));
}

// A dependency changed after the importer read it must never be published to the cache server under the newer key.
JAGE_TEST(database, dependency_change_after_read_never_poisons_cache_server) {
    static std::atomic<bool> mutate_after_read{false};
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        a::Importer imp;
        imp.name = "test_dep_race";
        imp.extensions = {".jage_deprace"};
        imp.dependencies = [](std::string_view) { return std::vector<std::string>{"data/dep.txt"}; };
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            const std::string dep_path = p::join(p::parent_path(in.path), "dep.txt");
            std::string dep_text;
            if (!p::read_text(dep_path, dep_text)) { out.error = "missing dep"; return; }
            (void)p::write_text(p::join(in.intermediate_dir, "result.txt"), "from:" + dep_text);
            out.kind = a::Kind::Other;
            out.files = {"result.txt"};
            out.dependencies = {"data/dep.txt"};
            out.dependency_hashes.push_back(a::DependencyObservation{"data/dep.txt", a::DependencyObservation::Mode::Content, true, jage::core::sha256(dep_text)});
            if (mutate_after_read.exchange(false)) (void)p::write_text(dep_path, "B2");
        };
        a::register_importer(std::move(imp));
    });

    TempProject srv("dep-race-srv");
    a::CacheServerConfig cfg;
    cfg.directory = p::join(srv.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(cfg));

    // Machine A reads dep=B1, then dep mutates to B2 before publish_intermediate runs.
    TempProject a_proj("dep-race-a");
    JAGE_CHECK(p::write_text(p::join(a_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
    JAGE_CHECK(a_proj.write("data/item.jage_deprace", "source-bytes"));
    JAGE_CHECK(a_proj.write("data/dep.txt", "B1"));
    mutate_after_read.store(true);
    {
        a::Database db_a(a_proj.root);
        JAGE_CHECK(db_a.open());
        db_a.scan();
    }

    // Machine B has dep=B2: it must not receive machine A's stale "from:B1" intermediate from the server.
    TempProject b_proj("dep-race-b");
    JAGE_CHECK(p::write_text(p::join(b_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
    JAGE_CHECK(b_proj.write("data/item.jage_deprace", "source-bytes"));
    JAGE_CHECK(b_proj.write("data/dep.txt", "B2"));
    mutate_after_read.store(false);
    {
        a::Database db_b(b_proj.root);
        JAGE_CHECK(db_b.open());
        db_b.scan();
        const auto rec = db_b.find_path("data/item.jage_deprace");
        JAGE_CHECK(rec != nullptr && rec->imported && !rec->intermediate_files.empty());
        if (rec != nullptr && !rec->intermediate_files.empty()) {
            std::string got;
            JAGE_CHECK(p::read_text(p::join(rec->intermediate_dir, rec->intermediate_files[0]), got));
            JAGE_CHECK(got == "from:B2");
        }
    }

    // Machine C has dep=B1: it restores machine A's verified "from:B1" intermediate directly from the server.
    TempProject c_proj("dep-race-c");
    JAGE_CHECK(p::write_text(p::join(c_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
    JAGE_CHECK(c_proj.write("data/item.jage_deprace", "source-bytes"));
    JAGE_CHECK(c_proj.write("data/dep.txt", "B1"));
    {
        a::Database db_c(c_proj.root);
        JAGE_CHECK(db_c.open());
        db_c.scan();
        const auto rec = db_c.find_path("data/item.jage_deprace");
        JAGE_CHECK(rec != nullptr && rec->imported && db_c.imports_restored() >= 1);
        if (rec != nullptr && !rec->intermediate_files.empty()) {
            std::string got;
            JAGE_CHECK(p::read_text(p::join(rec->intermediate_dir, rec->intermediate_files[0]), got));
            JAGE_CHECK(got == "from:B1");
        }
    }
}

#if !defined(_WIN32)
// A model texture present on disk but unreadable (chmod 000) imports with its warning and publishes under the absent key.
JAGE_TEST(database, unreadable_model_texture_imports_with_warning_under_absent_key) {
    TempProject srv("depv-unreadable-srv");
    a::CacheServerConfig cfg;
    cfg.directory = p::join(srv.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(cfg));

    a::Image img;
    img.width = 4; img.height = 4; img.channels = 4; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(4u * 4u * 4u, 220u);
    const std::vector<std::uint8_t> png = a::encode_png(img);
    const std::string obj_text = "mtllib mat.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nusemtl m\nf 1/1 2/2 3/3\n";
    const std::string mtl_text = "newmtl m\nKd 1 1 1\nmap_Kd albedo.png\nmap_d opacity.png\n";

    TempProject a_proj("depv-unreadable-a"), b_proj("depv-unreadable-b");
    JAGE_CHECK(p::write_text(p::join(a_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
    JAGE_CHECK(p::write_text(p::join(b_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
    for (const auto* tp : {&a_proj, &b_proj}) {
        JAGE_CHECK(tp->write("models/box.obj", obj_text));
        JAGE_CHECK(tp->write("models/mat.mtl", mtl_text));
        JAGE_CHECK(p::write_file(p::join(tp->root, "assets/models/albedo.png"), png));
    }
    const std::string blocked = p::join(a_proj.root, "assets/models/opacity.png");
    JAGE_CHECK(p::write_file(blocked, png));
    JAGE_CHECK(::chmod(blocked.c_str(), 0) == 0);
    struct ChmodRestore {
        std::string path;
        ~ChmodRestore() { (void)::chmod(path.c_str(), 0644); }
    } restore{blocked};
    // Skip only when running as root (chmod 000 still readable).
    std::vector<std::uint8_t> probe;
    if (p::read_file(blocked, probe)) return;

    {
        a::Database db_a(a_proj.root);
        JAGE_CHECK(db_a.open());
        db_a.scan();
        const auto r = db_a.find_path("models/box.obj");
        const bool has_warn = std::any_of(db_a.issues().begin(), db_a.issues().end(), [](const a::Issue& i) {
            return i.path == "models/box.obj" && i.reason.find("opacity.png") != std::string::npos && i.reason.find("it was not found") != std::string::npos;
        });
        JAGE_CHECK(r != nullptr && r->imported && r->error.empty() && has_warn);
    }

    // Checkout B has opacity.png genuinely absent and restores A's intermediate directly from the server.
    {
        a::Database db_b(b_proj.root);
        JAGE_CHECK(db_b.open());
        db_b.scan();
        const auto r = db_b.find_path("models/box.obj");
        JAGE_CHECK(r != nullptr && r->imported && db_b.imports_run() == 0 && db_b.imports_restored() >= 2);
    }
}
#endif

namespace {
struct DepVerifyHook {
    enum class Mode { None, PreReadToB1, AbaB0B1B0, PostReadToB2, UnreportedOnce, UnreportedAlways, PresenceFlipAlways, ConflictRetryable, FatalUndeclared };
    std::atomic<int> mode{static_cast<int>(Mode::None)};
    std::atomic<int> calls{0};
};
DepVerifyHook g_dep_verify_hook;

void ensure_dep_verify_importers() {
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        a::Importer imp;
        imp.name = "test_dep_verify";
        imp.extensions = {".jage_depv"};
        imp.dependencies = [](std::string_view) { return std::vector<std::string>{"data/dep.txt"}; };
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            const int call = g_dep_verify_hook.calls.fetch_add(1) + 1;
            const auto mode = static_cast<DepVerifyHook::Mode>(g_dep_verify_hook.mode.load());
            const std::string dep_path = p::join(p::parent_path(in.path), "dep.txt");
            if (mode == DepVerifyHook::Mode::PreReadToB1 && call == 1) (void)p::write_text(dep_path, "B1");
            if (mode == DepVerifyHook::Mode::AbaB0B1B0 && call == 1) (void)p::write_text(dep_path, "B1");
            std::string dep_text;
            if (!p::read_text(dep_path, dep_text)) { out.error = "missing dep"; return; }
            (void)p::write_text(p::join(in.intermediate_dir, "out.txt"), "val:" + dep_text);
            out.kind = a::Kind::Other;
            out.files = {"out.txt"};
            out.dependencies = {"data/dep.txt"};
            if (mode == DepVerifyHook::Mode::PreReadToB1 || mode == DepVerifyHook::Mode::AbaB0B1B0 || mode == DepVerifyHook::Mode::PostReadToB2 || mode == DepVerifyHook::Mode::None) {
                out.dependency_hashes.push_back(a::DependencyObservation{"data/dep.txt", a::DependencyObservation::Mode::Content, true, jage::core::sha256(dep_text)});
            }
            if (mode == DepVerifyHook::Mode::AbaB0B1B0 && call == 1) (void)p::write_text(dep_path, "B0");
            if (mode == DepVerifyHook::Mode::PostReadToB2 && call == 1) (void)p::write_text(dep_path, "B2");
            if (mode == DepVerifyHook::Mode::UnreportedOnce && call == 1) (void)p::write_text(dep_path, "B1");
            if (mode == DepVerifyHook::Mode::UnreportedAlways) (void)p::write_text(dep_path, "B" + std::to_string(call));
            if (mode == DepVerifyHook::Mode::PresenceFlipAlways) {
                out.dependency_hashes.push_back(a::DependencyObservation{"data/dep.txt", a::DependencyObservation::Mode::Presence, true, {}});
                (void)p::remove_file(dep_path);
            }
            if (mode == DepVerifyHook::Mode::ConflictRetryable) {
                out.dependency_hashes.push_back(a::DependencyObservation{"data/dep.txt", a::DependencyObservation::Mode::Content, true, jage::core::sha256("X")});
                out.dependency_hashes.push_back(a::DependencyObservation{"data/dep.txt", a::DependencyObservation::Mode::Content, true, jage::core::sha256("Y")});
            }
            if (mode == DepVerifyHook::Mode::FatalUndeclared) {
                out.dependency_hashes.push_back(a::DependencyObservation{"data/undeclared.txt", a::DependencyObservation::Mode::Content, true, jage::core::sha256("X")});
            }
        };
        a::register_importer(std::move(imp));

        a::Importer dyn;
        dyn.name = "test_dep_dyn";
        dyn.extensions = {".jage_depdyn"};
        dyn.version = 1;
        dyn.kind = a::Kind::Other;
        dyn.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            g_dep_verify_hook.calls.fetch_add(1);
            const std::string dep_path = p::join(p::parent_path(in.path), "dep.txt");
            std::string dep_text;
            if (!p::read_text(dep_path, dep_text)) { out.error = "missing dep"; return; }
            (void)p::write_text(p::join(in.intermediate_dir, "out.txt"), "dyn:" + dep_text);
            out.kind = a::Kind::Other;
            out.files = {"out.txt"};
            out.dependencies = {"data/dep.txt"};
        };
        a::register_importer(std::move(dyn));
    });
}

std::string read_dep_out(const std::shared_ptr<const a::AssetRecord>& r) {
    std::string s;
    if (r != nullptr && !r->intermediate_files.empty()) (void)p::read_text(p::join(r->intermediate_dir, r->intermediate_files[0]), s);
    return s;
}
}  // namespace

// Pre-read mutation + relocation, ABA change (B0->B1->B0), and synchronous ensure_imported never poison K(B0) or K(B2).
JAGE_TEST(database, dependency_verification_handles_pre_read_aba_and_lookup) {
    ensure_dep_verify_importers();

    // 1. Pre-read change B0 -> B1 relocates output from staging to K(B1) and leaves K(B0) unpoisoned.
    {
        TempProject srv("depv-pre-srv");
        a::CacheServerConfig cfg;
        cfg.directory = p::join(srv.root, "server");
        a::testing::RunningServer server;
        JAGE_CHECK(server.start(cfg));
        TempProject a_proj("depv-pre-a"), b_proj("depv-pre-b");
        JAGE_CHECK(p::write_text(p::join(a_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
        JAGE_CHECK(p::write_text(p::join(b_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
        JAGE_CHECK(a_proj.write("data/item.jage_depv", "src-pre") && a_proj.write("data/dep.txt", "B0"));
        JAGE_CHECK(b_proj.write("data/item.jage_depv", "src-pre") && b_proj.write("data/dep.txt", "B0"));
        g_dep_verify_hook.calls.store(0);
        g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::PreReadToB1));
        a::Database db_a(a_proj.root);
        JAGE_CHECK(db_a.open());
        db_a.scan();
        const auto ra = db_a.find_path("data/item.jage_depv");
        JAGE_CHECK(ra != nullptr && ra->imported && !ra->in_flight && read_dep_out(ra) == "val:B1");

        g_dep_verify_hook.calls.store(0);
        g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::None));
        a::Database db_b(b_proj.root);
        JAGE_CHECK(db_b.open());
        db_b.scan();
        const auto rb = db_b.find_path("data/item.jage_depv");
        JAGE_CHECK(rb != nullptr && rb->imported && read_dep_out(rb) == "val:B0" && ra->intermediate_dir != rb->intermediate_dir);
    }

    // 2. ABA change (B0 -> B1 -> B0): importer read B1 while disk ended at B0; B0 checkout must not get B1's blob.
    {
        TempProject srv("depv-aba-srv");
        a::CacheServerConfig cfg;
        cfg.directory = p::join(srv.root, "server");
        a::testing::RunningServer server;
        JAGE_CHECK(server.start(cfg));
        TempProject a_proj("depv-aba-a"), b_proj("depv-aba-b");
        JAGE_CHECK(p::write_text(p::join(a_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
        JAGE_CHECK(p::write_text(p::join(b_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
        JAGE_CHECK(a_proj.write("data/item.jage_depv", "src-aba") && a_proj.write("data/dep.txt", "B0"));
        JAGE_CHECK(b_proj.write("data/item.jage_depv", "src-aba") && b_proj.write("data/dep.txt", "B0"));
        g_dep_verify_hook.calls.store(0);
        g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::AbaB0B1B0));
        a::Database db_a(a_proj.root);
        JAGE_CHECK(db_a.open());
        db_a.scan();
        JAGE_CHECK(read_dep_out(db_a.find_path("data/item.jage_depv")) == "val:B1");

        g_dep_verify_hook.calls.store(0);
        g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::None));
        a::Database db_b(b_proj.root);
        JAGE_CHECK(db_b.open());
        db_b.scan();
        JAGE_CHECK(read_dep_out(db_b.find_path("data/item.jage_depv")) == "val:B0");
    }

    // 3. Synchronous lookup path (ensure_imported): post-read change B1 -> B2 never publishes under K(B2).
    {
        TempProject srv("depv-sync-srv");
        a::CacheServerConfig cfg;
        cfg.directory = p::join(srv.root, "server");
        a::testing::RunningServer server;
        JAGE_CHECK(server.start(cfg));
        TempProject a_proj("depv-sync-a"), b_proj("depv-sync-b");
        JAGE_CHECK(p::write_text(p::join(a_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
        JAGE_CHECK(p::write_text(p::join(b_proj.root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
        JAGE_CHECK(a_proj.write("data/item.jage_depv", "src-sync") && a_proj.write("data/dep.txt", "B1"));
        JAGE_CHECK(b_proj.write("data/item.jage_depv", "src-sync") && b_proj.write("data/dep.txt", "B2"));
        {
            a::Database init(a_proj.root);
            JAGE_CHECK(init.open());
            JAGE_CHECK(p::write_text(p::join(a_proj.root, "assets.manifest.json"),
                R"({"version":1,"default_licence":"proprietary","entries":[{"id":"1122334455667701","path":"data/item.jage_depv","licence":"proprietary","settings":{}}]})"));
        }
        g_dep_verify_hook.calls.store(0);
        g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::PostReadToB2));
        {
            a::Database db_a(a_proj.root);
            JAGE_CHECK(db_a.open());
            db_a.ensure_indexed();
            a::AssetRecord rec;
            JAGE_CHECK(db_a.ensure_imported(a::AssetId::parse("1122334455667701"), rec) && rec.imported);
        }
        g_dep_verify_hook.calls.store(0);
        g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::None));
        {
            a::Database db_b(b_proj.root);
            JAGE_CHECK(db_b.open());
            db_b.scan();
            JAGE_CHECK(read_dep_out(db_b.find_path("data/item.jage_depv")) == "val:B2");
        }
    }
}

// Bounds transient Retryable verification failures to 1 retry (never publishing on failure) and never retries Fatal errors.
JAGE_TEST(database, dependency_verification_bounds_transient_retries_and_fatal_errors) {
    ensure_dep_verify_importers();
    TempProject srv("depv-retry-srv");
    a::CacheServerConfig cfg;
    cfg.directory = p::join(srv.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(cfg));

    // Case C single mutation retries once cleanly; persistent mutation caps at 2 calls with 0 asset puts; dynamic dep seeds pre.
    TempProject p1("depv-c1"), p2("depv-c2"), p3("depv-c3"), pf("depv-pf"), pc("depv-pc"), pfat("depv-pfat");
    for (const auto* tp : {&p1, &p2, &p3, &pf, &pc, &pfat})
        JAGE_CHECK(p::write_text(p::join(tp->root, "cache-server.txt"), a::testing::cache_server_file(server.url())));

    JAGE_CHECK(p1.write("data/item.jage_depv", "src-c1") && p1.write("data/dep.txt", "B0"));
    g_dep_verify_hook.calls.store(0);
    g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::UnreportedOnce));
    {
        a::Database db(p1.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("data/item.jage_depv");
        JAGE_CHECK(r != nullptr && r->imported && read_dep_out(r) == "val:B1" && g_dep_verify_hook.calls.load() == 2);
    }

    const std::uint64_t puts_before_always = server.server().stats().puts;
    JAGE_CHECK(p2.write("data/item.jage_depv", "src-c2") && p2.write("data/dep.txt", "B0"));
    g_dep_verify_hook.calls.store(0);
    g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::UnreportedAlways));
    {
        a::Database db(p2.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("data/item.jage_depv");
        JAGE_CHECK(r != nullptr && !r->imported && !r->error.empty() && g_dep_verify_hook.calls.load() == 2);
        JAGE_CHECK(server.server().stats().puts <= puts_before_always + 1);
    }

    JAGE_CHECK(p3.write("data/item.jage_depdyn", "src-c3") && p3.write("data/dep.txt", "STATIC"));
    g_dep_verify_hook.calls.store(0);
    g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::None));
    {
        a::Database db(p3.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("data/item.jage_depdyn");
        JAGE_CHECK(r != nullptr && r->imported && read_dep_out(r) == "dyn:STATIC" && g_dep_verify_hook.calls.load() == 2);
    }

    // Presence flip and conflicting observations are transient Retryable (capped at 2 calls, never published).
    JAGE_CHECK(pf.write("data/item.jage_depv", "src-pf") && pf.write("data/dep.txt", "HERE"));
    g_dep_verify_hook.calls.store(0);
    g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::PresenceFlipAlways));
    {
        a::Database db(pf.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("data/item.jage_depv");
        JAGE_CHECK(r != nullptr && !r->imported && !r->error.empty());
    }

    JAGE_CHECK(pc.write("data/item.jage_depv", "src-pc") && pc.write("data/dep.txt", "HERE"));
    const std::uint64_t puts_before_conflict = server.server().stats().puts;
    g_dep_verify_hook.calls.store(0);
    g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::ConflictRetryable));
    {
        a::Database db(pc.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("data/item.jage_depv");
        JAGE_CHECK(r != nullptr && !r->imported && !r->error.empty() && g_dep_verify_hook.calls.load() == 2);
        JAGE_CHECK(server.server().stats().puts <= puts_before_conflict + 1);
    }

    // Undeclared observation is Fatal: fails immediately without retrying (1 call).
    JAGE_CHECK(pfat.write("data/item.jage_depv", "src-pfat") && pfat.write("data/dep.txt", "HERE"));
    g_dep_verify_hook.calls.store(0);
    g_dep_verify_hook.mode.store(static_cast<int>(DepVerifyHook::Mode::FatalUndeclared));
    {
        a::Database db(pfat.root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("data/item.jage_depv");
        JAGE_CHECK(r != nullptr && !r->imported && !r->error.empty() && g_dep_verify_hook.calls.load() == 1);
    }
}

// Built-in OBJ + MTL + case-mismatched texture restores from verified cache with 0 imports, and dead staging dirs sweep on open.
JAGE_TEST(database, obj_with_case_mismatched_texture_restores_from_verified_cache) {
    TempProject srv("depv-obj-srv");
    a::CacheServerConfig cfg;
    cfg.directory = p::join(srv.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(cfg));
    a::Image img;
    img.width = 4; img.height = 4; img.channels = 4; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(4u * 4u * 4u, 200u);
    const std::vector<std::uint8_t> png = a::encode_png(img);
    const std::string obj_text = "mtllib mat.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\nvt 0 1\nusemtl m\nf 1/1 2/2 3/3\n";
    const std::string mtl_text = "newmtl m\nKd 1 1 1\nmap_Kd wood.png\n";
    TempProject a_proj("depv-obj-a"), b_proj("depv-obj-b");
    for (const auto* tp : {&a_proj, &b_proj}) {
        JAGE_CHECK(p::write_text(p::join(tp->root, "cache-server.txt"), a::testing::cache_server_file(server.url())));
        JAGE_CHECK(tp->write("models/box.obj", obj_text));
        JAGE_CHECK(tp->write("models/mat.mtl", mtl_text));
        JAGE_CHECK(p::create_directories(p::join(tp->root, "assets/models/Textures")));
        JAGE_CHECK(p::write_file(p::join(tp->root, "assets/models/Textures/Wood.PNG"), png));
    }
    const std::string dead_stage = p::join(a_proj.root, "cache/intermediate/.staging/999999-1");
    JAGE_CHECK(p::create_directories(dead_stage) && p::write_text(p::join(dead_stage, "leftover.txt"), "dead"));
    {
        a::Database db_a(a_proj.root);
        JAGE_CHECK(db_a.open());
        JAGE_CHECK(!p::exists(dead_stage));
        db_a.scan();
        const auto r = db_a.find_path("models/box.obj");
        JAGE_CHECK(r != nullptr && r->imported && db_a.issues().empty());
    }
    {
        a::Database db_b(b_proj.root);
        JAGE_CHECK(db_b.open());
        db_b.scan();
        const auto r = db_b.find_path("models/box.obj");
        JAGE_CHECK(r != nullptr && r->imported && db_b.imports_run() == 0 && db_b.imports_restored() == 3);
    }
}

#ifdef JAGE_CLI_BINARY
// The count the scan prints is the one prune then drops, for an entry in other letter case than its file too.
JAGE_TEST(database, scan_counts_and_prune_drops_an_entry_in_other_letter_case) {
    const TempProject tp("scan-prune-case");
    says_case(tp);
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"), manifest_text(entry_text("00000000000000a1", "Docs/a.json", true) + ", " + entry_text("00000000000000a2", "docs/a.json", false))));
    p::ProcessResult r;
    const std::string_view scan_args[] = {"assets", "scan", "--project", tp.root}, prune_args[] = {"assets", "prune", "--project", tp.root};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan_args, r, 0) && r.stdout_text.find("1 stale manifest entry left") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, prune_args, r, 0) && r.stdout_text.find("pruned 1 entries") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan_args, r, 0) && r.stdout_text.find("stale manifest") == std::string::npos);
}
JAGE_TEST(database, scan_names_prune_when_stale_entries_are_left) {
    TempProject tp("scan-prune-hint");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}") && tp.write("docs/b.json", "{\"b\": 2}"));
    p::ProcessResult r;
    const std::string_view scan_args[] = {"assets", "scan", "--project", tp.root};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan_args, r, 0));
    JAGE_CHECK(r.stdout_text.find("prune") == std::string::npos);
    JAGE_CHECK(p::remove_file(p::join(tp.root, "assets/docs/b.json")));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan_args, r, 0));
    JAGE_CHECK(r.stdout_text.find("issue docs/b.json: source missing") != std::string::npos);
    JAGE_CHECK(r.stdout_text.find("1 stale manifest entry") != std::string::npos);
    JAGE_CHECK(r.stdout_text.find("jage assets prune") != std::string::npos);
    const std::string_view prune_args[] = {"assets", "prune", "--project", tp.root};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, prune_args, r, 0));
    JAGE_CHECK(r.stdout_text.find("pruned 1 entries") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, scan_args, r, 0));
    JAGE_CHECK(r.stdout_text.find("stale") == std::string::npos && r.stdout_text.find("prune") == std::string::npos);
}
#endif

// A settings file rewritten with equal size and equal stamp before it settles re-imports every asset that depends on it.
JAGE_TEST(database, a_settings_file_rewritten_with_equal_size_and_stamp_reimports_dependents) {
    static std::atomic<int> runs{0};
    runs.store(0);
    static std::once_flag once;
    std::call_once(once, [] {
        a::Importer imp;
        imp.name = "test-settings-same-stamp";
        imp.extensions = {".cfgdep"};
        imp.settings_files = {"folder.cfgdeprule"};
        imp.dependencies = [](std::string_view) { return std::vector<std::string>{"folder.cfgdeprule"}; };
        imp.version = 1;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            runs.fetch_add(1);
            std::string cfg;
            const std::string cfg_path = p::join(p::parent_path(in.path), "folder.cfgdeprule");
            if (p::read_text(cfg_path, cfg)) out.metadata.set("rule", jage::core::json::Value(cfg));
            out.dependencies.push_back("folder.cfgdeprule");
            out.kind = a::Kind::Other;
        };
        a::register_importer(std::move(imp));
    });

    TempProject tp("settings-same-stamp");
    JAGE_CHECK(tp.write("item.cfgdep", "payload"));
    JAGE_CHECK(tp.write("folder.cfgdeprule", "mode=A\n"));
    const std::int64_t ahead = stamp_ahead();
    JAGE_CHECK(force_stamp(tp.file("folder.cfgdeprule"), ahead) == ahead);

    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto first = db.find_path("item.cfgdep");
    JAGE_CHECK(first != nullptr && first->imported && runs.load() == 1);
    const auto* first_rule = first != nullptr ? first->metadata.find("rule") : nullptr;
    JAGE_CHECK(first_rule != nullptr && first_rule->as_string() == "mode=A\n");

    auto drain_poll = [&] {
        (void)db.poll();
        while (db.in_flight() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            (void)db.poll();
        }
        (void)db.poll();
    };
    JAGE_CHECK(tp.write("folder.cfgdeprule", "mode=B\n") && force_stamp(tp.file("folder.cfgdeprule"), ahead) == ahead);
    drain_poll();
    const auto second = db.find_path("item.cfgdep");
    JAGE_CHECK(second != nullptr && second->imported && runs.load() == 2);
    const auto* second_rule = second != nullptr ? second->metadata.find("rule") : nullptr;
    JAGE_CHECK(second_rule != nullptr && second_rule->as_string() == "mode=B\n");

    // Once settled (> 2 s old), a verifying scan still detects a restored-stamp same-size rewrite.
    const std::int64_t back = stamp_back();
    JAGE_CHECK(force_stamp(tp.file("folder.cfgdeprule"), back) == back);
    drain_poll();
    const int before_verify = runs.load();
    JAGE_CHECK(tp.write("folder.cfgdeprule", "mode=C\n") && force_stamp(tp.file("folder.cfgdeprule"), back) == back);
    db.scan(a::ScanMode::Verify);
    const auto third = db.find_path("item.cfgdep");
    JAGE_CHECK(third != nullptr && third->imported && runs.load() == before_verify + 1);
    const auto* third_rule = third != nullptr ? third->metadata.find("rule") : nullptr;
    JAGE_CHECK(third_rule != nullptr && third_rule->as_string() == "mode=C\n");
}

// A source changed together with something else the same pass checks imports its dependent once, from the new bytes.
JAGE_TEST(database, a_changed_source_imports_its_dependent_once_beside_the_settings_checks) {
    static std::atomic<int> runs{0};
    runs.store(0);
    static std::once_flag once;
    std::call_once(once, [] {
        a::Importer imp;
        imp.name = "test-changed-source-once";
        imp.extensions = {".partuser"};
        imp.settings_files = {"folder.partrule"};
        imp.dependencies = [](std::string_view) { return std::vector<std::string>{"folder.partrule"}; };
        imp.version = 1;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            runs.fetch_add(1);
            for (const char* name : {"part.txt", "folder.partrule"}) {
                std::string text;
                if (!p::read_text(p::join(p::parent_path(in.path), name), text)) { out.error = std::string("cannot read ") + name; return; }
                out.metadata.set(name, jage::core::json::Value(text));
                out.dependencies.emplace_back(name);
                out.dependency_hashes.push_back(a::DependencyObservation{name, a::DependencyObservation::Mode::Content, true, jage::core::sha256(text)});
            }
            out.kind = a::Kind::Other;
        };
        a::register_importer(std::move(imp));
    });
    const auto read = [](const a::Database& db, const char* name) {
        const auto r = db.find_path("item.partuser");
        const auto* v = r != nullptr && r->imported ? r->metadata.find(name) : nullptr;
        return v != nullptr ? v->as_string() : std::string();
    };

    jage::jobs::start();
    TempProject tp("changed-source-once");
    JAGE_CHECK(tp.write("item.partuser", "payload") && tp.write("part.txt", "one") && tp.write("folder.partrule", "rule 1"));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(runs.load() == 1 && read(db, "part.txt") == "one" && db.save());
    }
    // changed while no database was open: the part, then the part and the settings file
    JAGE_CHECK(tp.write("part.txt", "part two"));
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(runs.load() == 2 && read(db, "part.txt") == "part two" && db.save());
    }
    JAGE_CHECK(tp.write("part.txt", "the third part") && tp.write("folder.partrule", "the second rule"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(runs.load() == 3 && read(db, "part.txt") == "the third part" && read(db, "folder.partrule") == "the second rule");
    // the entry's settings and the part changed before one scan
    const auto r = db.find_path("item.partuser");
    jage::core::json::Value settings{jage::core::json::Object{}};
    settings.set("key", jage::core::json::Value(1));
    JAGE_CHECK(r != nullptr && db.set_entry_settings(r->id, settings) && tp.write("part.txt", "the fourth part of it"));
    db.scan();
    JAGE_CHECK(runs.load() == 4 && read(db, "part.txt") == "the fourth part of it");
    db.scan();
    JAGE_CHECK(runs.load() == 4);
    jage::jobs::stop();
}

// Lookup-path on-demand import merges only its own record under a non-blocking index lock and never clobbers another database's updates.
JAGE_TEST(database, lookup_import_merges_into_disk_index_and_skips_when_locked) {
    static std::atomic<bool> allow_import{false};
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        a::Importer imp;
        imp.name = "test_lookup_merge";
        imp.extensions = {".jage_lmerge"};
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            if (!allow_import.load(std::memory_order_acquire)) { out.error = "deferred"; return; }
            (void)p::write_text(p::join(in.intermediate_dir, "ok.bin"), "OK");
            out.kind = a::Kind::Other;
            out.files = {"ok.bin"};
        };
        a::register_importer(std::move(imp));
    });
    allow_import.store(false, std::memory_order_release);

    TempProject tp("lookup-merge");
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 1}"));
    JAGE_CHECK(tp.write("docs/b.jage_lmerge", "payload-b"));
    const std::int64_t back = stamp_back();
    JAGE_CHECK(force_stamp(tp.file("docs/a.json"), back) == back);
    {
        a::Database initial(tp.root);
        JAGE_CHECK(initial.open());
        initial.scan();
        JAGE_CHECK(initial.save());
    }
    const auto a_hash_old = jage::core::sha256("{\"a\": 1}");
    const auto a_hash_new = jage::core::sha256("{\"a\": 2}");

    // Play opens the project with the older index view (a=1, b unimported, no c).
    a::Database play(tp.root);
    JAGE_CHECK(play.open());
    play.ensure_indexed();
    const auto b_rec = play.find_path("docs/b.jage_lmerge");
    JAGE_CHECK(b_rec != nullptr && !b_rec->imported);
    if (b_rec == nullptr) return;
    const a::AssetId b_id = b_rec->id;

    // Meanwhile another database (scan --verify) repairs a.json under the same stamp and adds c.json.
    JAGE_CHECK(tp.write("docs/a.json", "{\"a\": 2}") && force_stamp(tp.file("docs/a.json"), back) == back);
    JAGE_CHECK(tp.write("docs/c.json", "{\"c\": 3}"));
    {
        a::Database verifier(tp.root);
        JAGE_CHECK(verifier.open());
        verifier.scan(a::ScanMode::Verify);
        JAGE_CHECK(verifier.save());
    }

    // Play imports b on the lookup path: it must merge b into disk index.json without dropping c or reverting a to the stale hash.
    allow_import.store(true, std::memory_order_release);
    a::AssetRecord imported_b;
    JAGE_CHECK(play.ensure_imported(b_id, imported_b) && imported_b.imported && !imported_b.intermediate_files.empty());
    {
        a::Database reopened(tp.root);
        JAGE_CHECK(reopened.open());
        const auto a_after = reopened.find_path("docs/a.json");
        const auto b_after = reopened.find_path("docs/b.jage_lmerge");
        const auto c_after = reopened.find_path("docs/c.json");
        JAGE_CHECK(a_after != nullptr && a_after->content_hash == a_hash_new && a_after->content_hash != a_hash_old);
        JAGE_CHECK(b_after != nullptr && b_after->imported && b_after->intermediate_files.size() == 1);
        JAGE_CHECK(c_after != nullptr && c_after->imported);
    }

    // While index.lock is held by another writer, a lookup-path import does not wait and does not overwrite index.json.
    allow_import.store(false, std::memory_order_release);
    JAGE_CHECK(tp.write("docs/d.jage_lmerge", "payload-d"));
    {
        a::Database scan_d(tp.root);
        JAGE_CHECK(scan_d.open());
        scan_d.scan();
        JAGE_CHECK(scan_d.save());
    }
    a::Database play2(tp.root);
    JAGE_CHECK(play2.open());
    play2.ensure_indexed();
    const auto d_rec = play2.find_path("docs/d.jage_lmerge");
    JAGE_CHECK(d_rec != nullptr && !d_rec->imported);
    if (d_rec == nullptr) return;
    std::string index_before;
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), index_before));
    struct Sink { int warnings = 0; } sink;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& diag, void* u) {
        if (diag.severity >= jage::core::Severity::Warning) ++static_cast<Sink*>(u)->warnings;
    }, &sink);
    p::FileLock held;
    JAGE_CHECK(held.acquire(p::join(tp.root, "cache/index.lock")));
    allow_import.store(true, std::memory_order_release);
    a::AssetRecord imported_d;
    JAGE_CHECK(play2.ensure_imported(d_rec->id, imported_d) && imported_d.imported);
    held.release();
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    std::string index_after;
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), index_after));
    JAGE_CHECK(index_after == index_before && sink.warnings == 0);

    // While an editor holds editor.lock, a lookup-path import does not write index.json either.
    allow_import.store(false, std::memory_order_release);
    JAGE_CHECK(tp.write("docs/e.jage_lmerge", "payload-e"));
    a::Database editor(tp.root);
    JAGE_CHECK(editor.open() && editor.hold_owner());
    editor.scan();
    JAGE_CHECK(editor.save());
    a::Database play3(tp.root);
    JAGE_CHECK(play3.open());
    play3.ensure_indexed();
    const auto e_rec = play3.find_path("docs/e.jage_lmerge");
    JAGE_CHECK(e_rec != nullptr && !e_rec->imported);
    if (e_rec == nullptr) return;
    std::string editor_index_before;
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), editor_index_before));
    allow_import.store(true, std::memory_order_release);
    a::AssetRecord imported_e;
    JAGE_CHECK(play3.ensure_imported(e_rec->id, imported_e) && imported_e.imported);
    std::string editor_index_after;
    JAGE_CHECK(p::read_text(p::join(tp.root, "cache/index.json"), editor_index_after));
    JAGE_CHECK(editor_index_after == editor_index_before);
}

namespace {
// holds the thread that reaches the seam until `release`; the other threads pass
struct IndexPause {
    std::mutex m;
    std::condition_variable cv;
    std::thread::id only;
    bool paused = false, released = false;
    static void at(void* u) {
        auto& c = *static_cast<IndexPause*>(u);
        std::unique_lock lk(c.m);
        if (c.only != std::thread::id{} && c.only != std::this_thread::get_id()) return;
        c.paused = true;
        c.cv.notify_all();
        c.cv.wait(lk, [&] { return c.released; });
    }
    bool wait_paused() { std::unique_lock lk(m); return cv.wait_for(lk, std::chrono::seconds(60), [&] { return paused; }); }
    void release() { { const std::lock_guard lk(m); released = true; } cv.notify_all(); }
};
std::atomic<bool> g_allow_index_import{false};
void register_index_importer() {
    static std::once_flag once;
    std::call_once(once, [] {
        a::Importer imp;
        imp.name = "test_index_merge";
        imp.extensions = {".jage_imerge"};
        imp.version = 1;
        imp.kind = a::Kind::Other;
        imp.fn = [](const a::ImportInput& in, a::ImportOutput& out) {
            if (!g_allow_index_import.load(std::memory_order_acquire)) { out.error = "deferred"; return; }
            (void)p::write_text(p::join(in.intermediate_dir, "ok.bin"), "OK");
            out.kind = a::Kind::Other;
            out.files = {"ok.bin"};
        };
        a::register_importer(std::move(imp));
    });
    g_allow_index_import.store(false, std::memory_order_release);
}
}  // namespace

// Bug: the second publish of two records with one id read the snapshot the first had taken away. A manifest merged from two renames of one file holds that.
JAGE_TEST(database, a_manifest_that_names_an_id_twice_scans_and_opens_again) {
    TempProject tp("db-id-twice");
    JAGE_CHECK(tp.write("ui/a.json", "{\"a\":1}") && tp.write("ui/b.json", "{\"b\":1}") && tp.write("ui/c.json", "{\"c\":1}"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"), R"({"version":1,"default_licence":"CC0","entries":[{"id":"00000000000000d4","path":"ui/a.json","licence":"CC0"},{"id":"00000000000000d4","path":"ui/b.json","licence":"CC0"},{"id":"00000000000000d5","path":"ui/c.json","licence":"CC0"}]})"));
    const auto lists_all = [](const a::Database& db) { return db.records().size() == 3 && db.find_path("ui/a.json") != nullptr && db.find_path("ui/b.json") != nullptr && db.find_path("ui/c.json") != nullptr; };
    {
        a::Database db(tp.root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(lists_all(db));
        JAGE_CHECK(tp.write("ui/c.json", "{\"c\":2}"));
        db.scan();
        JAGE_CHECK(lists_all(db));
        (void)db.save();
    }
    a::Database again(tp.root);
    JAGE_CHECK(again.open());
    again.scan();
    JAGE_CHECK(lists_all(again));
}

// Bug: the refused manifest kept the index from being written as well, so a file imported since got another id at the next open.
JAGE_TEST(database, a_file_imported_while_the_manifest_is_refused_keeps_its_id) {
    TempProject tp("db-refused-manifest");
    JAGE_CHECK(tp.write("ui/a.json", "{\"a\":1}") && tp.write("ui/b.json", "{\"b\":1}"));
    JAGE_CHECK(p::write_text(p::join(tp.root, "assets.manifest.json"), R"({"version":1,"default_licence":"CC0","entries":[{"id":"00000000000000d4","path":"ui/a.json","licence":"CC0"},{"id":"00000000000000d4","path":"ui/b.json","licence":"CC0"}]})"));
    for (const bool beside : {false, true}) {
        const std::string file = beside ? "ui/beside.json" : "ui/now.json";
        a::AssetId id;
        {
            a::Database db(tp.root);
            JAGE_CHECK(db.open());
            db.scan();
            JAGE_CHECK(tp.write(file, "{\"new\":" + std::to_string(beside ? 1 : 2) + "}"));
            db.scan();
            const auto r = db.find_path(file);
            JAGE_CHECK(r != nullptr);
            if (r != nullptr) id = r->id;
            JAGE_CHECK(!(beside ? db.saver()() : db.save()));
        }
        a::Database again(tp.root);
        JAGE_CHECK(again.open());
        again.scan();
        const auto r = again.find_path(file);
        JAGE_CHECK(id.valid() && r != nullptr && r->id == id);
    }
}

JAGE_TEST(database, a_database_opened_a_second_time_lists_each_source_once) {
    TempProject tp("db-open-twice");
    JAGE_CHECK(tp.write("ui/a.json", "{\"a\":1}") && tp.write("ui/b.json", "{\"b\":1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save() && db.open() && db.records().size() == 2 && db.find_path("ui/b.json") != nullptr);
}

// Two imports on the lookup path end together and the older record merges last: both are in the index, with the issues a tool gave one.
JAGE_TEST(database, two_lookup_imports_that_merge_out_of_order_are_both_in_the_index) {
    register_index_importer();
    TempProject tp("index-merge-two");
    JAGE_CHECK(tp.write("docs/x.jage_imerge", "payload-x") && tp.write("docs/y.jage_imerge", "payload-y"));
    a::Database play(tp.root);
    JAGE_CHECK(play.open());
    play.scan();
    const std::string reasons[] = {"scale is 0"};
    const std::vector<a::ToolIssues> issues = {a::ToolIssues{"check", {"scale is 0"}}};
    JAGE_CHECK(play.set_issues("docs/x.jage_imerge", "check", reasons));
    JAGE_CHECK(play.save());
    const auto x = play.find_path("docs/x.jage_imerge"), y = play.find_path("docs/y.jage_imerge");
    JAGE_CHECK(x != nullptr && y != nullptr && !x->imported && !y->imported);
    if (x == nullptr || y == nullptr) return;
    g_allow_index_import.store(true, std::memory_order_release);
    IndexPause pause;
    bool x_ok = false;
    std::thread first([&] {
        { const std::lock_guard lk(pause.m); pause.only = std::this_thread::get_id(); }
        a::detail::set_merge_index_pause(&IndexPause::at, &pause);
        a::AssetRecord out;
        x_ok = play.ensure_imported(x->id, out) && out.imported;
    });
    JAGE_CHECK(pause.wait_paused());
    a::AssetRecord out;
    JAGE_CHECK(play.ensure_imported(y->id, out) && out.imported);
    pause.release();
    first.join();
    a::detail::set_merge_index_pause(nullptr, nullptr);
    JAGE_CHECK(x_ok);
    a::Database reopened(tp.root);
    JAGE_CHECK(reopened.open());
    const auto x_after = reopened.find_path("docs/x.jage_imerge"), y_after = reopened.find_path("docs/y.jage_imerge");
    JAGE_CHECK(x_after != nullptr && x_after->imported && y_after != nullptr && y_after->imported);
    JAGE_CHECK(x_after != nullptr && x_after->tool_issues == issues);
}

// A step knows its files: the pass over them lists, changes and drops those, and leaves every other source as the last pass knew it.
JAGE_TEST(database, a_pass_over_named_files_leaves_every_other_source_alone) {
    TempProject tp("db-named");
    JAGE_CHECK(tp.write("ui/menu.json", "{\"menu\":1}") && tp.write("ui/old.json", "{\"old\":1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save() && db.find_path("ui/old.json") != nullptr);
    const a::AssetId menu = db.find_path("ui/menu.json")->id;
    JAGE_CHECK(tp.write("models/oak/oak.json", "{\"oak\":1}") && tp.write("late.json", "{\"late\":1}") && tp.write("ui/menu.json", "{\"menu\":2, \"more\":1}"));
    JAGE_CHECK(p::remove_file(p::join(tp.root, "assets/ui/old.json")));
    a::Database::Walk walk = db.walk_of({"models/oak/oak.json"});
    JAGE_CHECK(walk.files.size() == 1 && walk.files.front().first == "models/oak/oak.json" && walk.sources.size() == 1 && walk.sources.front().read);
    JAGE_CHECK(db.poll(std::move(walk), false) != 0);
    const std::vector<std::string> folders = db.folders();
    JAGE_CHECK(db.find_path("models/oak/oak.json") != nullptr && std::ranges::count(folders, "models/oak") == 1 && std::ranges::count(folders, "ui") == 1);
    JAGE_CHECK(db.find_path("late.json") == nullptr && db.find_path("ui/old.json") != nullptr);
    const auto hash = db.find_path("ui/menu.json")->content_hash;
    // a folder names what lies below it, and a file that is gone goes
    db.scan_of({"ui"});
    JAGE_CHECK(db.find_path("ui/menu.json")->id == menu && db.find_path("ui/menu.json")->content_hash != hash && db.find_path("ui/menu.json")->imported && db.find_path("ui/old.json") == nullptr);
    JAGE_CHECK(db.find_path("late.json") == nullptr && db.poll(db.walk_of({}), false) == 0);
    // the folders a step made go with their last file
    JAGE_CHECK(p::remove_file(p::join(tp.root, "assets/models/oak/oak.json")) && p::remove_empty_directory(p::join(tp.root, "assets/models/oak")) && p::remove_empty_directory(p::join(tp.root, "assets/models")));
    db.scan_of({"models/oak/oak.json"});
    JAGE_CHECK(db.find_path("models/oak/oak.json") == nullptr && std::ranges::count(db.folders(), "models/oak") == 0 && std::ranges::count(db.folders(), "models") == 0);
    // the watcher's pass finds the rest
    (void)db.poll(db.walker()());
    JAGE_CHECK(db.find_path("late.json") != nullptr);
}

// A pass over named files saw nothing of the others, so the manifest is not whole after it.
JAGE_TEST(database, a_pass_over_named_files_does_not_say_every_source_is_listed) {
    TempProject tp("db-named-listed");
    JAGE_CHECK(tp.write("ui/menu.json", "{\"menu\":1}") && tp.write("late.json", "{\"late\":1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan_of({"ui/menu.json"});
    JAGE_CHECK(db.find_path("ui/menu.json") != nullptr && db.find_path("late.json") == nullptr && !db.listed());
    db.scan();
    JAGE_CHECK(db.find_path("late.json") != nullptr && db.listed());
}

// New import settings of one source import that source again, and no other.
JAGE_TEST(database, a_pass_over_a_named_source_imports_it_under_its_new_settings) {
    TempProject tp("db-named-settings");
    JAGE_CHECK(tp.write("ui/menu.json", "{\"menu\":1}") && tp.write("ui/list.json", "{\"list\":1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto before = db.find_path("ui/menu.json"), other = db.find_path("ui/list.json");
    jage::core::json::Value v{jage::core::json::Object{}};
    v.set("size", jage::core::json::Value(std::int64_t{2}));
    JAGE_CHECK(db.set_entry_settings(before->id, v) && db.set_entry_settings(other->id, v));
    db.scan_of({"ui/menu.json"});
    JAGE_CHECK(db.find_path("ui/menu.json")->intermediate_dir != before->intermediate_dir && db.find_path("ui/list.json")->intermediate_dir == other->intermediate_dir);
}

// saver() writes on another thread what it took: a setting changed and saved after that is on the disk afterwards, not the older one.
JAGE_TEST(database, a_save_beside_never_writes_an_older_setting_over_a_newer_one) {
    TempProject tp("saver-order");
    JAGE_CHECK(tp.write("ui/menu.json", "{\"menu\":1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const a::AssetId id = db.find_path("ui/menu.json")->id;
    const auto size = [](std::int64_t n) { jage::core::json::Value v{jage::core::json::Object{}}; v.set("size", jage::core::json::Value(n)); return v; };
    const auto on_disk = [&] {
        a::Manifest m;
        const a::ManifestEntry* e = m.load(p::join(tp.root, "assets.manifest.json")) ? m.find(id) : nullptr;
        const jage::core::json::Value* v = e != nullptr ? e->settings.find("size") : nullptr;
        return v != nullptr ? v->as_int() : -1;
    };
    JAGE_CHECK(db.set_entry_settings(id, size(1)));
    const std::function<bool()> older = db.saver();
    JAGE_CHECK(db.set_entry_settings(id, size(2)) && db.save_manifest() && on_disk() == 2);
    bool saved = false;
    std::thread([&] { saved = older(); }).join();
    JAGE_CHECK(saved && on_disk() == 2);
    // in their order both are written, and the next pass takes neither for another program's change
    JAGE_CHECK(db.set_entry_settings(id, size(3)));
    const std::function<bool()> newer = db.saver();
    std::thread([&] { saved = newer(); }).join();
    JAGE_CHECK(saved && on_disk() == 3 && db.poll() == 0 && db.save() && on_disk() == 3);
    // what another program writes after it wins over the value this one has already saved
    edit_manifest_entry(p::join(tp.root, "assets.manifest.json"), "ui/menu.json", [&](jage::core::json::Value& e) { e.set("settings", size(4)); });
    JAGE_CHECK(db.save() && on_disk() == 4);
}

// A save whose view was taken just before a lookup-path import merged its record writes the scan's records and the import's.
JAGE_TEST(database, a_save_beside_a_lookup_import_writes_the_whole_view) {
    register_index_importer();
    TempProject tp("index-merge-save");
    JAGE_CHECK(tp.write("docs/x.jage_imerge", "payload-x"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    JAGE_CHECK(tp.write("docs/new.json", "{\"n\": 1}"));
    db.scan();
    const auto x = db.find_path("docs/x.jage_imerge");
    JAGE_CHECK(x != nullptr && !x->imported && db.find_path("docs/new.json") != nullptr);
    if (x == nullptr) return;
    IndexPause pause;
    a::detail::set_save_index_pause(&IndexPause::at, &pause);
    bool saved = false;
    std::thread saver([&] { saved = db.save(); });
    JAGE_CHECK(pause.wait_paused());
    g_allow_index_import.store(true, std::memory_order_release);
    a::AssetRecord out;
    JAGE_CHECK(db.ensure_imported(x->id, out) && out.imported);
    pause.release();
    saver.join();
    a::detail::set_save_index_pause(nullptr, nullptr);
    JAGE_CHECK(saved);
    a::Database reopened(tp.root);
    JAGE_CHECK(reopened.open());
    const auto x_after = reopened.find_path("docs/x.jage_imerge"), new_after = reopened.find_path("docs/new.json");
    JAGE_CHECK(x_after != nullptr && x_after->imported);
    JAGE_CHECK(new_after != nullptr && new_after->imported);
}

// The same for a tool's issues: their index write keeps a record a lookup-path import merged in between.
JAGE_TEST(database, assets_scan_takes_the_folder_after_the_subcommand) {
    const jage::core::Command* cmd = jage::core::find_command("assets");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return;
    const TempProject tp("scan-folder");
    JAGE_CHECK(tp.write("docs/level.json", "{\"a\": 1}"));
    const std::string_view scan[] = {"scan", tp.root}, status[] = {"status", tp.root};
    JAGE_CHECK(cmd->fn(scan) == 0 && cmd->fn(status) == 0);
    std::string manifest;
    JAGE_CHECK(p::read_text(p::join(tp.root, "assets.manifest.json"), manifest) && manifest.find("docs/level.json") != std::string::npos);
}

JAGE_TEST(database, tool_issues_beside_a_lookup_import_keep_its_record) {
    register_index_importer();
    TempProject tp("index-merge-issues");
    JAGE_CHECK(tp.write("docs/x.jage_imerge", "payload-x") && tp.write("docs/new.json", "{\"n\": 1}"));
    a::Database db(tp.root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const auto x = db.find_path("docs/x.jage_imerge");
    JAGE_CHECK(x != nullptr && !x->imported);
    if (x == nullptr) return;
    IndexPause pause;
    a::detail::set_save_index_pause(&IndexPause::at, &pause);
    bool kept = false;
    const std::string reasons[] = {"too large"};
    std::thread tool([&] { kept = db.set_issues("docs/new.json", "check", reasons); });
    JAGE_CHECK(pause.wait_paused());
    g_allow_index_import.store(true, std::memory_order_release);
    a::AssetRecord out;
    JAGE_CHECK(db.ensure_imported(x->id, out) && out.imported);
    pause.release();
    tool.join();
    a::detail::set_save_index_pause(nullptr, nullptr);
    JAGE_CHECK(kept);
    a::Database reopened(tp.root);
    JAGE_CHECK(reopened.open());
    const auto x_after = reopened.find_path("docs/x.jage_imerge"), new_after = reopened.find_path("docs/new.json");
    JAGE_CHECK(x_after != nullptr && x_after->imported);
    JAGE_CHECK(new_after != nullptr && new_after->tool_issues.size() == 1);
}

// Manifest::resolve, find_alias, find_part, and has_aliases stay O(1) at 20,000 entries and stay accurate after mutable find() + refresh.
JAGE_TEST(database, manifest_resolve_and_find_part_stay_constant_time_at_20000_entries) {
    a::Manifest m;
    constexpr std::size_t kEntries = 20000;
    std::vector<a::AssetId> ids, sub_ids, alias_ids, alias_targets;
    ids.reserve(kEntries);
    for (std::size_t i = 0; i < kEntries; ++i) {
        a::ManifestEntry e;
        e.id = a::AssetId{0x1000000000000001ULL + static_cast<std::uint64_t>(i)};
        e.path = "textures/t" + std::to_string(i) + ".png";
        if (i % 50 == 0) {
            const a::AssetId sid = a::AssetId::sub(e.id, "sprite:tile");
            e.subassets.push_back(a::SubAsset{"sprite:tile", sid});
            sub_ids.push_back(sid);
        }
        if (i % 200 == 0) {
            const a::AssetId aid{0x2000000000000001ULL + static_cast<std::uint64_t>(i)};
            e.aliases.push_back(a::SubAssetAlias{"old_t" + std::to_string(i), aid, ""});
            alias_ids.push_back(aid);
            alias_targets.push_back(e.id);
        }
        ids.push_back(e.id);
        (void)m.add(std::move(e));
    }
    JAGE_CHECK(m.has_aliases());
    const std::uint64_t cmp_before = a::Manifest::entries_compared();
    const std::int64_t t0 = p::monotonic_ns();
    for (std::size_t i = 0; i < kEntries; ++i) {
        JAGE_CHECK(m.resolve(ids[i]) == ids[i]);
    }
    for (std::size_t i = 0; i < alias_ids.size(); ++i) {
        JAGE_CHECK(m.resolve(alias_ids[i]) == alias_targets[i]);
    }
    for (std::size_t i = 0; i < sub_ids.size(); ++i) {
        const auto part = m.find_part(sub_ids[i]);
        JAGE_CHECK(part.first != nullptr && part.second != nullptr && part.second->id == sub_ids[i]);
    }
    const double ms = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
    const std::uint64_t cmp = a::Manifest::entries_compared() - cmp_before;
    std::printf("    20000-entry manifest resolve/find_part: %.3f ms, %llu comparisons\n", ms, static_cast<unsigned long long>(cmp));
    // O(1) indexed lookups compare at most a small constant per hit/shard, nowhere near O(N^2) (400M).
    JAGE_CHECK(cmp < 50000);

    // Mutating aliases through non-const find() stays accurate immediately and returns to O(1) after refresh_part_indices().
    const a::AssetId late_alias{0x3000000000000001ULL};
    a::ManifestEntry* mut = m.find(ids[123]);
    JAGE_CHECK(mut != nullptr);
    if (mut != nullptr) {
        mut->aliases.push_back(a::SubAssetAlias{"late", late_alias, ""});
        JAGE_CHECK(m.resolve(late_alias) == ids[123]);
        m.refresh_part_indices();
        const std::uint64_t cmp2_before = a::Manifest::entries_compared();
        JAGE_CHECK(m.resolve(late_alias) == ids[123]);
        JAGE_CHECK(a::Manifest::entries_compared() - cmp2_before < 16);
    }
}
